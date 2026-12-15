// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include "test.hpp"
#include "sync_fixtures.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

#include <realm/db.hpp>
#include <realm/list.hpp>
#include <realm/sync/subscriptions.hpp>

// Flexible sync sessions against the sync server, where the client needs to
// be configured in ways that the object store does not offer. See also
// test/object-store/sync/flx_sync.cpp.

using namespace realm;
using namespace realm::sync;
using namespace realm::fixtures;

#define TEST_CLIENT_DB(name)                                                                                         \
    SHARED_GROUP_TEST_PATH(name##_path);                                                                             \
    auto name = DB::create(make_client_replication(), name##_path);

namespace {

// Adds people [begin, end), four in each transaction. In each transaction,
// also appends the first of its new people's primary key to the scores of
// person 0, who must be there.
void add_people(DBRef db, Session& session, int begin, int end)
{
    for (int i = begin; i < end; i += 4) {
        WriteTransaction wt{db};
        TableRef table = wt.get_table("class_Person");
        for (int j = i; j < std::min(end, i + 4); ++j)
            table->create_object_with_primary_key(j).set("name", std::string(100, char('a' + j % 26)));
        table->get_object_with_primary_key(0).get_list<Int>("scores").add(i);
        session.nonsync_transact_notify(wt.commit());
    }
}

void add_person_0(DBRef db, Session& session)
{
    WriteTransaction wt{db};
    TableRef table = wt.get_group().add_table_with_primary_key("class_Person", type_Int, "_id");
    table->add_column(type_String, "name");
    table->add_column_list(type_Int, "scores");
    table->create_object_with_primary_key(0);
    session.nonsync_transact_notify(wt.commit());
}

// A new subscription set with a subscription for all people
SubscriptionSet subscribe_to_all(DBRef db, SubscriptionStore& store)
{
    auto rt = db->start_read();
    auto subs = store.get_latest().make_mutable_copy();
    subs.clear();
    subs.insert_or_assign(rt->get_table("class_Person")->where());
    return subs.commit();
}

} // unnamed namespace


// A bootstrap that does not fit in one DOWNLOAD message is sent in several.
// The client integrates it once, even if the connection is lost in the middle
// of it, and the server sends it again from the start.
TEST_TYPES(Sync_FLX_BootstrapOfSeveralMessages, std::false_type, std::true_type)
{
    constexpr bool reconnect = TEST_TYPE::value;

    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    ClientServerFixture::Config config;
    config.max_download_size = 1024;
    // So that the client sends the QUERY message right after IDENT, and the
    // bootstrap has the history that the client has not yet downloaded
    config.disable_upload_activation_delay = true;
    ClientServerFixture fixture(dir, test_context, std::move(config));
    fixture.start();

    // A partition-based session writes
    Session session_1 = fixture.make_bound_session(db_1, "/test");
    add_person_0(db_1, session_1);
    session_1.wait_for_upload_complete_or_client_stopped();

    auto store = SubscriptionStore::create(db_2);
    {
        Session session_2 = fixture.make_flx_session(db_2, store);
        session_2.wait_for_download_complete_or_client_stopped();
        auto subs = subscribe_to_all(db_2, *store);
        subs.get_state_change_notification(SubscriptionSet::State::AwaitingMark).get();
        session_2.wait_for_download_complete_or_client_stopped();
        CHECK(subs.get_state_change_notification(SubscriptionSet::State::Complete).get() ==
              SubscriptionSet::State::Complete);
    }

    // History that the flexible sync client does not have, and a new
    // subscription set
    add_people(db_1, session_1, 1, 201);
    session_1.wait_for_upload_complete_or_client_stopped();
    auto subs = subscribe_to_all(db_2, *store);

    auto more_to_come = std::make_shared<std::atomic<int>>(0);
    auto last_in_batch = std::make_shared<std::atomic<int>>(0);
    Session::Config session_config;
    // The reconnect is no error
    session_config.connection_state_change_listener = [](ConnectionState, std::optional<SessionErrorInfo>) {};
    session_config.on_sync_client_event_hook = [=](const SyncClientHookData& data) {
        if (data.event != SyncClientHookEvent::BootstrapMessageProcessed)
            return SyncClientHookAction::NoAction;
        if (data.batch_state == DownloadBatchState::LastInBatch) {
            ++*last_in_batch;
            return SyncClientHookAction::NoAction;
        }
        if (++*more_to_come == 2 && reconnect)
            return SyncClientHookAction::TriggerReconnect;
        return SyncClientHookAction::NoAction;
    };
    Session session_2 = fixture.make_flx_session(db_2, store, "/test", std::move(session_config));
    subs.get_state_change_notification(SubscriptionSet::State::AwaitingMark).get();
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK(subs.get_state_change_notification(SubscriptionSet::State::Complete).get() ==
          SubscriptionSet::State::Complete);

    CHECK_GREATER(more_to_come->load(), reconnect ? 2 : 0);
    CHECK_EQUAL(last_in_batch->load(), 1);

    ReadTransaction rt{db_2};
    ConstTableRef table = rt.get_table("class_Person");
    CHECK_EQUAL(table->size(), 201);
    // Scores would be added again if the part of the bootstrap before the
    // reconnect were integrated too
    CHECK_EQUAL(table->get_object_with_primary_key(0).get_list<Int>("scores").size(), 50);
}


// The server compiles the queries of a QUERY message once it has integrated
// the changesets that the client uploaded before it, which may create the
// classes that the queries are for.
TEST(Sync_FLX_QueryWaitsForIntegration)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db);

    std::mutex mutex;
    std::condition_variable cond;
    bool hold = true;
    bool held = false;
    ClientServerFixture::Config config;
    config.server_integration_callback = [&](std::string_view) {
        std::unique_lock lock{mutex};
        held = hold;
        cond.notify_all();
        cond.wait(lock, [&] {
            return !hold;
        });
    };
    ClientServerFixture fixture(dir, test_context, std::move(config));
    fixture.start();

    auto store = SubscriptionStore::create(db);
    Session session = fixture.make_flx_session(db, store);
    session.wait_for_download_complete_or_client_stopped();

    // A class that only the client has
    {
        WriteTransaction wt{db};
        TableRef table = wt.get_group().add_table_with_primary_key("class_Cat", type_Int, "_id");
        table->add_column(type_Int, "lives");
        session.nonsync_transact_notify(wt.commit());
    }
    SubscriptionSet subs = [&] {
        auto rt = db->start_read();
        auto mutable_subs = store->get_latest().make_mutable_copy();
        TableRef table = rt->get_table("class_Cat");
        mutable_subs.insert_or_assign(table->where().greater(table->get_column_key("lives"), 3));
        return mutable_subs.commit();
    }();
    {
        std::unique_lock lock{mutex};
        cond.wait(lock, [&] {
            return held;
        });
    }
    // The QUERY message has had time to arrive, and the server holds it
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    subs.refresh();
    CHECK_EQUAL(subs.state(), SubscriptionSet::State::Pending);

    {
        std::lock_guard lock{mutex};
        hold = false;
    }
    cond.notify_all();
    CHECK(subs.get_state_change_notification(SubscriptionSet::State::Complete).get() ==
          SubscriptionSet::State::Complete);
}
