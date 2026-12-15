// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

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
#include <realm/sync/subscriptions.hpp>

#include <catch2/catch_all.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>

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

} // unnamed namespace


TEST_CASE("flx: subscription sets are bootstrapped and completed", "[sync][flx]") {
    TestSyncManager tsm;

    SyncTestFile writer_config(tsm, make_schema());
    auto writer = Realm::get_shared_realm(writer_config);
    add_person_0(*writer);
    add_people(*writer, 1, 100);
    REQUIRE_FALSE(wait_for_upload(*writer));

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
    add_people(*writer, 100, 150);
    REQUIRE_FALSE(wait_for_upload(*writer));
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

    SyncTestFile writer_config(tsm, make_schema());
    auto writer = Realm::get_shared_realm(writer_config);
    add_person_0(*writer);
    REQUIRE_FALSE(wait_for_upload(*writer));

    SyncTestFile config(tsm.fake_user("flx"), make_schema(), SyncConfig::FLXSyncEnabled{});
    auto realm = Realm::get_shared_realm(config);
    auto subs = subscribe(*realm, 0);
    CHECK(wait_until_complete(subs) == sync::SubscriptionSet::State::Complete);

    auto session = tsm.sync_manager()->get_existing_session(config.path);
    REQUIRE(session);
    session->pause();
    add_people(*writer, 1, 50);
    REQUIRE_FALSE(wait_for_upload(*writer));
    session->resume();

    REQUIRE_FALSE(wait_for_download(*realm));
    CHECK(has_people(*realm, 0, 50));
    CHECK(realm->get_active_subscription_set().version() == subs.version());
    CHECK(realm->get_active_subscription_set().state() == sync::SubscriptionSet::State::Complete);

    // And a new subscription set, made while the session was paused, is
    // bootstrapped after it resumes
    session->pause();
    add_people(*writer, 50, 60);
    REQUIRE_FALSE(wait_for_upload(*writer));
    auto subs_2 = subscribe(*realm, 1);
    session->resume();
    CHECK(wait_until_complete(subs_2) == sync::SubscriptionSet::State::Complete);
    CHECK(has_people(*realm, 1, 60));
}


TEST_CASE("flx: the server refuses queries that do not depend on the object alone", "[sync][flx]") {
    TestSyncManager tsm;

    SyncTestFile writer_config(tsm, make_schema());
    auto writer = Realm::get_shared_realm(writer_config);
    add_person_0(*writer);
    add_people(*writer, 1, 10);
    REQUIRE_FALSE(wait_for_upload(*writer));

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
    SyncTestFile writer_config(tsm, make_schema());
    auto writer = Realm::get_shared_realm(writer_config);
    add_person_0(*writer);
    REQUIRE_FALSE(wait_for_upload(*writer));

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
    SyncTestFile writer_config(tsm, make_schema());
    auto writer = Realm::get_shared_realm(writer_config);
    add_person_0(*writer);
    add_people(*writer, 1, 10);
    REQUIRE_FALSE(wait_for_upload(*writer));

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
    REQUIRE_FALSE(wait_for_download(*writer));
    writer->refresh();
    CHECK_FALSE(people(*writer)->find_primary_key(100));
    CHECK(people(*writer)->get_object_with_primary_key(5).get<String>("name") != "changed");
    if (fails)
        return;

    // The client has the server's objects again, and goes on downloading
    realm->refresh();
    CHECK_FALSE(people(*realm)->find_primary_key(100));
    CHECK(people(*realm)->get_object_with_primary_key(5).get<String>("name") != "changed");
    CHECK(realm->get_active_subscription_set().version() == subs.version());
    CHECK(realm->get_active_subscription_set().state() == sync::SubscriptionSet::State::Complete);
    add_people(*writer, 10, 11);
    REQUIRE_FALSE(wait_for_upload(*writer));
    REQUIRE_FALSE(wait_for_download(*realm));
    CHECK(has_people(*realm, 5, 11));
}
