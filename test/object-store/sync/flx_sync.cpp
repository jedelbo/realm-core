// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include <util/test_file.hpp>
#include <util/test_utils.hpp>
#include <util/sync/sync_test_utils.hpp>

#include <realm/db.hpp>
#include <realm/list.hpp>
#include <realm/object-store/impl/realm_coordinator.hpp>
#include <realm/object-store/object_schema.hpp>
#include <realm/object-store/object_store.hpp>
#include <realm/object-store/property.hpp>
#include <realm/object-store/schema.hpp>
#include <realm/object-store/shared_realm.hpp>
#include <realm/object-store/sync/async_open_task.hpp>
#include <realm/object-store/sync/sync_session.hpp>
#include <realm/sync/noinst/client_history_impl.hpp>
#include <realm/sync/noinst/pending_bootstrap_store.hpp>
#include <realm/sync/protocol.hpp>
#include <realm/sync/subscriptions.hpp>

#include <catch2/catch_all.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

// Flexible sync sessions against the sync server: the protocol, and the
// subscription sets going from Pending to Complete. A flexible sync Realm
// syncs with the same server-side Realm as a partition-based Realm of the
// same partition, so a partition-based Realm writes the data here.
//
// These tests check that the objects that the queries select are there. See
// test/test_sync_flx.cpp for the tests that the client gets nothing else, and
// test/test_sync_flx_query.cpp for what queries the server accepts.

using namespace realm;
using namespace std::chrono_literals;

namespace {

Schema make_schema()
{
    return Schema{
        {"Person",
         {{"_id", PropertyType::Int, Property::IsPrimary{true}},
          {"name", PropertyType::String},
          {"scores", PropertyType::Array | PropertyType::Int}}},
        {"Dog",
         {{"_id", PropertyType::Int, Property::IsPrimary{true}},
          {"age", PropertyType::Int},
          {"owner", PropertyType::Object | PropertyType::Nullable, "Person"}}},
    };
}

TableRef people(Realm& realm)
{
    return ObjectStore::table_for_object_type(realm.read_group(), "Person");
}

// Adds people [begin, end), in transactions of `per_transaction`. In each
// transaction, also appends the first of the new people's primary key to the
// scores of person 0, who must be there.
void add_people(Realm& realm, int begin, int end, int per_transaction = 1000)
{
    for (int i = begin; i < end; i += per_transaction) {
        realm.begin_transaction();
        TableRef table = people(realm);
        ColKey name = table->get_column_key("name");
        for (int j = i; j < std::min(end, i + per_transaction); ++j)
            table->create_object_with_primary_key(j).set(name, std::string(100, char('a' + j % 26)));
        table->get_object_with_primary_key(0).get_list<Int>("scores").add(i);
        realm.commit_transaction();
    }
}

void add_person_0(Realm& realm)
{
    realm.begin_transaction();
    people(realm)->create_object_with_primary_key(0);
    realm.commit_transaction();
}

// Replaces the subscriptions of the Realm with one for the people whose
// primary key is at least `min_id`
sync::SubscriptionSet subscribe(Realm& realm, int min_id)
{
    realm.refresh();
    TableRef table = people(realm);
    auto subs = realm.get_latest_subscription_set().make_mutable_copy();
    subs.clear();
    subs.insert_or_assign(table->where().greater_equal(table->get_primary_key_column(), min_id));
    return subs.commit();
}

// Replaces the subscriptions of the Realm with one for the objects of the
// class that match the query
sync::SubscriptionSet subscribe(Realm& realm, StringData class_name, const std::string& query)
{
    realm.refresh();
    TableRef table = ObjectStore::table_for_object_type(realm.read_group(), class_name);
    auto subs = realm.get_latest_subscription_set().make_mutable_copy();
    subs.clear();
    subs.insert_or_assign(table->query(query));
    return subs.commit();
}

sync::SubscriptionSet::State wait_until_complete(const sync::SubscriptionSet& subs)
{
    return subs.get_state_change_notification(sync::SubscriptionSet::State::Complete).get();
}

bool has_people(Realm& realm, int begin, int end)
{
    realm.refresh();
    TableRef table = people(realm);
    for (int i = begin; i < end; ++i) {
        if (!table->find_primary_key(i))
            return false;
    }
    return true;
}

// Counts the DOWNLOAD messages of bootstraps
struct BootstrapCounter {
    std::shared_ptr<std::atomic<int>> more_to_come = std::make_shared<std::atomic<int>>(0);
    std::shared_ptr<std::atomic<int>> last_in_batch = std::make_shared<std::atomic<int>>(0);

    void install(SyncTestFile& config)
    {
        config.sync_config->on_sync_client_event_hook =
            [more_to_come = more_to_come, last_in_batch = last_in_batch](std::weak_ptr<SyncSession>,
                                                                         const SyncClientHookData& data) {
                if (data.event == SyncClientHookEvent::BootstrapMessageProcessed) {
                    if (data.batch_state == sync::DownloadBatchState::LastInBatch)
                        ++*last_in_batch;
                    else
                        ++*more_to_come;
                }
                return SyncClientHookAction::NoAction;
            };
    }
};

// A partition-based Realm, which writes the data that the flexible sync
// Realms download. It starts with people [0, num_people).
struct Writer {
    SyncTestFile config;
    SharedRealm realm;

    Writer(TestSyncManager& tsm, int num_people)
        : config(tsm, make_schema())
        , realm(Realm::get_shared_realm(config))
    {
        add_person_0(*realm);
        add_people(1, num_people);
    }

    // Adds people [begin, end), and waits until the server has them
    void add_people(int begin, int end)
    {
        ::add_people(*realm, begin, end);
        REQUIRE_FALSE(wait_for_upload(*realm));
    }

    // Erases people [begin, end), and waits until the server has done so
    void erase_people(int begin, int end)
    {
        realm->begin_transaction();
        TableRef table = people(*realm);
        for (int i = begin; i < end; ++i)
            table->get_object_with_primary_key(i).remove();
        realm->commit_transaction();
        REQUIRE_FALSE(wait_for_upload(*realm));
    }
};

// A sync server whose DOWNLOAD messages are so small that the bootstrap of a
// few hundred people needs many of them
SyncServer::Config small_download_messages()
{
    SyncServer::Config config;
    config.max_download_size = 1024;
    return config;
}

using HookFunction = std::function<SyncClientHookAction(std::weak_ptr<SyncSession>, const SyncClientHookData&)>;

// A copy of the config, with a sync config of its own, which has the hook
Realm::Config with_hook(const SyncTestFile& config, HookFunction hook)
{
    Realm::Config config_2 = config;
    config_2.sync_config = std::make_shared<SyncConfig>(*config.sync_config);
    config_2.sync_config->on_sync_client_event_hook = std::move(hook);
    return config_2;
}

// The Realm file of the config, opened without a sync session, to look at
// what the client has stored
DBRef open_without_sync(const Realm::Config& config)
{
    DBOptions options;
    if (!config.encryption_key.empty())
        options.encryption_key = config.encryption_key.data();
    return DB::create(sync::make_client_replication(), config.path, options);
}

// Opens a flexible sync Realm, subscribes to all people, and waits until the
// hook of the config calls `interrupted()`. Then closes the Realm, so that
// the file can be looked at, and opened again.
void interrupt_first_bootstrap(const Realm::Config& config, const std::function<bool()>& interrupted)
{
    {
        auto realm = Realm::get_shared_realm(config);
        subscribe(*realm, 0);
        timed_wait_for(interrupted, 30s);
        realm->sync_session()->shutdown_and_wait();
        realm->close();
    }
    REQUIRE_FALSE(_impl::RealmCoordinator::get_existing_coordinator(config.path));
}

// The client has stored a bootstrap of subscription set 1, for all people,
// or a part of it, and has not applied any of it
void check_bootstrap_not_applied(const DBRef& db)
{
    auto tr = db->start_read();
    ConstTableRef table = tr->get_table("class_Person");
    REQUIRE(table);
    CHECK(table->is_empty());

    auto store = sync::SubscriptionStore::create(db);
    auto version_info = store->get_version_info();
    CHECK(version_info.latest == 1);
    CHECK(version_info.active == 0);
    auto latest = store->get_latest();
    CHECK(latest.state() == sync::SubscriptionSet::State::Bootstrapping);
    REQUIRE(latest.size() == 1);
    CHECK(latest.at(0).object_class_name == "Person");
}

// A bootstrap that the client has stored and not yet applied
struct StoredBootstrap {
    std::int64_t query_version;
    bool complete;
    std::size_t num_changesets;
};

StoredBootstrap get_stored_bootstrap(const DBRef& db)
{
    sync::PendingBootstrapStore store(db, *util::Logger::get_default_logger(), nullptr);
    REQUIRE(store.has_pending());
    auto stats = store.pending_stats();
    auto batch = store.peek_pending(*db->start_read(), 16 * 1024 * 1024);
    return {stats.query_version, bool(batch.progress), stats.pending_changesets};
}

} // unnamed namespace


TEST_CASE("flx: subscription sets are bootstrapped and completed", "[sync][flx]") {
    TestSyncManager tsm;

    Writer writer(tsm, 100);

    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});
    BootstrapCounter counter;
    counter.install(config);
    auto realm = Realm::get_shared_realm(config);

    auto subs_1 = subscribe(*realm, 50);
    CHECK(wait_until_complete(subs_1) == sync::SubscriptionSet::State::Complete);
    CHECK(*counter.last_in_batch >= 1);
    CHECK(realm->get_active_subscription_set().version() == subs_1.version());
    CHECK(has_people(*realm, 50, 100));

    // Changes follow, for the active subscription set
    writer.add_people(100, 150);
    REQUIRE_FALSE(wait_for_download(*realm));
    CHECK(has_people(*realm, 100, 150));

    // A new subscription set gets a bootstrap of its own
    int bootstraps = *counter.last_in_batch;
    auto subs_2 = subscribe(*realm, 0);
    CHECK(wait_until_complete(subs_2) == sync::SubscriptionSet::State::Complete);
    CHECK(*counter.last_in_batch == bootstraps + 1);
    CHECK(realm->get_active_subscription_set().version() == subs_2.version());
    CHECK(has_people(*realm, 0, 150));

    // Several in a row, without waiting. Each one before the last is
    // superseded, or completed and then superseded.
    auto subs_3 = subscribe(*realm, 10);
    auto subs_4 = subscribe(*realm, 20);
    auto subs_5 = subscribe(*realm, 30);
    CHECK(wait_until_complete(subs_5) == sync::SubscriptionSet::State::Complete);
    CHECK(realm->get_active_subscription_set().version() == subs_5.version());
    for (auto& subs : {subs_3, subs_4}) {
        auto state = wait_until_complete(subs);
        CHECK((state == sync::SubscriptionSet::State::Complete || state == sync::SubscriptionSet::State::Superseded));
    }
    CHECK(has_people(*realm, 30, 150));
}


TEST_CASE("flx: a session resumes with its active subscription set", "[sync][flx]") {
    TestSyncManager tsm;

    Writer writer(tsm, 1);

    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});
    auto realm = Realm::get_shared_realm(config);
    auto subs = subscribe(*realm, 0);
    CHECK(wait_until_complete(subs) == sync::SubscriptionSet::State::Complete);

    auto session = tsm.sync_manager()->get_existing_session(config.path);
    REQUIRE(session);
    session->pause();
    writer.add_people(1, 50);
    session->resume();

    REQUIRE_FALSE(wait_for_download(*realm));
    CHECK(has_people(*realm, 0, 50));
    CHECK(realm->get_active_subscription_set().version() == subs.version());
    CHECK(realm->get_active_subscription_set().state() == sync::SubscriptionSet::State::Complete);

    // And a new subscription set, made while the session was paused, is
    // bootstrapped after it resumes
    session->pause();
    writer.add_people(50, 60);
    auto subs_2 = subscribe(*realm, 1);
    session->resume();
    CHECK(wait_until_complete(subs_2) == sync::SubscriptionSet::State::Complete);
    CHECK(has_people(*realm, 1, 60));
}


TEST_CASE("flx: the server refuses queries that do not depend on the object alone", "[sync][flx]") {
    TestSyncManager tsm;

    Writer writer(tsm, 10);

    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});
    auto realm = Realm::get_shared_realm(config);
    auto subs_1 = subscribe(*realm, 5);
    CHECK(wait_until_complete(subs_1) == sync::SubscriptionSet::State::Complete);

    // Through a link to another object
    auto subs_2 = subscribe(*realm, "Dog", "owner.name == 'x'");
    auto result = subs_2.get_state_change_notification(sync::SubscriptionSet::State::Complete).get_no_throw();
    REQUIRE_FALSE(result.is_ok());
    CHECK(result.get_status().code() == ErrorCodes::SubscriptionFailed);
    CHECK_THAT(result.get_status().reason(),
               Catch::Matchers::ContainsSubstring("'owner' is a link to an object that is not embedded"));
    subs_2 = realm->get_latest_subscription_set();
    CHECK(subs_2.state() == sync::SubscriptionSet::State::Error);
    CHECK_THAT(std::string(subs_2.error_str()), Catch::Matchers::ContainsSubstring("Query of class 'Dog' refused"));
    CHECK(realm->get_active_subscription_set().version() == subs_1.version());

    // The session goes on, and the next subscription set is bootstrapped
    auto subs_3 = subscribe(*realm, 2);
    CHECK(wait_until_complete(subs_3) == sync::SubscriptionSet::State::Complete);
    CHECK(realm->get_active_subscription_set().version() == subs_3.version());
    CHECK(has_people(*realm, 2, 10));
}


TEST_CASE("flx: a subscription to a class that the client has just created", "[sync][flx]") {
    TestSyncManager tsm;

    // The server-side Realm has only Person, and the client brings Cat. The
    // server compiles the queries for Cat once it has integrated the
    // client's changeset that creates the class.
    Writer writer(tsm, 1);

    Schema schema = make_schema();
    std::vector<ObjectSchema> object_schemas(schema.begin(), schema.end());
    object_schemas.push_back(
        {"Cat", {{"_id", PropertyType::Int, Property::IsPrimary{true}}, {"lives", PropertyType::Int}}});
    SyncTestFile config(tsm.fake_user("flx"), Schema{object_schemas}, SyncConfig::FLXSyncEnabled{});
    auto realm = Realm::get_shared_realm(config);
    auto subs = subscribe(*realm, "Cat", "lives > 3");
    CHECK(wait_until_complete(subs) == sync::SubscriptionSet::State::Complete);
    CHECK(realm->get_active_subscription_set().version() == subs.version());
}


// The server refuses the changes of a flexible sync client to objects, and
// does not let it recover them. The client resets, unless the application
// handles the error, and the reset discards the changes.
TEST_CASE("flx: the server refuses changes to objects", "[sync][flx][client reset]") {
    TestSyncManager tsm;
    Writer writer(tsm, 10);

    auto mode = GENERATE(ClientResyncMode::Manual, ClientResyncMode::DiscardLocal, ClientResyncMode::RecoverOrDiscard,
                         ClientResyncMode::Recover);
    struct State {
        std::mutex mutex;
        std::optional<SyncError> error;
        bool did_reset = false;
    };
    auto state = std::make_shared<State>();
    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});
    config.sync_config->client_resync_mode = mode;
    config.sync_config->error_handler = [state](std::shared_ptr<SyncSession>, SyncError error) {
        std::lock_guard lock{state->mutex};
        state->error = std::move(error);
    };
    config.sync_config->notify_after_client_reset = [state](SharedRealm, ThreadSafeReference, bool) {
        std::lock_guard lock{state->mutex};
        state->did_reset = true;
    };
    auto realm = Realm::get_shared_realm(config);
    auto subs = subscribe(*realm, 5);
    REQUIRE(wait_until_complete(subs) == sync::SubscriptionSet::State::Complete);
    REQUIRE(has_people(*realm, 5, 10));

    realm->begin_transaction();
    people(*realm)->create_object_with_primary_key(100);
    people(*realm)->get_object_with_primary_key(5).set("name", "changed");
    realm->commit_transaction();

    bool manual = (mode == ClientResyncMode::Manual);
    bool fails = (manual || mode == ClientResyncMode::Recover);
    timed_wait_for(
        [&] {
            std::lock_guard lock{state->mutex};
            return fails ? state->error.has_value() : state->did_reset;
        },
        30s);
    {
        std::lock_guard lock{state->mutex};
        if (fails) {
            REQUIRE(state->error);
            CHECK(state->error->status ==
                  (manual ? ErrorCodes::SyncWriteNotAllowed : ErrorCodes::AutoClientResetFailed));
            CHECK(state->error->status.reason().find("class 'Person'") != std::string::npos);
            if (manual)
                CHECK(state->error->server_requests_action == sync::ProtocolErrorInfo::Action::ClientResetNoRecovery);
        }
        else {
            REQUIRE(state->did_reset);
            CHECK_FALSE(state->error);
        }
    }

    // The server has none of the changes
    REQUIRE_FALSE(wait_for_download(*writer.realm));
    writer.realm->refresh();
    CHECK_FALSE(people(*writer.realm)->find_primary_key(100));
    CHECK(people(*writer.realm)->get_object_with_primary_key(5).get<String>("name") != "changed");
    if (fails)
        return;

    // The client has the server's objects again, and goes on downloading
    realm->refresh();
    CHECK_FALSE(people(*realm)->find_primary_key(100));
    CHECK(people(*realm)->get_object_with_primary_key(5).get<String>("name") != "changed");
    CHECK(realm->get_active_subscription_set().version() == subs.version());
    CHECK(realm->get_active_subscription_set().state() == sync::SubscriptionSet::State::Complete);
    writer.add_people(10, 11);
    REQUIRE_FALSE(wait_for_download(*realm));
    CHECK(has_people(*realm, 5, 11));
}


// The client stores the DOWNLOAD messages of a bootstrap, and applies them
// all at once when it has the last one, so that it never has objects of a
// part of a bootstrap only. If the bootstrap is interrupted before the last
// message, the next session gets the bootstrap from the start. Otherwise the
// stored bootstrap is applied when the session starts.
TEST_CASE("flx: bootstraps are applied whole", "[sync][flx][bootstrap]") {
    TestSyncManager tsm({}, small_download_messages());
    Writer writer(tsm, 200);
    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});
    // So that the client applies the bootstrap in several transactions
    config.sync_config->flx_bootstrap_batch_size_bytes = 1024;

    struct State {
        std::mutex mutex;
        bool interrupted = false;
        int num_messages = 0;
        std::size_t num_changesets = 0;
        std::optional<sync::DownloadBatchState> batch_state;
        std::optional<sync::SubscriptionSet::State> subs_state;
        std::optional<SyncError> error;
    };
    auto state = std::make_shared<State>();
    auto interrupted = [state] {
        std::lock_guard lock{state->mutex};
        return state->interrupted;
    };
    auto check_all_people = [&](int end) {
        auto realm = Realm::get_shared_realm(config);
        CHECK(wait_until_complete(realm->get_latest_subscription_set()) == sync::SubscriptionSet::State::Complete);
        realm->refresh();
        CHECK(people(*realm)->size() == std::size_t(end));
        CHECK(has_people(*realm, 0, end));
        CHECK(realm->get_active_subscription_set().version() == 1);
        CHECK(realm->get_latest_subscription_set().version() == 1);
    };

    SECTION("the session is closed when the second message arrives") {
        auto hook = [state](std::weak_ptr<SyncSession> weak_session, const SyncClientHookData& data) {
            if (data.event != SyncClientHookEvent::DownloadMessageReceived || data.query_version != 1)
                return SyncClientHookAction::NoAction;
            auto session = weak_session.lock();
            if (!session)
                return SyncClientHookAction::NoAction;
            {
                std::lock_guard lock{state->mutex};
                if (++state->num_messages < 2)
                    return SyncClientHookAction::NoAction;
                state->batch_state = data.batch_state;
                state->subs_state = session->get_flx_subscription_store()->get_latest().state();
            }
            session->close();
            std::lock_guard lock{state->mutex};
            state->interrupted = true;
            return SyncClientHookAction::TriggerReconnect;
        };
        interrupt_first_bootstrap(with_hook(config, hook), interrupted);
        CHECK(state->batch_state == sync::DownloadBatchState::MoreToCome);
        CHECK(state->subs_state == sync::SubscriptionSet::State::Bootstrapping);
        check_bootstrap_not_applied(open_without_sync(config));
        check_all_people(200);
    }

    SECTION("the connection is lost before the last message") {
        auto hook = [state](std::weak_ptr<SyncSession> weak_session, const SyncClientHookData& data) {
            if (data.event != SyncClientHookEvent::BootstrapMessageProcessed || data.query_version != 1 ||
                data.batch_state != sync::DownloadBatchState::MoreToCome)
                return SyncClientHookAction::NoAction;
            auto session = weak_session.lock();
            if (!session)
                return SyncClientHookAction::NoAction;
            session->force_close();
            std::lock_guard lock{state->mutex};
            state->interrupted = true;
            return SyncClientHookAction::TriggerReconnect;
        };
        interrupt_first_bootstrap(with_hook(config, hook), interrupted);
        {
            DBRef db = open_without_sync(config);
            StoredBootstrap stored = get_stored_bootstrap(db);
            CHECK(stored.query_version == 1);
            CHECK_FALSE(stored.complete);
            check_bootstrap_not_applied(db);
        }

        // People that the stored part of the bootstrap has would be left
        // behind if it were applied with the bootstrap of the next session
        writer.erase_people(180, 200);
        check_all_people(180);
    }

    SECTION("the connection is lost after the last message, before it is applied") {
        auto hook = [state](std::weak_ptr<SyncSession> weak_session, const SyncClientHookData& data) {
            if (data.event != SyncClientHookEvent::BootstrapMessageProcessed || data.query_version != 1)
                return SyncClientHookAction::NoAction;
            auto session = weak_session.lock();
            if (!session)
                return SyncClientHookAction::NoAction;
            {
                std::lock_guard lock{state->mutex};
                ++state->num_messages;
                state->num_changesets += data.num_changesets;
                if (data.batch_state != sync::DownloadBatchState::LastInBatch)
                    return SyncClientHookAction::NoAction;
            }
            session->force_close();
            std::lock_guard lock{state->mutex};
            state->interrupted = true;
            return SyncClientHookAction::TriggerReconnect;
        };
        interrupt_first_bootstrap(with_hook(config, hook), interrupted);
        CHECK(state->num_messages > 2);
        {
            DBRef db = open_without_sync(config);
            StoredBootstrap stored = get_stored_bootstrap(db);
            CHECK(stored.query_version == 1);
            CHECK(stored.complete);
            CHECK(stored.num_changesets == state->num_changesets);
            check_bootstrap_not_applied(db);
        }

        // The next session applies the stored bootstrap before it downloads
        // anything, and then downloads the erasures
        writer.erase_people(180, 200);
        struct Seen {
            sync::SubscriptionStore::VersionInfo version_info;
            sync::SubscriptionSet::State subs_state;
            std::size_t num_people;
        };
        auto seen = std::make_shared<std::optional<Seen>>();
        auto hook_2 = [state, seen](std::weak_ptr<SyncSession> weak_session, const SyncClientHookData& data) {
            if (data.event != SyncClientHookEvent::DownloadMessageReceived)
                return SyncClientHookAction::NoAction;
            auto session = weak_session.lock();
            if (!session)
                return SyncClientHookAction::NoAction;
            std::lock_guard lock{state->mutex};
            if (*seen)
                return SyncClientHookAction::NoAction;
            auto store = session->get_flx_subscription_store();
            auto tr = SyncSession::OnlyForTesting::get_db(*session)->start_read();
            *seen =
                Seen{store->get_version_info(), store->get_latest().state(), tr->get_table("class_Person")->size()};
            return SyncClientHookAction::NoAction;
        };
        {
            auto realm = Realm::get_shared_realm(with_hook(config, hook_2));
            CHECK(wait_until_complete(realm->get_latest_subscription_set()) ==
                  sync::SubscriptionSet::State::Complete);
            realm->sync_session()->shutdown_and_wait();
        }
        {
            std::lock_guard lock{state->mutex};
            REQUIRE(*seen);
            const Seen& s = **seen;
            CHECK(s.version_info.active == 1);
            CHECK(s.version_info.latest == 1);
            CHECK(s.version_info.pending_mark == 1);
            CHECK(s.subs_state == sync::SubscriptionSet::State::AwaitingMark);
            CHECK(s.num_people == 200);
        }
        check_all_people(180);
    }

    SECTION("an exception while the stored bootstrap is applied when the session starts") {
        auto hook = [state](std::weak_ptr<SyncSession> weak_session, const SyncClientHookData& data) {
            if (data.event != SyncClientHookEvent::BootstrapMessageProcessed || data.query_version != 1 ||
                data.batch_state != sync::DownloadBatchState::LastInBatch)
                return SyncClientHookAction::NoAction;
            auto session = weak_session.lock();
            if (!session)
                return SyncClientHookAction::NoAction;
            session->close();
            std::lock_guard lock{state->mutex};
            state->interrupted = true;
            return SyncClientHookAction::EarlyReturn;
        };
        interrupt_first_bootstrap(with_hook(config, hook), interrupted);
        {
            DBRef db = open_without_sync(config);
            CHECK(get_stored_bootstrap(db).complete);
            check_bootstrap_not_applied(db);
        }

        struct NovelException : std::exception {
            const char* what() const noexcept override
            {
                return "Oh no, a really weird exception happened!";
            }
        };
        auto hook_2 = [state, thrown = false](std::weak_ptr<SyncSession>, const SyncClientHookData& data) mutable {
            std::lock_guard lock{state->mutex};
            if (data.event == SyncClientHookEvent::DownloadMessageReceived)
                ++state->num_messages;
            if (data.event != SyncClientHookEvent::BootstrapBatchAboutToProcess || std::exchange(thrown, true))
                return SyncClientHookAction::NoAction;
            state->batch_state = data.batch_state;
            throw NovelException{};
        };
        Realm::Config config_2 = with_hook(config, hook_2);
        config_2.sync_config->error_handler = [state](std::shared_ptr<SyncSession>, SyncError error) {
            std::lock_guard lock{state->mutex};
            state->error = std::move(error);
        };
        state->num_messages = 0;
        auto realm = Realm::get_shared_realm(config_2);
        timed_wait_for(
            [&] {
                std::lock_guard lock{state->mutex};
                return state->error.has_value();
            },
            30s);
        std::lock_guard lock{state->mutex};
        // Before anything was downloaded
        CHECK(state->num_messages == 0);
        REQUIRE(state->error);
        CHECK_FALSE(state->error->is_fatal);
        CHECK(state->error->server_requests_action == sync::ProtocolErrorInfo::Action::Warning);
        CHECK(state->error->status == ErrorCodes::UnknownError);
        CHECK_THAT(state->error->status.reason(),
                   Catch::Matchers::ContainsSubstring("Oh no, a really weird exception happened!"));
    }

    SECTION("an integration error while the bootstrap is applied") {
        Status error_status(ErrorCodes::OutOfMemory, "no more memory!");
        auto hook = [state, error_status](std::weak_ptr<SyncSession>, const SyncClientHookData& data) {
            if (data.event != SyncClientHookEvent::BootstrapBatchAboutToProcess || data.query_version != 1 ||
                data.batch_state != sync::DownloadBatchState::MoreToCome)
                return SyncClientHookAction::NoAction;
            throw sync::IntegrationException(error_status);
        };
        Realm::Config config_2 = with_hook(config, hook);
        config_2.sync_config->error_handler = [state](std::shared_ptr<SyncSession>, SyncError error) {
            std::lock_guard lock{state->mutex};
            state->error = std::move(error);
            state->interrupted = true;
        };
        interrupt_first_bootstrap(config_2, interrupted);
        {
            std::lock_guard lock{state->mutex};
            REQUIRE(state->error);
            CHECK(state->error->status == error_status);
            CHECK(state->error->status.reason() == error_status.reason());
        }
        {
            DBRef db = open_without_sync(config);
            CHECK(get_stored_bootstrap(db).complete);
            check_bootstrap_not_applied(db);
        }
        check_all_people(200);
    }
}


// The client applies a bootstrap in several transactions, if it is large,
// but no other transaction comes in between
TEST_CASE("flx: a bootstrap is applied without interruption", "[sync][flx][bootstrap]") {
    TestSyncManager tsm({}, small_download_messages());
    Writer writer(tsm, 200);
    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});
    config.sync_config->flx_bootstrap_batch_size_bytes = 1024;

    struct State {
        std::mutex mutex;
        std::condition_variable cv;
        bool allow_to_commit = false;
        bool done = false;
        int num_transactions = 0;
        DB::version_type bootstrap_version = 0;
        DB::version_type user_commit_version = 0;
        std::thread thread;
    };
    auto state = std::make_shared<State>();
    config.sync_config->on_sync_client_event_hook = [state](std::weak_ptr<SyncSession> weak_session,
                                                            const SyncClientHookData& data) {
        if (data.event != SyncClientHookEvent::DownloadMessageIntegrated || data.query_version != 1)
            return SyncClientHookAction::NoAction;
        auto session = weak_session.lock();
        if (!session)
            return SyncClientHookAction::NoAction;
        DBRef db = SyncSession::OnlyForTesting::get_db(*session);
        std::unique_lock lock{state->mutex};
        ++state->num_transactions;
        if (data.batch_state == sync::DownloadBatchState::MoreToCome) {
            if (!state->thread.joinable()) {
                // A local commit, which waits for the bootstrap
                state->thread = std::thread([state, db] {
                    WriteTransaction wt(db);
                    wt.get_table("class_Person")->create_object_with_primary_key(1'000'000);
                    std::unique_lock lock{state->mutex};
                    state->cv.wait(lock, [&] {
                        return state->allow_to_commit;
                    });
                    state->user_commit_version = wt.commit();
                });
            }
            return SyncClientHookAction::NoAction;
        }
        state->bootstrap_version = db->start_read()->get_version();
        state->allow_to_commit = true;
        state->done = true;
        state->cv.notify_all();
        lock.unlock();
        // So that the local commit is not uploaded
        session->force_close();
        return SyncClientHookAction::NoAction;
    };

    auto realm = Realm::get_shared_realm(config);
    subscribe(*realm, 0);
    timed_wait_for(
        [&] {
            std::lock_guard lock{state->mutex};
            return state->done;
        },
        30s);
    REQUIRE(state->thread.joinable());
    state->thread.join();
    CHECK(state->num_transactions > 1);
    CHECK(state->user_commit_version == state->bootstrap_version + 1);
}


// A new Realm gets a DOWNLOAD message for subscription set 0 in each session,
// and the set is complete
TEST_CASE("flx: pause and resume while bootstrapping subscription set 0", "[sync][flx][bootstrap]") {
    TestSyncManager tsm;
    Writer writer(tsm, 10);
    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});
    auto count = std::make_shared<std::atomic<int>>(0);
    config.sync_config->on_sync_client_event_hook = [count](std::weak_ptr<SyncSession> weak_session,
                                                            const SyncClientHookData& data) {
        auto session = weak_session.lock();
        if (!session || data.event != SyncClientHookEvent::DownloadMessageIntegrated)
            return SyncClientHookAction::NoAction;
        // Pause and resume the first session after it has integrated the
        // DOWNLOAD message
        if ((*count)++ == 0) {
            session->pause();
            session->resume();
        }
        return SyncClientHookAction::NoAction;
    };
    auto realm = Realm::get_shared_realm(config);
    timed_wait_for(
        [&] {
            return *count >= 2;
        },
        30s);
    REQUIRE_FALSE(wait_for_download(*realm));
    CHECK(*count == 2);
    auto active = realm->get_active_subscription_set();
    CHECK(active.version() == 0);
    CHECK(active.state() == sync::SubscriptionSet::State::Complete);
}


// A subscription set is complete when the client has the MARK message, and
// with it everything that the server had when it sent the MARK message, also
// if the session ends between the bootstrap and the MARK message
TEST_CASE("flx: a subscription set waits for MARK after its bootstrap", "[sync][flx][bootstrap]") {
    TestSyncManager tsm;
    Writer writer(tsm, 10);
    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});

    struct State {
        std::mutex mutex;
        bool bootstrapped = false;
        std::optional<sync::SubscriptionSet::State> subs_state;
        std::optional<bool> had_person_100;
    };
    auto state = std::make_shared<State>();
    bool pause = GENERATE(true, false);
    config.sync_config->on_sync_client_event_hook = [state, pause](std::weak_ptr<SyncSession> weak_session,
                                                                   const SyncClientHookData& data) {
        if (data.event != SyncClientHookEvent::BootstrapProcessed || data.query_version != 1)
            return SyncClientHookAction::NoAction;
        auto session = weak_session.lock();
        if (!session)
            return SyncClientHookAction::NoAction;
        {
            std::lock_guard lock{state->mutex};
            if (state->subs_state)
                return SyncClientHookAction::NoAction;
            state->subs_state = session->get_flx_subscription_store()->get_latest().state();
            auto tr = SyncSession::OnlyForTesting::get_db(*session)->start_read();
            state->had_person_100 = bool(tr->get_table("class_Person")->find_primary_key(100));
        }
        if (pause)
            session->pause();
        std::lock_guard lock{state->mutex};
        state->bootstrapped = true;
        return pause ? SyncClientHookAction::NoAction : SyncClientHookAction::TriggerReconnect;
    };
    auto realm = Realm::get_shared_realm(config);
    auto subs = subscribe(*realm, 5);
    auto complete = subs.get_state_change_notification(sync::SubscriptionSet::State::Complete);
    timed_wait_for(
        [&] {
            std::lock_guard lock{state->mutex};
            return state->bootstrapped;
        },
        30s);
    {
        std::lock_guard lock{state->mutex};
        CHECK(state->subs_state == sync::SubscriptionSet::State::AwaitingMark);
        CHECK(state->had_person_100 == false);
    }

    if (pause) {
        // The wait ends with the session
        REQUIRE(complete.is_ready());
        CHECK_FALSE(std::move(complete).get_no_throw().is_ok());
        subs.refresh();
        CHECK(subs.state() == sync::SubscriptionSet::State::AwaitingMark);

        // A change that the server has before the MARK message of the next
        // session
        writer.add_people(100, 101);
        realm->sync_session()->resume();
    }
    CHECK(wait_until_complete(subs) == sync::SubscriptionSet::State::Complete);
    realm->refresh();
    CHECK(has_people(*realm, 5, 10));
    CHECK(bool(people(*realm)->find_primary_key(100)) == pause);
    CHECK(realm->get_active_subscription_set().version() == subs.version());
}


// The client sends no UPLOAD message while it receives a bootstrap. After it,
// the client acknowledges the server versions that it has downloaded, and it
// sends no UPLOAD message for a commit that changes nothing.
TEST_CASE("flx: no upload during bootstraps", "[sync][flx][bootstrap]") {
    TestSyncManager tsm({}, small_download_messages());
    Writer writer(tsm, 200);
    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});

    enum class TestState { start, bootstrap_in_progress, bootstrap_processed, bootstrap_ack };
    struct State {
        TestingStateMachine<TestState> machine{TestState::start};
        int num_bootstrap_messages = 0;
        int num_unexpected = 0;
    };
    auto state = std::make_shared<State>();
    config.sync_config->on_sync_client_event_hook = [state](std::weak_ptr<SyncSession>,
                                                            const SyncClientHookData& data) {
        if (data.query_version == 0)
            return SyncClientHookAction::NoAction;
        state->machine.transition_with([&](TestState cur) -> std::optional<TestState> {
            if (data.event == SyncClientHookEvent::BootstrapMessageProcessed) {
                ++state->num_bootstrap_messages;
                if (cur != TestState::start && cur != TestState::bootstrap_in_progress)
                    ++state->num_unexpected;
                return TestState::bootstrap_in_progress;
            }
            if (data.event == SyncClientHookEvent::DownloadMessageIntegrated &&
                data.batch_state == sync::DownloadBatchState::LastInBatch) {
                if (cur != TestState::bootstrap_in_progress)
                    ++state->num_unexpected;
                return TestState::bootstrap_processed;
            }
            if (data.event == SyncClientHookEvent::UploadMessageSent) {
                // Uploads are allowed before a bootstrap starts
                if (cur == TestState::start)
                    return std::nullopt;
                if (cur != TestState::bootstrap_processed)
                    ++state->num_unexpected;
                return TestState::bootstrap_ack;
            }
            return std::nullopt;
        });
        return SyncClientHookAction::NoAction;
    };

    auto realm = Realm::get_shared_realm(config);
    subscribe(*realm, 0);
    // A server version for the client to acknowledge, which it downloads
    // after the bootstrap, as the bootstrap is of the server version when it
    // started
    REQUIRE(state->machine.wait_until(
        [](TestState cur) {
            return cur != TestState::start;
        },
        30s));
    writer.add_people(200, 201);
    REQUIRE(state->machine.wait_for(TestState::bootstrap_ack, 30s));

    // Committing an empty changeset does not upload a message
    realm->begin_transaction();
    realm->commit_transaction();
    // Give the sync client the chance to send an upload after MARK
    REQUIRE_FALSE(wait_for_download(*realm));
    CHECK(has_people(*realm, 0, 201));
    state->machine.transition_with([&](TestState) -> std::optional<TestState> {
        CHECK(state->num_bootstrap_messages > 1);
        CHECK(state->num_unexpected == 0);
        return std::nullopt;
    });
}


// Subscription sets that the client has not yet sent when the session ends
// are sent in the next one
TEST_CASE("flx: pending subscription sets are sent again after reconnecting", "[sync][flx]") {
    TestSyncManager tsm({}, small_download_messages());
    Writer writer(tsm, 200);
    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});

    struct State {
        std::mutex mutex;
        bool interrupted = false;
        std::int64_t latest_version = 0;
    };
    auto state = std::make_shared<State>();
    auto hook = [state](std::weak_ptr<SyncSession> weak_session, const SyncClientHookData& data) {
        if ((data.event != SyncClientHookEvent::BootstrapMessageProcessed &&
             data.event != SyncClientHookEvent::BootstrapProcessed) ||
            data.query_version != 1)
            return SyncClientHookAction::NoAction;
        auto session = weak_session.lock();
        if (!session)
            return SyncClientHookAction::NoAction;
        auto store = session->get_flx_subscription_store();
        // A new subscription set for each message of the bootstrap of the
        // first one
        if (data.event == SyncClientHookEvent::BootstrapMessageProcessed) {
            store->get_latest().make_mutable_copy().commit();
            return SyncClientHookAction::NoAction;
        }
        std::lock_guard lock{state->mutex};
        state->latest_version = store->get_latest().version();
        state->interrupted = true;
        return SyncClientHookAction::TriggerReconnect;
    };
    interrupt_first_bootstrap(with_hook(config, hook), [state] {
        std::lock_guard lock{state->mutex};
        return state->interrupted;
    });
    CHECK(state->latest_version > 2);
    {
        auto store = sync::SubscriptionStore::create(open_without_sync(config));
        auto version_info = store->get_version_info();
        CHECK(version_info.latest == state->latest_version);
        CHECK(version_info.latest > version_info.active);
    }

    auto realm = Realm::get_shared_realm(config);
    auto latest = realm->get_latest_subscription_set();
    CHECK(latest.version() == state->latest_version);
    CHECK(wait_until_complete(latest) == sync::SubscriptionSet::State::Complete);
    CHECK(realm->get_active_subscription_set().version() == state->latest_version);
    CHECK(has_people(*realm, 0, 200));
}


TEST_CASE("flx: subscriptions persist after closing and reopening", "[sync][flx]") {
    TestSyncManager tsm;
    Writer writer(tsm, 10);
    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});
    {
        auto realm = Realm::get_shared_realm(config);
        subscribe(*realm, 5);
        realm->close();
    }
    auto realm = Realm::get_shared_realm(config);
    auto latest = realm->get_latest_subscription_set();
    CHECK(latest.version() == 1);
    CHECK(latest.size() == 1);
    CHECK(wait_until_complete(latest) == sync::SubscriptionSet::State::Complete);
    CHECK(has_people(*realm, 5, 10));
}


// A wait for a subscription set ends when the session becomes inactive, or
// gets a fatal error
TEST_CASE("flx: pending waits for subscription sets end with the session", "[sync][flx]") {
    TestSyncManager tsm;
    Writer writer(tsm, 10);
    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});
    config.sync_config->client_resync_mode = ClientResyncMode::Manual;
    struct State {
        std::mutex mutex;
        std::optional<SyncError> error;
        std::optional<Status> upload_status;
    };
    auto state = std::make_shared<State>();
    config.sync_config->error_handler = [state](std::shared_ptr<SyncSession>, SyncError error) {
        std::lock_guard lock{state->mutex};
        state->error = std::move(error);
    };
    auto check_cancelled = [](StatusWith<sync::SubscriptionSet::State> result) {
        REQUIRE_FALSE(result.is_ok());
        std::string reason = result.get_status().reason();
        INFO(reason);
        CHECK((reason.find("Sync session became inactive") != std::string::npos ||
               reason.find("Flexible sync is download-only on this server") != std::string::npos));
    };

    auto realm = Realm::get_shared_realm(config);
    REQUIRE_FALSE(wait_for_download(*realm));
    auto session = realm->sync_session();

    // The session becomes inactive
    auto subs = subscribe(*realm, 5);
    auto complete = subs.get_state_change_notification(sync::SubscriptionSet::State::Complete);
    session->pause();
    check_cancelled(std::move(complete).get_no_throw());

    // A fatal error: the server refuses the change to an object, which the
    // client uploads before the subscription set
    session->wait_for_upload_completion([state](Status status) {
        std::lock_guard lock{state->mutex};
        state->upload_status = status;
    });
    realm->begin_transaction();
    people(*realm)->create_object_with_primary_key(100);
    realm->commit_transaction();
    subs = subscribe(*realm, 6);
    complete = subs.get_state_change_notification(sync::SubscriptionSet::State::Complete);
    session->resume();
    check_cancelled(std::move(complete).get_no_throw());
    timed_wait_for(
        [&] {
            std::lock_guard lock{state->mutex};
            return state->error && state->upload_status;
        },
        30s);
    std::lock_guard lock{state->mutex};
    REQUIRE(state->error);
    CHECK(state->error->status == ErrorCodes::SyncWriteNotAllowed);
    REQUIRE(state->upload_status);
    CHECK_FALSE(state->upload_status->is_ok());
}


// The subscription initializer of the sync config runs when the Realm file is
// created, and, with rerun_init_subscription_on_open, also on the first open
// of the Realm in the process. An async open waits for the subscription sets.
TEST_CASE("flx: subscription initializer", "[sync][flx][async open]") {
    TestSyncManager tsm;
    Writer writer(tsm, 1);
    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});
    auto num_runs = std::make_shared<std::atomic<int>>(0);
    auto initializer = [num_runs](SharedRealm realm) {
        REQUIRE(realm);
        auto subs = realm->get_latest_subscription_set().make_mutable_copy();
        subs.insert_or_assign(people(*realm)->where());
        subs.commit();
        ++*num_runs;
    };
    // The data is there, and the latest subscription set is the active one
    auto check_realm = [](Realm& realm, std::int64_t version) {
        realm.refresh();
        CHECK(people(realm)->size() == 1);
        CHECK(realm.get_latest_subscription_set().version() == version);
        CHECK(realm.get_active_subscription_set().version() == version);
    };
    auto open_and_wait = [&] {
        auto realm = Realm::get_shared_realm(config);
        CHECK(wait_until_complete(realm->get_latest_subscription_set()) == sync::SubscriptionSet::State::Complete);
        return realm;
    };
    config.sync_config->subscription_initializer = initializer;

    SECTION("open") {
        auto realm = open_and_wait();
        CHECK(*num_runs == 1);
        check_realm(*realm, 1);
    }

    SECTION("open, and then async open with rerun on open") {
        open_and_wait()->close();
        config.sync_config->rerun_init_subscription_on_open = true;
        auto realm = successfully_async_open_realm(config);
        CHECK(*num_runs == 2);
        check_realm(*realm, 2);
    }

    SECTION("async open") {
        auto realm = successfully_async_open_realm(config);
        CHECK(*num_runs == 1);
        check_realm(*realm, 1);

        SECTION("and again, without rerun on open") {
            realm->close();
            realm = successfully_async_open_realm(config);
            CHECK(*num_runs == 1);
            check_realm(*realm, 1);
        }

        SECTION("and again, with rerun on open, while the Realm is open") {
            config.sync_config->rerun_init_subscription_on_open = true;
            auto realm_2 = successfully_async_open_realm(config);
            CHECK(*num_runs == 1);
            check_realm(*realm_2, 1);
        }
    }

    SECTION("two async opens with rerun on open") {
        config.sync_config->rerun_init_subscription_on_open = true;
        bool created = GENERATE(true, false);
        if (created)
            open_and_wait()->close();
        int runs_before = *num_runs;
        auto task_1 = Realm::get_synchronized_realm(config);
        auto task_2 = Realm::get_synchronized_realm(config);
        auto future_1 = task_1->start();
        auto future_2 = task_2->start();
        auto realm_1 = Realm::get_shared_realm(std::move(future_1).get());
        auto realm_2 = Realm::get_shared_realm(std::move(future_2).get());
        std::int64_t version = realm_1->get_latest_subscription_set().version();
        if (created) {
            // The initializer runs once for both
            CHECK(*num_runs == runs_before + 1);
            CHECK(version == 2);
        }
        else {
            // When the file is created, the task that opens it first may
            // run the initializer after the other one has
            CHECK(*num_runs >= 1);
            CHECK(*num_runs <= 2);
            CHECK(version == *num_runs);
        }
        check_realm(*realm_1, version);
        check_realm(*realm_2, version);
    }

    SECTION("async open waits for pending subscription sets without the initializer") {
        config.sync_config->subscription_initializer = nullptr;
        {
            auto realm = Realm::get_shared_realm(config);
            CHECK(wait_until_complete(subscribe(*realm, 0)) == sync::SubscriptionSet::State::Complete);
            realm->sync_session()->shutdown_and_wait();
            // A new subscription set while the session is closed, which
            // person 0 does not match
            subscribe(*realm, 1);
            realm->close();
        }
        REQUIRE_FALSE(_impl::RealmCoordinator::get_existing_coordinator(config.path));
        writer.add_people(1, 3);

        auto realm = successfully_async_open_realm(config);
        CHECK(realm->get_latest_subscription_set().version() == 2);
        CHECK(realm->get_active_subscription_set().version() == 2);
        realm->refresh();
        CHECK_FALSE(people(*realm)->find_primary_key(0));
        CHECK(has_people(*realm, 1, 3));
    }
}


namespace {

// A user whose access token must be refreshed before the first session can
// start. The refresh is completed by complete_refresh().
struct RefreshingUser : TestUser {
    mutable std::mutex mutex;
    bool refresh_required = true;
    CompletionHandler handler;

    RefreshingUser(TestSyncManager& tsm)
        : TestUser("flx", tsm.sync_manager())
    {
        m_access_token = tsm.fake_user("flx")->m_access_token;
    }

    bool access_token_refresh_required() const override
    {
        std::lock_guard lock{mutex};
        return refresh_required;
    }

    void request_access_token(CompletionHandler&& h) override
    {
        std::lock_guard lock{mutex};
        handler = std::move(h);
    }

    bool refresh_requested()
    {
        std::lock_guard lock{mutex};
        return bool(handler);
    }

    void complete_refresh()
    {
        CompletionHandler h;
        {
            std::lock_guard lock{mutex};
            refresh_required = false;
            h = std::move(handler);
        }
        h(std::nullopt);
    }
};

} // unnamed namespace

// The session waits for the access token, and a subscription set that is
// committed meanwhile is sent when it has it
TEST_CASE("flx: commit a subscription set while waiting for the access token", "[sync][flx][token]") {
    TestSyncManager tsm;
    Writer writer(tsm, 10);
    auto user = std::make_shared<RefreshingUser>(tsm);
    SyncTestFile config(user, make_schema(), SyncConfig::FLXSyncEnabled{});
    auto realm = Realm::get_shared_realm(config);
    timed_wait_for(
        [&] {
            return user->refresh_requested();
        },
        30s);
    auto session = realm->sync_session();
    CHECK(session->state() == SyncSession::State::WaitingForAccessToken);

    auto store = session->get_flx_subscription_store();
    REQUIRE(store);
    auto subs = store->get_latest().make_mutable_copy();
    subs.insert_or_assign(people(*realm)->where().greater_equal(people(*realm)->get_primary_key_column(), 5));
    auto committed = subs.commit();

    user->complete_refresh();
    CHECK(wait_until_complete(committed) == sync::SubscriptionSet::State::Complete);
    CHECK(session->state() == SyncSession::State::Active);
    CHECK(has_people(*realm, 5, 10));
}
