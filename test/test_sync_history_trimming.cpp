// Copyright 2020 Realm Inc.
// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include "test.hpp"
#include "sync_fixtures.hpp"
#include "util/compare_groups.hpp"
#include "util/random.hpp"
#include "util/semaphore.hpp"

#include <condition_variable>
#include <future>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#include <realm/db.hpp>
#include <realm/sync/noinst/client_history_impl.hpp>
#include <realm/sync/noinst/server/server_history.hpp>

// Tests of server-side history trimming (ServerHistory::trim_history()),
// including the expiry of client files that have not been seen for too long.
// Ported from the server history compaction tests that were in this repository
// until 2021 (test/test_sync_server_history_compaction.cpp).

using namespace realm;
using namespace realm::sync;
using namespace realm::fixtures;
using namespace realm::test_util;
using namespace std::chrono_literals;

#define TEST_CLIENT_DB(name)                                                                                         \
    SHARED_GROUP_TEST_PATH(name##_path);                                                                             \
    auto name = DB::create(make_client_replication(), name##_path);

namespace {

// Zero would mean "expired" as a last-seen timestamp, so start well after the
// epoch.
constexpr std::chrono::seconds g_start_time = 1'000'000'000s;

class HistoryContext : public _impl::ServerHistory::Context {
public:
    HistoryContext(const Clock* clock = nullptr) noexcept
        : m_clock{clock}
    {
    }

    std::mt19937_64& server_history_get_random() noexcept override
    {
        return m_random;
    }

    Clock::time_point server_history_get_now() const noexcept override
    {
        return m_clock ? m_clock->now() : Context::server_history_get_now();
    }

private:
    const Clock* m_clock;
    std::mt19937_64 m_random;
};

// The history is only trimmed up to the newest state Realm, so tests that
// expect it to be trimmed up to some version wait for a state Realm there
// first.
ClientServerFixture::Config make_fixture_config(FakeClock& clock, StateRealmWatcher& watcher)
{
    ClientServerFixture::Config config;
    config.history_ttl = 15s;
    config.history_trim_interval = 1s;
    config.history_clock = &clock;
    config.server_state_realm_interval = 0s;
    config.server_state_realm_callback = watcher.callback();
    config.disable_upload_activation_delay = true;
    return config;
}

// Read the history of the server-side file, after verifying the file.
_impl::ServerHistory::HistoryContents get_server_history(ClientServerFixture& fixture)
{
    std::string path = fixture.map_virtual_to_real_path("/test");
    HistoryContext context;
    _impl::ServerHistory history{context};
    DBRef db = DB::create(history, path);
    db->start_read()->verify();
    return history.get_history_contents();
}

version_type write_object(DBRef db, Session& session, std::int64_t pk)
{
    WriteTransaction wt{db};
    TableRef table = wt.get_group().get_or_add_table_with_primary_key("class_Foo", type_Int, "_id");
    table->create_object_with_primary_key(pk);
    version_type version = wt.commit();
    session.nonsync_transact_notify(version);
    return version;
}

SaltedFileIdent get_client_file_ident(DBRef db)
{
    auto& history = static_cast<ClientReplication&>(*db->get_replication()).get_history();
    version_type current_client_version;
    SaltedFileIdent client_file_ident;
    SyncProgress progress;
    history.get_status(current_client_version, client_file_ident, progress);
    return client_file_ident;
}

version_type get_download_progress(DBRef db)
{
    auto& history = static_cast<ClientReplication&>(*db->get_replication()).get_history();
    version_type current_client_version;
    SaltedFileIdent client_file_ident;
    SyncProgress progress;
    history.get_status(current_client_version, client_file_ident, progress);
    return progress.download.server_version;
}

version_type get_upload_client_version(DBRef db)
{
    auto& history = static_cast<ClientReplication&>(*db->get_replication()).get_history();
    version_type current_client_version;
    SaltedFileIdent client_file_ident;
    SyncProgress progress;
    history.get_status(current_client_version, client_file_ident, progress);
    return progress.upload.client_version;
}

std::size_t count_objects(DBRef db)
{
    ReadTransaction rt{db};
    ConstTableRef table = rt.get_table("class_Foo");
    return table ? table->size() : 0;
}

bool is_expired(const _impl::ServerHistory::HistoryContents& contents, file_ident_type client_file_ident)
{
    return contents.client_files.at(std::size_t(client_file_ident)).last_seen_timestamp == 0;
}

// Catches the error that disconnects a session, which is expected to be
// `client_file_expired`, asking for a client reset, and telling how far the
// server got in integrating the changes of the client.
class ExpiryExpectation {
public:
    using ConnectionState = sync::ConnectionState;

    std::function<void(ConnectionState, std::optional<SessionErrorInfo>)> listener()
    {
        auto promise = m_promise;
        auto done = std::make_shared<bool>(false);
        return [promise, done](ConnectionState state, std::optional<SessionErrorInfo> error) {
            if (state != ConnectionState::disconnected || *done)
                return;
            *done = true;
            promise->set_value(std::move(error));
        };
    }

    // Fails instead of waiting forever if the session is not disconnected
    void check(unit_test::TestContext& test_context, version_type last_integrated_client_version)
    {
        bool disconnected = (m_future.wait_for(30s) == std::future_status::ready);
        CHECK(disconnected);
        if (!disconnected)
            return;
        std::optional<SessionErrorInfo> error = m_future.get();
        CHECK(error);
        if (!error)
            return;
        CHECK_EQUAL(error->status, ErrorCodes::SyncClientResetRequired);
        CHECK_EQUAL(static_cast<ProtocolError>(error->raw_error_code), ProtocolError::client_file_expired);
        CHECK(error->server_requests_action == ProtocolErrorInfo::Action::ClientReset);
        CHECK(error->last_integrated_client_version == last_integrated_client_version);
    }

private:
    std::shared_ptr<std::promise<std::optional<SessionErrorInfo>>> m_promise =
        std::make_shared<std::promise<std::optional<SessionErrorInfo>>>();
    std::future<std::optional<SessionErrorInfo>> m_future = m_promise->get_future();
};

} // unnamed namespace


// A client that is offline for longer than the time-to-live is expired, and
// the history is trimmed past it. It then gets `client_file_expired` when it
// comes back, while the other client goes on synchronizing.
TEST(Sync_HistoryTrimming_Basic)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_fixture_config(clock, watcher)};
    fixture.start();

    file_ident_type client_2_file_ident;
    version_type client_2_upload_version;
    version_type client_2_integrated_version;
    {
        Session session_1 = fixture.make_bound_session(db_1);
        write_object(db_1, session_1, 1);
        session_1.wait_for_upload_complete_or_client_stopped();
        {
            Session session_2 = fixture.make_bound_session(db_2);
            write_object(db_2, session_2, 2);
            session_2.wait_for_upload_complete_or_client_stopped();
            session_2.wait_for_download_complete_or_client_stopped();
        }
        client_2_file_ident = get_client_file_ident(db_2).ident;
        client_2_upload_version = get_upload_client_version(db_2);
        session_1.wait_for_download_complete_or_client_stopped();

        // Client 2 is offline, but was seen recently enough to hold the
        // history back.
        clock.add_time(10s);
        write_object(db_1, session_1, 3);
        session_1.wait_for_upload_complete_or_client_stopped();
        {
            auto contents = get_server_history(fixture);
            const auto& client_2 = contents.client_files.at(std::size_t(client_2_file_ident));
            CHECK_LESS_EQUAL(contents.history_base_version,
                             std::min(client_2.rh_base_version, client_2.locked_server_version));
        }

        // Now client 2 was last seen at least 20 seconds ago, which is too
        // long. (Its server-side session may have outlived the client-side
        // one, and been seen when client 1 uploaded 10 seconds ago.)
        CHECK(watcher.wait_for("/test", 3));
        clock.add_time(20s);
        write_object(db_1, session_1, 4);
        session_1.wait_for_upload_complete_or_client_stopped();
        session_1.wait_for_download_complete_or_client_stopped();
        {
            auto contents = get_server_history(fixture);
            CHECK_GREATER(contents.history_base_version, 0);
            CHECK(is_expired(contents, client_2_file_ident));
            client_2_integrated_version =
                version_type(contents.client_files.at(std::size_t(client_2_file_ident)).client_version);
        }
    }

    // Client 2 can only go on by a client reset
    {
        ExpiryExpectation expiry;
        Session::Config config;
        config.connection_state_change_listener = expiry.listener();
        Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
        expiry.check(test_context, client_2_integrated_version);
    }
    // The server's record can be ahead of the last acknowledgement, as a
    // client also reports progress without changesets.
    CHECK_GREATER(client_2_upload_version, 0);
    CHECK_GREATER_EQUAL(client_2_integrated_version, client_2_upload_version);
    CHECK_EQUAL(get_upload_client_version(db_2), client_2_integrated_version);

    // Client 1 goes on, also in a new session, whose IDENT names a server
    // version at, or after the base of the trimmed history.
    {
        Session session_1 = fixture.make_bound_session(db_1);
        write_object(db_1, session_1, 5);
        session_1.wait_for_upload_complete_or_client_stopped();
        session_1.wait_for_download_complete_or_client_stopped();
    }
    CHECK_EQUAL(count_objects(db_1), 5);
    get_server_history(fixture); // Verifies the server-side file
}


// A client that is behind, but was seen within the time-to-live, keeps the
// history from being trimmed past it, and can then resume synchronization.
TEST(Sync_HistoryTrimming_RecentLaggardPostponesTrimming)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_fixture_config(clock, watcher)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    write_object(db_1, session_1, 1);
    session_1.wait_for_upload_complete_or_client_stopped();
    {
        Session session_2 = fixture.make_bound_session(db_2);
        session_2.wait_for_download_complete_or_client_stopped();
    }
    file_ident_type client_2_file_ident = get_client_file_ident(db_2).ident;

    // Client 1 makes changes while client 2 is offline
    for (int i = 0; i < 3; ++i) {
        clock.add_time(4s);
        write_object(db_1, session_1, 10 + i);
        session_1.wait_for_upload_complete_or_client_stopped();
        session_1.wait_for_download_complete_or_client_stopped();
    }
    version_type base_version_1;
    {
        auto contents = get_server_history(fixture);
        const auto& client_2 = contents.client_files.at(std::size_t(client_2_file_ident));
        CHECK_NOT(is_expired(contents, client_2_file_ident));
        CHECK_LESS_EQUAL(contents.history_base_version,
                         std::min(client_2.rh_base_version, client_2.locked_server_version));
        base_version_1 = version_type(contents.history_base_version);
    }

    // Client 2 comes back within the time-to-live, and catches up
    {
        Session session_2 = fixture.make_bound_session(db_2);
        write_object(db_2, session_2, 2);
        session_2.wait_for_upload_complete_or_client_stopped();
        session_2.wait_for_download_complete_or_client_stopped();
    }
    CHECK_EQUAL(count_objects(db_2), 5);

    // Now the history can be trimmed past where client 2 was
    CHECK(watcher.wait_for("/test", 5));
    clock.add_time(4s);
    write_object(db_1, session_1, 20);
    session_1.wait_for_upload_complete_or_client_stopped();
    session_1.wait_for_download_complete_or_client_stopped();
    {
        auto contents = get_server_history(fixture);
        CHECK_NOT(is_expired(contents, client_2_file_ident));
        CHECK_GREATER(contents.history_base_version, base_version_1);
    }
    CHECK_EQUAL(count_objects(db_1), 6);
}


// A connected client is seen all the time, so it is not expired, however long
// it has been idle. It still gets the changes of the others, and can upload.
TEST(Sync_HistoryTrimming_ConnectedClientIsNotExpired)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_fixture_config(clock, watcher)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    write_object(db_1, session_1, 0);
    session_1.wait_for_upload_complete_or_client_stopped();
    session_1.wait_for_download_complete_or_client_stopped();
    file_ident_type client_1_file_ident = get_client_file_ident(db_1).ident;

    // Client 2 pushes changesets long after client 1 was last active, and
    // the history is trimmed past where client 1 was.
    clock.add_time(100s);
    {
        Session session_2 = fixture.make_bound_session(db_2);
        write_object(db_2, session_2, 1);
        session_2.wait_for_upload_complete_or_client_stopped();
        session_2.wait_for_download_complete_or_client_stopped();
        version_type version = get_download_progress(db_2);
        session_1.wait_for_download_complete_or_client_stopped();
        CHECK(watcher.wait_for("/test", version));
        clock.add_time(100s);
        write_object(db_2, session_2, 2);
        session_2.wait_for_upload_complete_or_client_stopped();
    }
    session_1.wait_for_download_complete_or_client_stopped();
    {
        auto contents = get_server_history(fixture);
        CHECK_NOT(is_expired(contents, client_1_file_ident));
        CHECK_GREATER(contents.history_base_version, 0);
    }
    CHECK_EQUAL(count_objects(db_1), 3);

    write_object(db_1, session_1, 3);
    session_1.wait_for_upload_complete_or_client_stopped();
    CHECK_EQUAL(get_upload_client_version(db_1),
                get_server_history(fixture).client_files.at(std::size_t(client_1_file_ident)).client_version);
    CHECK_NOT(is_expired(get_server_history(fixture), client_1_file_ident));
}


// When nobody uploads, a timer has the server record in the file that a
// connected client was seen, so that the client is not expired after a
// restart of the server, which forgets what was not recorded.
TEST(Sync_HistoryTrimming_IdleClientIsSeenWithoutUploads)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;

    // Waits until the server has recorded that the client was seen now
    auto wait_until_seen = [&](ClientServerFixture& fixture, file_ident_type client_file_ident) {
        auto now = std::chrono::duration_cast<std::chrono::seconds>(clock.now().time_since_epoch()).count();
        auto deadline = std::chrono::steady_clock::now() + 30s;
        for (;;) {
            auto contents = get_server_history(fixture);
            const auto& entry = contents.client_files.at(std::size_t(client_file_ident));
            if (entry.last_seen_timestamp >= now)
                return true;
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            std::this_thread::sleep_for(50ms);
        }
    };

    file_ident_type client_1_file_ident;
    {
        ClientServerFixture fixture{dir, test_context, make_fixture_config(clock, watcher)};
        fixture.start();
        Session session_1 = fixture.make_bound_session(db_1);
        write_object(db_1, session_1, 1);
        session_1.wait_for_upload_complete_or_client_stopped();
        session_1.wait_for_download_complete_or_client_stopped();
        client_1_file_ident = get_client_file_ident(db_1).ident;

        // Client 1 stays connected, while time passes
        for (int i = 0; i < 3; ++i) {
            clock.add_time(10s);
            CHECK(wait_until_seen(fixture, client_1_file_ident));
        }
    }

    // After a restart, client 2 makes changes, and the history is trimmed up to
    // where client 1 is, but not past it.
    clock.add_time(10s);
    ClientServerFixture fixture{dir, test_context, make_fixture_config(clock, watcher)};
    fixture.start();
    {
        Session session_2 = fixture.make_bound_session(db_2);
        session_2.wait_for_download_complete_or_client_stopped();
        write_object(db_2, session_2, 2);
        session_2.wait_for_upload_complete_or_client_stopped();
        session_2.wait_for_download_complete_or_client_stopped();
        CHECK(watcher.wait_for("/test", get_download_progress(db_2)));
        clock.add_time(2s);
        write_object(db_2, session_2, 3);
        session_2.wait_for_upload_complete_or_client_stopped();
    }
    {
        auto contents = get_server_history(fixture);
        const auto& client_1 = contents.client_files.at(std::size_t(client_1_file_ident));
        CHECK_NOT(is_expired(contents, client_1_file_ident));
        CHECK_GREATER(contents.history_base_version, 0);
        CHECK_LESS_EQUAL(contents.history_base_version,
                         std::min(client_1.rh_base_version, client_1.locked_server_version));
    }

    // Client 1 can go on
    Session session_1 = fixture.make_bound_session(db_1);
    session_1.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(count_objects(db_1), 3);
}


namespace {

// Make "/test" with a client 2 that falls behind client 1, without trimming,
// and return the path of the server-side file.
std::string make_laggard(unit_test::TestContext& test_context, const std::string& dir, DBRef db_1, DBRef db_2,
                         FakeClock& clock, StateRealmWatcher& watcher, file_ident_type& client_2_file_ident)
{
    ClientServerFixture::Config fixture_config = make_fixture_config(clock, watcher);
    fixture_config.history_ttl = 0s;
    ClientServerFixture fixture{dir, test_context, std::move(fixture_config)};
    fixture.start();
    Session session_1 = fixture.make_bound_session(db_1);
    write_object(db_1, session_1, 1);
    session_1.wait_for_upload_complete_or_client_stopped();
    {
        Session session_2 = fixture.make_bound_session(db_2);
        session_2.wait_for_download_complete_or_client_stopped();
    }
    client_2_file_ident = get_client_file_ident(db_2).ident;
    for (int i = 0; i < 2; ++i) {
        write_object(db_1, session_1, 2 + i);
        session_1.wait_for_upload_complete_or_client_stopped();
    }
    session_1.wait_for_download_complete_or_client_stopped();
    return fixture.map_virtual_to_real_path("/test");
}

} // unnamed namespace


// A client file that has not been seen for too long is only expired if it
// keeps the history from being trimmed. So none is expired when nothing can be
// trimmed, as before the first state Realm.
TEST(Sync_HistoryTrimming_NoExpiryWithoutTrimming)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    file_ident_type client_2_file_ident;
    std::string path = make_laggard(test_context, dir, db_1, db_2, clock, watcher, client_2_file_ident);

    clock.add_time(1000s);
    HistoryContext context{&clock};
    _impl::ServerHistory history{context};
    DBRef db = DB::create(history, path);
    VersionInfo version_info;
    history.get_status(version_info);
    version_type server_version = version_info.sync_version.version;
    auto is_client_2_expired = [&] {
        db->start_read()->verify();
        return is_expired(history.get_history_contents(), client_2_file_ident);
    };

    // Nothing can be trimmed
    auto result = history.trim_history({}, 15s, 0, version_info, *test_context.logger);
    CHECK_EQUAL(result.num_expired_client_files, 0);
    CHECK_EQUAL(result.base_version, 0);
    CHECK_NOT(is_client_2_expired());

    // Client 2 needs what can now be trimmed
    result = history.trim_history({}, 15s, server_version, version_info, *test_context.logger);
    CHECK_GREATER_EQUAL(result.num_expired_client_files, 1);
    CHECK_GREATER(result.base_version, 0);
    CHECK(is_client_2_expired());
}


// Before the history could be trimmed, the server did not record when clients
// were seen, but wrote 1 (in 1970), so that files from then would have all
// clients expired at once. The first trim takes such a client as seen then.
TEST(Sync_HistoryTrimming_UnknownLastSeen)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    file_ident_type client_2_file_ident;
    std::string path = make_laggard(test_context, dir, db_1, db_2, clock, watcher, client_2_file_ident);

    HistoryContext context{&clock};
    _impl::ServerHistory history{context};
    DBRef db = DB::create(history, path);
    history.set_last_seen_timestamp_for_testing(client_2_file_ident, 1);
    VersionInfo version_info;
    history.get_status(version_info);
    version_type server_version = version_info.sync_version.version;
    auto get_last_seen = [&] {
        db->start_read()->verify();
        return history.get_history_contents().client_files.at(std::size_t(client_2_file_ident)).last_seen_timestamp;
    };

    clock.add_time(1000s);
    auto result = history.trim_history({}, 15s, server_version, version_info, *test_context.logger);
    CHECK_EQUAL(result.num_expired_client_files, 0);
    CHECK_EQUAL(get_last_seen(), std::chrono::duration_cast<std::chrono::seconds>(g_start_time + 1000s).count());

    // Now it is known
    clock.add_time(1000s);
    result = history.trim_history({}, 15s, server_version, version_info, *test_context.logger);
    CHECK_EQUAL(result.num_expired_client_files, 1);
    CHECK_EQUAL(get_last_seen(), 0);
}


// A client that only downloads still reports its progress, so it does not hold
// the history back.
TEST(Sync_HistoryTrimming_ReadOnlyClient)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    ClientServerFixture::Config fixture_config = make_fixture_config(clock, watcher);
    // Both sessions share a connection, so the empty UPLOAD message that
    // reports the download progress of client 1 reaches the server before
    // the next changeset from client 2.
    fixture_config.one_connection_per_session = false;
    ClientServerFixture fixture{dir, test_context, std::move(fixture_config)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1); // Downloads only
    Session session_2 = fixture.make_bound_session(db_2); // Uploads
    version_type prev_download_progress = 0;
    for (int i = 0; i < 20; ++i) {
        // Each changeset adds one server version
        if (i > 0)
            CHECK(watcher.wait_for("/test", version_type(i)));
        clock.add_time(2s);
        write_object(db_2, session_2, i);
        session_2.wait_for_upload_complete_or_client_stopped();
        CHECK_GREATER_EQUAL(get_server_history(fixture).history_base_version, prev_download_progress);
        session_1.wait_for_download_complete_or_client_stopped();
        prev_download_progress = get_download_progress(db_1);
    }
    CHECK_GREATER(prev_download_progress, 0);
    CHECK_EQUAL(count_objects(db_1), 20);
}


namespace {

// Trim away the start of the history of "/test", by way of a client that
// writes two objects.
void make_trimmed_history(unit_test::TestContext& test_context, ClientServerFixture& fixture, DBRef db,
                          FakeClock& clock, StateRealmWatcher& watcher)
{
    Session session = fixture.make_bound_session(db);
    for (int i = 0; i < 2; ++i) {
        if (i > 0)
            CHECK(watcher.wait_for("/test", 1));
        clock.add_time(2s);
        write_object(db, session, i);
        session.wait_for_upload_complete_or_client_stopped();
        session.wait_for_download_complete_or_client_stopped();
    }
    CHECK_GREATER(get_server_history(fixture).history_base_version, 0);
}

} // unnamed namespace


// A new client starts from a state Realm when the history no longer goes back
// to version zero, and then syncs as usual.
TEST(Sync_HistoryTrimming_NewClientAfterTrimming)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_fixture_config(clock, watcher)};
    fixture.start();
    make_trimmed_history(test_context, fixture, db_1, clock, watcher);

    {
        Session session_2 = fixture.make_bound_session(db_2);
        session_2.wait_for_download_complete_or_client_stopped();
        CHECK_EQUAL(count_objects(db_2), 2);
        CHECK_NOT_EQUAL(get_client_file_ident(db_2).ident, 0);
        CHECK_GREATER(get_download_progress(db_2), 0);
        write_object(db_2, session_2, 2);
        session_2.wait_for_upload_complete_or_client_stopped();
    }

    Session session_1 = fixture.make_bound_session(db_1);
    session_1.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(count_objects(db_1), 3);
}


// Without a state Realm to start from, a new client downloads from version
// zero, which a trimmed history no longer has.
TEST(Sync_HistoryTrimming_NewClientAfterTrimmingWithoutStateRealm)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    ClientServerFixture::Config config = make_fixture_config(clock, watcher);
    config.disable_state_realm_bootstrap = true;
    ClientServerFixture fixture{dir, test_context, std::move(config)};
    fixture.start();
    make_trimmed_history(test_context, fixture, db_1, clock, watcher);

    ExpiryExpectation expiry;
    Session::Config session_config;
    session_config.connection_state_change_listener = expiry.listener();
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(session_config));
    expiry.check(test_context, 0);
}


// A client whose change the server integrates, but which goes away before it
// hears so, learns how far the server got from the `client_file_expired` error
// it gets after the history is trimmed. A client reset then does not recover
// that change a second time.
TEST(Sync_HistoryTrimming_UnacknowledgedUpload)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;

    file_ident_type client_1_file_ident;
    version_type acknowledged;
    {
        ClientServerFixture fixture{dir, test_context, make_fixture_config(clock, watcher)};
        fixture.start();
        Session session = fixture.make_bound_session(db_1);
        write_object(db_1, session, 1);
        session.wait_for_upload_complete_or_client_stopped();
        session.wait_for_download_complete_or_client_stopped();
        client_1_file_ident = get_client_file_ident(db_1).ident;
        acknowledged = get_upload_client_version(db_1);
    }
    CHECK_GREATER(acknowledged, 0);

    // The acknowledgement of the next change would come in a DOWNLOAD message
    ClientServerFixture::Config fixture_config = make_fixture_config(clock, watcher);
    fixture_config.server_disable_download_for = {client_1_file_ident};
    ClientServerFixture fixture{dir, test_context, std::move(fixture_config)};
    fixture.start();
    auto server_client_version = [&] {
        auto contents = get_server_history(fixture);
        return version_type(contents.client_files.at(std::size_t(client_1_file_ident)).client_version);
    };
    version_type written;
    version_type integrated = 0;
    {
        Session session_1 = fixture.make_bound_session(db_1);
        written = write_object(db_1, session_1, 2);
        for (int i = 0; i < 300 && integrated < written; ++i) {
            std::this_thread::sleep_for(100ms);
            integrated = server_client_version();
        }
    }
    CHECK_GREATER_EQUAL(integrated, written);
    CHECK_LESS(acknowledged, written);
    CHECK_EQUAL(get_upload_client_version(db_1), acknowledged);

    // Client 1 is away for too long. It is only expired if it holds back the
    // history, which can only be trimmed up to the newest state Realm.
    {
        Session session_2 = fixture.make_bound_session(db_2);
        session_2.wait_for_download_complete_or_client_stopped();
        CHECK(watcher.wait_for("/test", get_download_progress(db_2)));
        clock.add_time(100s);
        write_object(db_2, session_2, 3);
        session_2.wait_for_upload_complete_or_client_stopped();
    }
    CHECK(is_expired(get_server_history(fixture), client_1_file_ident));

    ExpiryExpectation expiry;
    Session::Config config;
    config.connection_state_change_listener = expiry.listener();
    Session session_1 = fixture.make_bound_session(db_1, "/test", std::move(config));
    expiry.check(test_context, integrated);
    CHECK_EQUAL(get_upload_client_version(db_1), integrated);
}


// A new client that cannot read the file format of the state Realm cannot
// download the history from the start either, once it has been trimmed. It is
// told so, rather than left waiting.
TEST(Sync_HistoryTrimming_NewClientCannotReadStateRealm)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    ClientServerFixture::Config config = make_fixture_config(clock, watcher);
    config.client_state_realm_file_format_version = Group::get_current_file_format_version() + 1;
    ClientServerFixture fixture{dir, test_context, std::move(config)};
    fixture.start();
    make_trimmed_history(test_context, fixture, db_1, clock, watcher);

    std::promise<std::optional<SessionErrorInfo>> error_promise;
    std::future<std::optional<SessionErrorInfo>> error_future = error_promise.get_future();
    bool done = false;
    Session::Config session_config;
    session_config.connection_state_change_listener = [&](ConnectionState state,
                                                          std::optional<SessionErrorInfo> error) {
        if (state != ConnectionState::disconnected || done)
            return;
        done = true;
        error_promise.set_value(std::move(error));
    };
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(session_config));
    bool disconnected = (error_future.wait_for(30s) == std::future_status::ready);
    CHECK(disconnected);
    if (!disconnected)
        return;
    std::optional<SessionErrorInfo> error = error_future.get();
    CHECK(error);
    if (!error)
        return;
    CHECK_EQUAL(static_cast<ProtocolError>(error->raw_error_code), ProtocolError::unsupported_session_feature);
    CHECK_EQUAL(error->status, ErrorCodes::SyncProtocolNegotiationFailed);
    CHECK(error->is_fatal);
    CHECK_EQUAL(count_objects(db_2), 0);
}


// Without a time-to-live, the history is never trimmed.
TEST(Sync_HistoryTrimming_Disabled)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    ClientServerFixture::Config fixture_config = make_fixture_config(clock, watcher);
    fixture_config.history_ttl = 0s;
    ClientServerFixture fixture{dir, test_context, std::move(fixture_config)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    for (int i = 0; i < 3; ++i) {
        clock.add_time(100s);
        write_object(db_1, session_1, i);
        session_1.wait_for_upload_complete_or_client_stopped();
        session_1.wait_for_download_complete_or_client_stopped();
    }
    auto contents = get_server_history(fixture);
    CHECK_EQUAL(contents.history_base_version, 0);
    CHECK_EQUAL(contents.sync_history.size(), 3);
}


// A client reset hands the client file of the fresh copy over to the Realm
// that is reset, which goes on with its own client versions. The server takes
// the client versions it has recorded for a client file as integrated (it
// skips uploads up to there, and reports the last one with
// `client_file_expired`), so the fresh copy must never report any, not even
// when it integrates changesets, as an ordinary client does.
TEST(Sync_HistoryTrimming_FreshCopyReportsNoClientVersion)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    TEST_CLIENT_DB(db_fresh);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_fixture_config(clock, watcher)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    write_object(db_1, session_1, 0);
    session_1.wait_for_upload_complete_or_client_stopped();

    Session session_2 = fixture.make_bound_session(db_2);
    Session::Config fresh_config;
    fresh_config.fresh_realm_download = true;
    Session session_fresh = fixture.make_bound_session(db_fresh, "/test", std::move(fresh_config));
    session_2.wait_for_download_complete_or_client_stopped();
    session_fresh.wait_for_download_complete_or_client_stopped();
    for (int i = 1; i <= 3; ++i) {
        write_object(db_1, session_1, i);
        session_1.wait_for_upload_complete_or_client_stopped();
        session_2.wait_for_download_complete_or_client_stopped();
        session_fresh.wait_for_download_complete_or_client_stopped();
    }
    session_2.wait_for_upload_complete_or_client_stopped();
    session_fresh.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(count_objects(db_2), 4);
    CHECK_EQUAL(count_objects(db_fresh), 4);

    auto contents = get_server_history(fixture);
    auto client_version = [&](DBRef db) {
        return contents.client_files.at(std::size_t(get_client_file_ident(db).ident)).client_version;
    };
    CHECK_GREATER(client_version(db_2), 0); // Reported by integrating
    CHECK_EQUAL(client_version(db_fresh), 0);
}


namespace {

// A client of the randomized test below
struct RandomizedClient {
    // What the sessions of the client report, for waiting on either the
    // completion of synchronization or an error
    struct Signals {
        std::mutex mutex;
        std::condition_variable cond;
        std::optional<SessionErrorInfo> error;
        int num_completions = 0;
    };

    int index = 0;
    std::string path;
    DBRef db;
    std::optional<Session> session;
    std::shared_ptr<Signals> signals = std::make_shared<Signals>();
    std::vector<std::int64_t> written; // Primary keys of the items written
    int num_resets = 0;

    Session::Config make_session_config()
    {
        Session::Config config;
        config.connection_state_change_listener = [signals = signals](ConnectionState,
                                                                      std::optional<SessionErrorInfo> error) {
            if (!error)
                return;
            std::lock_guard lock{signals->mutex};
            if (!signals->error)
                signals->error = std::move(error);
            signals->cond.notify_all();
        };
        return config;
    }

    std::optional<SessionErrorInfo> get_error()
    {
        std::lock_guard lock{signals->mutex};
        return signals->error;
    }

    // An item, and one more on the counter of the client, in one transaction
    void write()
    {
        WriteTransaction wt{db};
        TableRef items = wt.get_group().get_or_add_table_with_primary_key("class_Item", type_Int, "_id");
        TableRef counters = wt.get_group().get_or_add_table_with_primary_key("class_Counter", type_Int, "_id");
        ColKey col_count = counters->get_column_key("count");
        if (!col_count)
            col_count = counters->add_column(type_Int, "count");
        std::int64_t pk = std::int64_t(index) * 1'000'000 + std::int64_t(written.size());
        items->create_object_with_primary_key(pk);
        counters->create_object_with_primary_key(index).add_int(col_count, 1);
        version_type version = wt.commit();
        written.push_back(pk);
        if (session)
            session->nonsync_transact_notify(version);
    }

    // Wait until the session has uploaded and downloaded everything, or has
    // run into an error. Returns false on error.
    bool sync(unit_test::TestContext& test_context)
    {
        REALM_ASSERT(session);
        int completions_before;
        {
            std::lock_guard lock{signals->mutex};
            completions_before = signals->num_completions;
        }
        session->async_wait_for_sync_completion([signals = signals](Status status) {
            if (!status.is_ok())
                return; // Aborted, as the session was destroyed
            std::lock_guard lock{signals->mutex};
            ++signals->num_completions;
            signals->cond.notify_all();
        });
        std::unique_lock lock{signals->mutex};
        bool done = signals->cond.wait_for(lock, 60s, [&] {
            return signals->error || signals->num_completions > completions_before;
        });
        CHECK(done);
        return !signals->error;
    }
};

} // unnamed namespace


// Clients come and go, write while they are offline, and are reset in
// Recover mode when they have been away for longer than the time-to-live,
// while the history is trimmed. In the end, they all have the same contents,
// in which every change made by any of them is applied exactly once.
TEST(Sync_HistoryTrimming_Randomized)
{
    TEST_DIR(dir);
    TEST_DIR(client_dir);
    FakeClock clock{g_start_time};
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_fixture_config(clock, watcher)};
    fixture.start();

    // To repeat a run, set UNITTEST_RANDOM_SEED to what it was in that run
    Random random(random_int<unsigned long>()); // Seed from slow global generator

    constexpr int num_clients = 4;
    constexpr int num_steps = 150;
    std::vector<RandomizedClient> clients(num_clients);
    for (int i = 0; i < num_clients; ++i) {
        RandomizedClient& client = clients[i];
        client.index = i;
        client.path = util::File::resolve(util::format("client_%1.realm", i), client_dir);
        client.db = DB::create(make_client_replication(), client.path);
    }

    auto go_online = [&](RandomizedClient& client, std::optional<sync::ClientReset> reset = {}) {
        REALM_ASSERT(!client.session);
        {
            std::lock_guard lock{client.signals->mutex};
            client.signals->error.reset();
        }
        Session::Config config = client.make_session_config();
        config.client_reset_config = std::move(reset);
        client.session.emplace(fixture.make_bound_session(client.db, "/test", std::move(config)));
    };

    // A client that has expired starts over from a fresh copy, keeping its
    // changes
    auto reset_if_expired = [&](RandomizedClient& client) {
        std::optional<SessionErrorInfo> error = client.get_error();
        if (!error)
            return false;
        CHECK_EQUAL(static_cast<ProtocolError>(error->raw_error_code), ProtocolError::client_file_expired);
        client.session.reset();
        std::string fresh_path = util::format("%1.fresh.%2", client.path, client.num_resets);
        DBRef fresh_db = DB::create(make_client_replication(), fresh_path);
        {
            Session::Config config = client.make_session_config();
            config.fresh_realm_download = true;
            Session fresh_session = fixture.make_bound_session(fresh_db, "/test", std::move(config));
            fresh_session.wait_for_download_complete_or_client_stopped();
        }
        ++client.num_resets;
        go_online(client, sync::ClientReset{ClientResyncMode::Recover,
                                            fresh_db,
                                            {ErrorCodes::SyncClientResetRequired, error->message},
                                            ProtocolErrorInfo::Action::ClientReset});
        // Until the server has the recovered changes, another reset would be
        // taken for one that failed.
        CHECK(client.sync(test_context));
        return true;
    };

    for (auto& client : clients)
        go_online(client);

    for (int step = 0; step < num_steps; ++step) {
        for (auto& client : clients)
            reset_if_expired(client);
        RandomizedClient& client = clients[random.draw_int_mod(num_clients)];
        switch (random.draw_int_mod(10)) {
            case 0:
            case 1:
            case 2:
            case 3:
                client.write();
                break;
            case 4:
            case 5:
                if (client.session) {
                    client.session.reset();
                }
                else {
                    go_online(client);
                }
                break;
            case 6:
                clock.add_time(std::chrono::seconds(random.draw_int(1, 10)));
                break;
            default:
                client.write();
                if (client.session)
                    client.sync(test_context);
                break;
        }
    }

    // At least one client expires: client 0 is away with a change of its own,
    // while client 1 goes on, beyond the time-to-live, and past where client 0
    // was, which takes a state Realm there.
    {
        RandomizedClient& away = clients[0];
        RandomizedClient& other = clients[1];
        away.session.reset();
        away.write();
        if (!other.session)
            go_online(other);
        // The server sees client 0 until it gets the UNBIND, which comes
        // before the next UPLOAD on the connection. So the clock only moves
        // after that.
        for (int i = 0; i < 3; ++i) {
            other.write();
            if (!other.sync(test_context))
                CHECK(reset_if_expired(other));
            CHECK(watcher.wait_for("/test", get_download_progress(other.db)));
            clock.add_time(50s);
        }
        go_online(away);
        CHECK_NOT(away.sync(test_context));
        CHECK(reset_if_expired(away));
    }

    // Everybody back, until a round of synchronization passes without resets,
    // and then once more, for all to have what the others uploaded
    for (auto& client : clients) {
        if (!client.session)
            go_online(client);
    }
    for (int round = 0, quiet_rounds = 0; quiet_rounds < 2; ++round) {
        CHECK_LESS(round, 10);
        if (round >= 10)
            return;
        bool quiet = true;
        for (auto& client : clients) {
            if (reset_if_expired(client) || !client.sync(test_context))
                quiet = false;
        }
        quiet_rounds = (quiet ? quiet_rounds + 1 : 0);
    }

    int total_resets = 0;
    std::set<std::int64_t> all_written;
    for (auto& client : clients) {
        total_resets += client.num_resets;
        all_written.insert(client.written.begin(), client.written.end());
    }
    version_type base_version = get_server_history(fixture).history_base_version;
    test_context.logger->info("Sync_HistoryTrimming_Randomized: %1 writes, %2 client resets, history base version %3",
                              all_written.size(), total_resets, base_version);
    CHECK_GREATER_EQUAL(clients[0].num_resets, 1);
    CHECK_GREATER(base_version, 0);

    TransactionRef rt_0 = clients[0].db->start_read();
    for (auto& client : clients) {
        TransactionRef rt = client.db->start_read();
        CHECK(compare_groups(*rt_0, *rt, *test_context.logger));
        ConstTableRef items = rt->get_table("class_Item");
        std::set<std::int64_t> items_present;
        if (items) {
            for (const Obj& obj : *items)
                items_present.insert(obj.get_primary_key().get_int());
        }
        CHECK(items_present == all_written);
        ConstTableRef counters = rt->get_table("class_Counter");
        for (auto& writer : clients) {
            std::int64_t count = 0;
            if (counters) {
                if (ObjKey key = counters->find_primary_key(writer.index))
                    count = counters->get_object(key).get<Int>("count");
            }
            CHECK_EQUAL(count, std::int64_t(writer.written.size()));
        }
    }
}
