// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include <util/event_loop.hpp>
#include <util/test_file.hpp>
#include <util/test_utils.hpp>
#include <util/sync/sync_test_utils.hpp>

#include <realm/list.hpp>
#include <realm/object-store/object_schema.hpp>
#include <realm/object-store/object_store.hpp>
#include <realm/object-store/property.hpp>
#include <realm/object-store/schema.hpp>
#include <realm/object-store/shared_realm.hpp>
#include <realm/object-store/sync/sync_session.hpp>
#include <realm/sync/protocol.hpp>

#include <catch2/catch_all.hpp>

#include <atomic>
#include <condition_variable>
#include <future>
#include <mutex>

// New Realms start from a state Realm of the server, rather than from the
// whole history, as an application opens them: with its schema.

using namespace realm;
using namespace std::chrono_literals;

namespace {

class StateRealmWatcher {
public:
    std::function<sync::Server::StateRealmCallback> callback()
    {
        return [this](std::string_view virt_path, sync::version_type server_version) {
            std::lock_guard lock{m_mutex};
            m_virt_path = virt_path;
            m_version = std::max(m_version, server_version);
            m_cond.notify_all();
        };
    }

    // Of the server-side Realm of the last state Realm
    std::string virt_path()
    {
        std::lock_guard lock{m_mutex};
        return m_virt_path;
    }

    // Wait for a state Realm at the specified server version or later
    bool wait_for(sync::version_type server_version)
    {
        std::unique_lock lock{m_mutex};
        return m_cond.wait_for(lock, 30s, [&] {
            return m_version >= server_version;
        });
    }

    sync::version_type latest()
    {
        std::lock_guard lock{m_mutex};
        return m_version;
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cond;
    std::string m_virt_path;
    sync::version_type m_version = 0;
};

// Counts the state Realms that the sessions of a Realm start from
struct StateRealmCounter {
    std::shared_ptr<std::atomic<std::size_t>> applied = std::make_shared<std::atomic<std::size_t>>(0);

    void install(SyncTestFile& config)
    {
        config.sync_config->on_sync_client_event_hook = [applied = applied](std::weak_ptr<SyncSession>,
                                                                            const SyncClientHookData& data) {
            if (data.event == SyncClientHookEvent::StateRealmApplied)
                ++*applied;
            return SyncClientHookAction::NoAction;
        };
    }
};

Schema make_schema()
{
    return Schema{
        {"Person", {{"_id", PropertyType::Int, Property::IsPrimary{true}}, {"name", PropertyType::String}}},
    };
}

void add_people(Realm& realm, int begin, int end)
{
    realm.begin_transaction();
    TableRef table = ObjectStore::table_for_object_type(realm.read_group(), "Person");
    ColKey col = table->get_column_key("name");
    for (int i = begin; i < end; ++i)
        table->create_object_with_primary_key(i).set(col, std::string(200, char('a' + i % 26)));
    realm.commit_transaction();
}

std::size_t count_people(Realm& realm)
{
    realm.refresh();
    return ObjectStore::table_for_object_type(realm.read_group(), "Person")->size();
}

// Write some, and wait for a state Realm of it
void add_people_and_wait(Realm& realm, StateRealmWatcher& watcher, int begin, int end)
{
    sync::version_type before = watcher.latest();
    add_people(realm, begin, end);
    REQUIRE_FALSE(wait_for_upload(realm));
    REQUIRE(watcher.wait_for(before + 1));
}

} // unnamed namespace


TEST_CASE("sync: a new Realm starts from a state Realm", "[sync][pbs][state realm]") {
    StateRealmWatcher watcher;
    SyncServer::Config server_config;
    server_config.state_realm_interval = 0s;
    server_config.state_realm_callback = watcher.callback();
    TestSyncManager tsm({}, server_config);

    SyncTestFile config_1(tsm, make_schema());
    auto realm_1 = Realm::get_shared_realm(config_1);
    add_people_and_wait(*realm_1, watcher, 0, 5000);

    // Its schema, which the Realm has from being opened, is no obstacle
    SyncTestFile config_2(tsm, make_schema());
    StateRealmCounter counter;
    counter.install(config_2);
    auto realm_2 = Realm::get_shared_realm(config_2);
    REQUIRE_FALSE(wait_for_download(*realm_2));
    CHECK(*counter.applied == 1);
    CHECK(count_people(*realm_2) == 5000);

    // And it syncs on from there
    add_people(*realm_2, 5000, 5001);
    REQUIRE_FALSE(wait_for_upload(*realm_2));
    REQUIRE_FALSE(wait_for_download(*realm_1));
    CHECK(count_people(*realm_1) == 5001);

    // A schema that adds to the one on the server
    Schema schema_3{
        {"Person",
         {{"_id", PropertyType::Int, Property::IsPrimary{true}},
          {"name", PropertyType::String},
          {"nickname", PropertyType::String | PropertyType::Nullable}}},
        {"Pet", {{"_id", PropertyType::Int, Property::IsPrimary{true}}}},
    };
    SyncTestFile config_3(tsm, schema_3);
    StateRealmCounter counter_3;
    counter_3.install(config_3);
    auto realm_3 = Realm::get_shared_realm(config_3);
    REQUIRE_FALSE(wait_for_download(*realm_3));
    CHECK(*counter_3.applied == 1);
    CHECK(count_people(*realm_3) >= 5000);
    realm_3->begin_transaction();
    ObjectStore::table_for_object_type(realm_3->read_group(), "Pet")->create_object_with_primary_key(1);
    ObjectStore::table_for_object_type(realm_3->read_group(), "Person")
        ->get_object_with_primary_key(1)
        .set("nickname", "one");
    realm_3->commit_transaction();
    REQUIRE_FALSE(wait_for_upload(*realm_3));
    REQUIRE_FALSE(wait_for_download(*realm_1));
    realm_1->refresh();
    TableRef persons_1 = realm_1->read_group().get_table("class_Person");
    REQUIRE(persons_1->get_column_key("nickname"));
    CHECK(persons_1->get_object_with_primary_key(1).get<String>("nickname") == "one");
    REQUIRE(realm_1->read_group().get_table("class_Pet"));
    CHECK(realm_1->read_group().get_table("class_Pet")->size() == 1);
}


// A client that has been away for too long, so that the server has trimmed
// away the history it would need, is reset, and the fresh copy that it resets
// to starts from a state Realm.
TEST_CASE("sync: client reset after history trimming", "[sync][pbs][state realm][client reset]") {
    StateRealmWatcher watcher;
    SyncServer::Config server_config;
    server_config.state_realm_interval = 0s;
    server_config.state_realm_callback = watcher.callback();
    server_config.history_ttl = 15s;
    server_config.history_trim_interval = 1s;
    TestSyncManager tsm({}, server_config);
    auto& server = tsm.sync_server();

    auto mode = GENERATE(ClientResyncMode::Recover, ClientResyncMode::DiscardLocal);

    SyncTestFile config_1(tsm, make_schema());
    config_1.sync_config->client_resync_mode = mode;
    std::atomic<bool> did_reset{false};
    config_1.sync_config->notify_after_client_reset = [&](SharedRealm, ThreadSafeReference, bool) {
        did_reset = true;
    };
    StateRealmCounter counter;
    counter.install(config_1);
    auto realm_1 = Realm::get_shared_realm(config_1);
    add_people_and_wait(*realm_1, watcher, 0, 10);
    std::shared_ptr<SyncSession> session_1 = realm_1->sync_session();
    REQUIRE(session_1);

    // Away, with a change of its own
    session_1->pause();
    add_people(*realm_1, 100, 101);

    SyncTestFile config_2(tsm, make_schema());
    auto realm_2 = Realm::get_shared_realm(config_2);
    REQUIRE_FALSE(wait_for_download(*realm_2));
    add_people_and_wait(*realm_2, watcher, 10, 20);
    server.advance_history_clock(100s);
    add_people_and_wait(*realm_2, watcher, 20, 30);
    add_people_and_wait(*realm_2, watcher, 30, 40);

    // Back
    CHECK(*counter.applied == 0);
    session_1->resume();
    timed_wait_for(
        [&] {
            return did_reset.load();
        },
        30s);
    REQUIRE(did_reset);
    CHECK(*counter.applied == 1); // By the fresh copy
    REQUIRE_FALSE(wait_for_download(*realm_1));
    if (mode == ClientResyncMode::Recover) {
        REQUIRE_FALSE(wait_for_upload(*realm_1));
        CHECK(count_people(*realm_1) == 41);
        REQUIRE_FALSE(wait_for_download(*realm_2));
        CHECK(count_people(*realm_2) == 41);
    }
    else {
        CHECK(count_people(*realm_1) == 40);
    }
}


// An application that writes to a new Realm while it downloads a state Realm,
// after the server has trimmed its history: the state Realm is not used, and
// as the client cannot download the history from the start, it is reset. In
// Recover mode, the writes are kept.
TEST_CASE("sync: writes during the download of a state Realm after trimming",
          "[sync][pbs][state realm][client reset]") {
    StateRealmWatcher watcher;
    SyncServer::Config server_config;
    server_config.state_realm_interval = 0s;
    server_config.state_realm_callback = watcher.callback();
    server_config.history_ttl = 15s;
    server_config.history_trim_interval = 1s;
    TestSyncManager tsm({}, server_config);
    auto& server = tsm.sync_server();

    // The history is trimmed up to the newest state Realm, as the only client
    // has all of it
    SyncTestFile config_1(tsm, make_schema());
    auto realm_1 = Realm::get_shared_realm(config_1);
    for (int i = 0; i < 3; ++i) {
        server.advance_history_clock(2s);
        add_people_and_wait(*realm_1, watcher, i * 10, i * 10 + 10);
    }

    // The application writes after the first block has come in
    struct State {
        std::atomic<std::size_t> applied{0};
        std::atomic<bool> first_block{false};
        std::promise<void> first_block_received;
        std::promise<void> written;
    };
    auto state = std::make_shared<State>();
    std::future<void> written = state->written.get_future();
    std::future<void> first_block_received = state->first_block_received.get_future();
    SyncTestFile config_2(tsm, make_schema());
    config_2.sync_config->client_resync_mode = ClientResyncMode::Recover;
    config_2.sync_config->on_sync_client_event_hook =
        [state, written = written.share()](std::weak_ptr<SyncSession>, const SyncClientHookData& data) {
            if (data.event == SyncClientHookEvent::StateRealmApplied)
                ++state->applied;
            if (data.event == SyncClientHookEvent::StateBlockReceived && !state->first_block.exchange(true)) {
                state->first_block_received.set_value();
                written.wait();
            }
            return SyncClientHookAction::NoAction;
        };
    std::atomic<bool> did_reset{false};
    std::atomic<bool> did_recover{false};
    config_2.sync_config->notify_after_client_reset = [&](SharedRealm, ThreadSafeReference, bool recovered) {
        did_recover = recovered;
        did_reset = true;
    };
    auto realm_2 = Realm::get_shared_realm(config_2);
    REQUIRE(first_block_received.wait_for(30s) == std::future_status::ready);
    add_people(*realm_2, 1000, 1001);
    state->written.set_value();

    timed_wait_for(
        [&] {
            return did_reset.load();
        },
        30s);
    REQUIRE(did_reset);
    CHECK(did_recover);
    CHECK(state->applied == 1); // By the fresh copy only
    REQUIRE_FALSE(wait_for_download(*realm_2));
    REQUIRE_FALSE(wait_for_upload(*realm_2));
    CHECK(count_people(*realm_2) == 31);
    REQUIRE_FALSE(wait_for_download(*realm_1));
    CHECK(count_people(*realm_1) == 31);
}


// A client that goes away after the server has integrated an upload, but
// before it hears so, and is then reset after trimming: the server tells it
// how far it got, so that the reset does not recover the change a second time.
TEST_CASE("sync: client reset after trimming recovers only what the server lacks",
          "[sync][pbs][state realm][client reset]") {
    StateRealmWatcher watcher;
    SyncServer::Config server_config;
    server_config.state_realm_interval = 0s;
    server_config.state_realm_callback = watcher.callback();
    server_config.history_ttl = 15s;
    server_config.history_trim_interval = 1s;
    TestSyncManager tsm({}, server_config);
    auto& server = tsm.sync_server();

    Schema schema{
        {"Person", {{"_id", PropertyType::Int, Property::IsPrimary{true}}, {"name", PropertyType::String}}},
        {"Log",
         {{"_id", PropertyType::Int, Property::IsPrimary{true}},
          {"entries", PropertyType::Int | PropertyType::Array}}},
    };
    auto append = [](Realm& realm, int64_t value) {
        realm.begin_transaction();
        TableRef table = realm.read_group().get_table("class_Log");
        Obj obj =
            table->is_empty() ? table->create_object_with_primary_key(1) : table->get_object_with_primary_key(1);
        obj.get_list<Int>("entries").add(value);
        realm.commit_transaction();
    };
    auto entries = [](Realm& realm) {
        realm.refresh();
        std::vector<int64_t> result;
        TableRef table = realm.read_group().get_table("class_Log");
        if (!table->is_empty()) {
            auto list = table->get_object_with_primary_key(1).get_list<Int>("entries");
            for (std::size_t i = 0; i < list.size(); ++i)
                result.push_back(list.get(i));
        }
        return result;
    };

    struct State {
        std::atomic<bool> drop_downloads{false};
        std::atomic<std::int64_t> reported_client_version{-1};
    };
    auto state = std::make_shared<State>();
    SyncTestFile config_1(tsm, schema);
    config_1.sync_config->client_resync_mode = ClientResyncMode::Recover;
    config_1.sync_config->on_sync_client_event_hook = [state](std::weak_ptr<SyncSession>,
                                                              const SyncClientHookData& data) {
        if (data.event == SyncClientHookEvent::DownloadMessageReceived && state->drop_downloads)
            return SyncClientHookAction::EarlyReturn;
        if (data.event == SyncClientHookEvent::ErrorMessageReceived && data.error_info &&
            data.error_info->last_integrated_client_version)
            state->reported_client_version = std::int64_t(*data.error_info->last_integrated_client_version);
        return SyncClientHookAction::NoAction;
    };
    std::atomic<bool> did_reset{false};
    std::atomic<bool> did_recover{false};
    config_1.sync_config->notify_after_client_reset = [&](SharedRealm, ThreadSafeReference, bool recovered) {
        did_recover = recovered;
        did_reset = true;
    };
    auto realm_1 = Realm::get_shared_realm(config_1);
    append(*realm_1, 1);
    REQUIRE_FALSE(wait_for_upload(*realm_1));
    REQUIRE_FALSE(wait_for_download(*realm_1));

    SyncTestFile config_2(tsm, schema);
    auto realm_2 = Realm::get_shared_realm(config_2);
    REQUIRE_FALSE(wait_for_download(*realm_2));
    REQUIRE(entries(*realm_2) == std::vector<int64_t>{1});

    // The server integrates the next change, but its acknowledgement is lost
    state->drop_downloads = true;
    append(*realm_1, 2);
    timed_wait_for(
        [&] {
            return entries(*realm_2).size() == 2;
        },
        30s);
    REQUIRE(entries(*realm_2) == std::vector<int64_t>{1, 2});
    std::shared_ptr<SyncSession> session_1 = realm_1->sync_session();
    REQUIRE(session_1);
    session_1->pause();
    state->drop_downloads = false;

    // Away, with a change that the server does lack
    append(*realm_1, 3);

    // The server sees realm 1 until the pause reaches it, which it has after
    // the first round trip of realm 2
    add_people_and_wait(*realm_2, watcher, 0, 10);
    server.advance_history_clock(100s);
    add_people_and_wait(*realm_2, watcher, 10, 20);

    session_1->resume();
    timed_wait_for(
        [&] {
            return did_reset.load();
        },
        30s);
    REQUIRE(did_reset);
    CHECK(did_recover);
    CHECK(state->reported_client_version > 0);
    REQUIRE_FALSE(wait_for_upload(*realm_1));
    REQUIRE_FALSE(wait_for_download(*realm_1));
    CHECK(entries(*realm_1) == std::vector<int64_t>{1, 2, 3});
    REQUIRE_FALSE(wait_for_download(*realm_2));
    CHECK(entries(*realm_2) == std::vector<int64_t>{1, 2, 3});
}


// An application that opens a Realm asynchronously, so that it is downloaded
// before the schema is written, starts from a state Realm, also once the
// history has been trimmed.
TEST_CASE("sync: async open starts from a state Realm", "[sync][pbs][state realm][async open]") {
    bool trimmed = GENERATE(false, true);
    StateRealmWatcher watcher;
    SyncServer::Config server_config;
    server_config.state_realm_interval = 0s;
    server_config.state_realm_callback = watcher.callback();
    if (trimmed) {
        server_config.history_ttl = 15s;
        server_config.history_trim_interval = 1s;
    }
    TestSyncManager tsm({}, server_config);
    auto& server = tsm.sync_server();

    SyncTestFile config_1(tsm, make_schema());
    auto realm_1 = Realm::get_shared_realm(config_1);
    for (int i = 0; i < 3; ++i) {
        server.advance_history_clock(2s);
        add_people_and_wait(*realm_1, watcher, i * 1000, i * 1000 + 1000);
    }

    // Without a state Realm, the client would fail here
    CHECK((server.get_history_base_version(watcher.virt_path()) > 0) == trimmed);

    SyncTestFile config_2(tsm, make_schema());
    StateRealmCounter counter;
    counter.install(config_2);
    auto realm_2 = successfully_async_open_realm(config_2);
    REQUIRE(realm_2);
    CHECK(*counter.applied == 1);
    CHECK(count_people(*realm_2) == 3000);

    add_people(*realm_2, 5000, 5001);
    REQUIRE_FALSE(wait_for_upload(*realm_2));
    REQUIRE_FALSE(wait_for_download(*realm_1));
    CHECK(count_people(*realm_1) == 3001);
}
