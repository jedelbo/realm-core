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

// Flexible sync sessions against the sync server: the protocol, and the
// subscription sets going from Pending to Complete. A flexible sync Realm
// syncs with the same server-side Realm as a partition-based Realm of the
// same partition, so a partition-based Realm writes the data here.
//
// The server does not filter by the queries yet, so these tests check only
// that the objects that the queries select are there. See also
// test/test_sync_flx.cpp.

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
