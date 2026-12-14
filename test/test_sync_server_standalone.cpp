// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <thread>

#include <realm/db.hpp>
#include <realm/sync/client.hpp>
#include <realm/sync/network/default_socket.hpp>
#include <realm/sync/noinst/client_history_impl.hpp>
#include <realm/sync/noinst/server/crypto_server.hpp>
#include <realm/sync/noinst/server/server.hpp>
#include <realm/transaction.hpp>
#include <realm/util/future.hpp>

#include "sync_fixtures.hpp" // only for test_server_key_path() and the signed test tokens
#include "test.hpp"
#include "util/thread_wrapper.hpp"

using namespace realm;
using namespace realm::sync;
using namespace realm::test_util;
using namespace realm::fixtures;

namespace {

// Thread-safe clock that the test can move forward.
class AdjustableClock : public sync::Clock {
public:
    explicit AdjustableClock(std::int_fast64_t seconds_since_epoch)
        : m_seconds{seconds_since_epoch}
    {
    }
    void set(std::int_fast64_t seconds_since_epoch) noexcept
    {
        m_seconds = seconds_since_epoch;
    }
    time_point now() const noexcept override
    {
        return time_point{std::chrono::seconds{m_seconds.load()}};
    }

private:
    std::atomic<std::int_fast64_t> m_seconds;
};

// Logger that keeps everything logged through it, to check what ends up in
// the server log.
class CapturingLogger : public util::Logger {
public:
    CapturingLogger()
    {
        set_level_threshold(Level::all);
    }
    std::string text() const
    {
        std::lock_guard lock(m_mutex);
        return m_text;
    }

protected:
    void do_log(const util::LogCategory&, Level, const std::string& message) override
    {
        std::lock_guard lock(m_mutex);
        m_text += message;
        m_text += '\n';
    }

private:
    mutable std::mutex m_mutex;
    std::string m_text;
};

// A sync server running on its own thread.
class TestServer {
public:
    TestServer(const std::string& dir, std::optional<PKey> public_key, Server::Config config)
        : m_server(dir, std::move(public_key), std::move(config))
    {
        m_server.start();
        m_thread.start([this] {
            m_server.run();
        });
    }
    ~TestServer()
    {
        m_server.stop();
        m_thread.join();
    }
    network::Endpoint::port_type port() const
    {
        return m_server.listen_endpoint().port();
    }
    Server& server()
    {
        return m_server;
    }

private:
    Server m_server;
    ThreadWrapper m_thread;
};

Server::Config make_server_config(std::shared_ptr<util::Logger> logger)
{
    Server::Config config;
    config.logger = std::move(logger);
    config.listen_address = "localhost";
    config.listen_port = ""; // let the OS pick a free port
    config.tcp_no_delay = true;
    return config;
}

std::optional<PKey> test_public_key()
{
    return PKey::load_public(test_server_key_path());
}

// What happened to a client session.
struct Outcome {
    bool connected = false;
    std::optional<Status> error; // first error reported for the session
};

// Connects a client session to `port` with `token`, commits a change to the
// client Realm (unless `write` is false), and waits until either the upload
// is complete or the session reports an error.
Outcome run_session(unit_test::TestContext& test_context, network::Endpoint::port_type port, std::string token,
                    std::string realm_path = "/test", bool write = true)
{
    SHARED_GROUP_TEST_PATH(client_path);
    auto logger = test_context.logger;
    auto socket_provider = std::make_shared<websocket::DefaultSocketProvider>(logger, "");
    Client::Config client_config;
    client_config.logger = logger;
    client_config.socket_provider = socket_provider;
    client_config.reconnect_mode = ReconnectMode::testing; // no automatic reconnect
    Client client(std::move(client_config));

    // Shared with the client callbacks, which may run after this function's
    // locals are gone.
    struct State {
        std::mutex mutex;
        Outcome outcome;
        std::optional<util::Promise<void>> promise;
        bool settled = false;
        void settle() // `mutex` must be locked
        {
            if (!settled) {
                settled = true;
                promise->emplace_value();
            }
        }
    };
    auto state = std::make_shared<State>();
    auto pf = util::make_promise_future<void>();
    state->promise.emplace(std::move(pf.promise));
    {
        auto db = DB::create(make_client_replication(), client_path);

        Session::Config session_config;
        session_config.server_address = "localhost";
        session_config.server_port = port;
        session_config.service_identifier = "/realm-sync";
        session_config.realm_identifier = realm_path;
        session_config.signed_user_token = std::move(token);
        session_config.connection_state_change_listener = [state](ConnectionState conn_state,
                                                                  std::optional<SessionErrorInfo> error) {
            std::lock_guard lock(state->mutex);
            if (conn_state == ConnectionState::connected)
                state->outcome.connected = true;
            if (error && !state->outcome.error) {
                state->outcome.error = error->status;
                state->settle();
            }
        };
        Session session(client, db, nullptr, std::move(session_config));

        if (write) {
            WriteTransaction wt(db);
            wt.get_group().add_table_with_primary_key("class_foo", type_Int, "id");
            wt.commit();
        }

        session.async_wait_for_upload_completion([state](Status status) {
            std::lock_guard lock(state->mutex);
            if (status.is_ok())
                state->settle();
        });
        pf.future.get();
    }
    client.shutdown_and_wait();
    std::lock_guard lock(state->mutex);
    return state->outcome;
}

} // unnamed namespace


// Starts a sync server and connects a sync client to it without using
// ClientServerFixture, to show the minimal setup each side needs.
TEST(SyncServer_StandaloneStartAndConnectClient)
{
    TEST_DIR(server_dir);
    TestServer server(server_dir, test_public_key(), make_server_config(test_context.logger));

    Outcome outcome = run_session(test_context, server.port(), g_signed_test_user_token);
    CHECK(outcome.connected);
    CHECK_NOT(outcome.error);
}


TEST(SyncServer_Auth_RejectsMissingToken)
{
    TEST_DIR(server_dir);
    TestServer server(server_dir, test_public_key(), make_server_config(test_context.logger));

    Outcome outcome = run_session(test_context, server.port(), "");
    CHECK_NOT(outcome.connected);
    CHECK(outcome.error && outcome.error->code() == ErrorCodes::AuthError);
}


TEST(SyncServer_Auth_RejectsUnsignedToken)
{
    TEST_DIR(server_dir);
    TestServer server(server_dir, test_public_key(), make_server_config(test_context.logger));

    Outcome outcome = run_session(test_context, server.port(), g_unsigned_test_user_token);
    CHECK_NOT(outcome.connected);
    CHECK(outcome.error && outcome.error->code() == ErrorCodes::AuthError);
}


TEST(SyncServer_Auth_RejectsTamperedToken)
{
    TEST_DIR(server_dir);
    TestServer server(server_dir, test_public_key(), make_server_config(test_context.logger));

    // Swap the payload of the read-only token with that of the full-access
    // token, keeping the read-only token's signature.
    std::string full = g_signed_test_user_token;
    std::string readonly = g_signed_test_user_token_readonly;
    std::string tampered = full.substr(0, full.find(':')) + readonly.substr(readonly.find(':'));

    Outcome outcome = run_session(test_context, server.port(), tampered);
    CHECK_NOT(outcome.connected);
    CHECK(outcome.error && outcome.error->code() == ErrorCodes::AuthError);
}


TEST(SyncServer_Auth_RejectsTokenSignedWithOtherKey)
{
    TEST_DIR(server_dir);
    auto other_key = PKey::load_public(get_test_resource_path() + "test_pubkey2.pem");
    TestServer server(server_dir, std::move(other_key), make_server_config(test_context.logger));

    Outcome outcome = run_session(test_context, server.port(), g_signed_test_user_token);
    CHECK_NOT(outcome.connected);
    CHECK(outcome.error && outcome.error->code() == ErrorCodes::AuthError);
}


TEST(SyncServer_Auth_FailsClosedWithoutPublicKey)
{
    TEST_DIR(server_dir);
    TestServer server(server_dir, std::nullopt, make_server_config(test_context.logger));

    Outcome outcome = run_session(test_context, server.port(), g_signed_test_user_token);
    CHECK_NOT(outcome.connected);
    CHECK(outcome.error && outcome.error->code() == ErrorCodes::AuthError);
}


TEST(SyncServer_Auth_AllowUnauthenticated)
{
    TEST_DIR(server_dir);
    Server::Config config = make_server_config(test_context.logger);
    config.allow_unauthenticated = true;
    TestServer server(server_dir, std::nullopt, std::move(config));

    Outcome outcome = run_session(test_context, server.port(), "");
    CHECK(outcome.connected);
    CHECK_NOT(outcome.error);
}


TEST(SyncServer_Auth_RejectsExpiredToken)
{
    TEST_DIR(server_dir);
    // g_signed_test_user_token_expiration_specified expires at 3000000000.
    AdjustableClock clock{3000000001};
    Server::Config config = make_server_config(test_context.logger);
    config.token_expiration_clock = &clock;
    TestServer server(server_dir, test_public_key(), std::move(config));

    Outcome outcome = run_session(test_context, server.port(), g_signed_test_user_token_expiration_specified);
    CHECK_NOT(outcome.connected);
    CHECK(outcome.error && outcome.error->code() == ErrorCodes::AuthError);
}


TEST(SyncServer_Auth_RequireTokenExpiry)
{
    TEST_DIR(server_dir);
    AdjustableClock clock{2000000000};
    Server::Config config = make_server_config(test_context.logger);
    config.token_expiration_clock = &clock;
    config.require_token_expiry = true;
    TestServer server(server_dir, test_public_key(), std::move(config));

    // Token without expiry is refused
    {
        Outcome outcome = run_session(test_context, server.port(), g_signed_test_user_token);
        CHECK_NOT(outcome.connected);
        CHECK(outcome.error && outcome.error->code() == ErrorCodes::AuthError);
    }
    // Token with expiry is accepted
    {
        Outcome outcome = run_session(test_context, server.port(), g_signed_test_user_token_expiration_specified);
        CHECK(outcome.connected);
        CHECK_NOT(outcome.error);
    }
}


// When the token of an open connection expires, the server closes the
// connection, and a reconnect with the same token is refused.
TEST(SyncServer_Auth_ClosesConnectionWhenTokenExpires)
{
    TEST_DIR(server_dir);
    AdjustableClock clock{2000000000};
    Server::Config config = make_server_config(test_context.logger);
    config.token_expiration_clock = &clock;
    TestServer server(server_dir, test_public_key(), std::move(config));

    struct State {
        std::mutex mutex;
        std::vector<Status> errors;
        std::optional<util::Promise<void>> first_error, second_error;
    };
    auto state = std::make_shared<State>();
    auto first_error = util::make_promise_future<void>();
    auto second_error = util::make_promise_future<void>();
    state->first_error.emplace(std::move(first_error.promise));
    state->second_error.emplace(std::move(second_error.promise));

    SHARED_GROUP_TEST_PATH(client_path);
    auto socket_provider = std::make_shared<websocket::DefaultSocketProvider>(test_context.logger, "");
    Client::Config client_config;
    client_config.logger = test_context.logger;
    client_config.socket_provider = socket_provider;
    client_config.reconnect_mode = ReconnectMode::testing;
    Client client(std::move(client_config));
    {
        auto db = DB::create(make_client_replication(), client_path);

        Session::Config session_config;
        session_config.server_address = "localhost";
        session_config.server_port = server.port();
        session_config.service_identifier = "/realm-sync";
        session_config.realm_identifier = "/test";
        session_config.signed_user_token = g_signed_test_user_token_expiration_specified;
        session_config.connection_state_change_listener = [state](ConnectionState,
                                                                  std::optional<SessionErrorInfo> error) {
            if (!error)
                return;
            std::lock_guard lock(state->mutex);
            state->errors.push_back(error->status);
            if (state->errors.size() == 1)
                state->first_error->emplace_value();
            else if (state->errors.size() == 2)
                state->second_error->emplace_value();
        };
        Session session(client, db, nullptr, std::move(session_config));

        auto wait_upload = [&] {
            auto pf = util::make_promise_future<bool>();
            session.async_wait_for_upload_completion([promise = std::move(pf.promise)](Status status) mutable {
                promise.emplace_value(status.is_ok());
            });
            return pf.future.get();
        };
        CHECK(wait_upload());

        // Expire the token, then make the client send a message.
        clock.set(3000000001);
        {
            WriteTransaction wt(db);
            wt.get_group().add_table_with_primary_key("class_bar", type_Int, "id");
            wt.commit();
        }
        first_error.future.get();
        {
            std::lock_guard lock(state->mutex);
            CHECK_EQUAL(state->errors[0].code(), ErrorCodes::ConnectionClosed);
        }

        // Reconnecting with the expired token is refused.
        client.cancel_reconnect_delay();
        second_error.future.get();
        {
            std::lock_guard lock(state->mutex);
            CHECK_EQUAL(state->errors[1].code(), ErrorCodes::AuthError);
        }
    }
    client.shutdown_and_wait();
}


// The expiry timer may fire before the token counts as expired, as when the
// system clock is stepped back. It then waits again, so a connection that
// sends nothing is still closed once the token expires.
TEST(SyncServer_Auth_ExpiryTimerWaitsAgainIfTokenHasNotExpired)
{
    TEST_DIR(server_dir);
    // g_signed_test_user_token_expiration_specified expires at 3000000000, and
    // is expired only after that, so the timer fires after one second while
    // the clock stands still, and finds the token valid.
    AdjustableClock clock{3000000000};
    Server::Config config = make_server_config(test_context.logger);
    config.token_expiration_clock = &clock;
    TestServer server(server_dir, test_public_key(), std::move(config));

    struct State {
        std::mutex mutex;
        std::optional<std::promise<Status>> first_error = std::promise<Status>();
    };
    auto state = std::make_shared<State>();
    auto first_error = state->first_error->get_future();

    SHARED_GROUP_TEST_PATH(client_path);
    auto socket_provider = std::make_shared<websocket::DefaultSocketProvider>(test_context.logger, "");
    Client::Config client_config;
    client_config.logger = test_context.logger;
    client_config.socket_provider = socket_provider;
    client_config.reconnect_mode = ReconnectMode::testing;
    Client client(std::move(client_config));
    {
        auto db = DB::create(make_client_replication(), client_path);

        Session::Config session_config;
        session_config.server_address = "localhost";
        session_config.server_port = server.port();
        session_config.service_identifier = "/realm-sync";
        session_config.realm_identifier = "/test";
        session_config.signed_user_token = g_signed_test_user_token_expiration_specified;
        session_config.connection_state_change_listener = [state](ConnectionState,
                                                                  std::optional<SessionErrorInfo> error) {
            std::lock_guard lock(state->mutex);
            if (error && state->first_error) {
                state->first_error->set_value(error->status);
                state->first_error.reset();
            }
        };
        Session session(client, db, nullptr, std::move(session_config));

        auto pf = util::make_promise_future<bool>();
        session.async_wait_for_download_completion([promise = std::move(pf.promise)](Status status) mutable {
            promise.emplace_value(status.is_ok());
        });
        CHECK(pf.future.get());

        // Let the timer fire while the token is still valid, then expire it
        // without the client sending anything.
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        clock.set(3000000001);

        if (CHECK(first_error.wait_for(std::chrono::seconds(10)) == std::future_status::ready))
            CHECK_EQUAL(first_error.get().code(), ErrorCodes::ConnectionClosed);
    }
    client.shutdown_and_wait();
}


TEST(SyncServer_Auth_ReadOnlyTokenCannotUpload)
{
    TEST_DIR(server_dir);
    TestServer server(server_dir, test_public_key(), make_server_config(test_context.logger));

    // Binding and downloading is allowed
    {
        Outcome outcome = run_session(test_context, server.port(), g_signed_test_user_token_readonly, "/test",
                                      /*write=*/false);
        CHECK(outcome.connected);
        CHECK_NOT(outcome.error);
    }
    // Uploading changes is not
    {
        Outcome outcome = run_session(test_context, server.port(), g_signed_test_user_token_readonly);
        CHECK(outcome.connected);
        CHECK(outcome.error && outcome.error->code() == ErrorCodes::SyncPermissionDenied);
    }
}


TEST(SyncServer_Auth_TokenForPathIsLimitedToThatPath)
{
    TEST_DIR(server_dir);
    TestServer server(server_dir, test_public_key(), make_server_config(test_context.logger));

    {
        Outcome outcome = run_session(test_context, server.port(), g_signed_test_user_token_for_path, "/valid");
        CHECK(outcome.connected);
        CHECK_NOT(outcome.error);
    }
    {
        Outcome outcome = run_session(test_context, server.port(), g_signed_test_user_token_for_path, "/other");
        CHECK(outcome.connected);
        CHECK(outcome.error && outcome.error->code() == ErrorCodes::SyncPermissionDenied);
    }
}


TEST(SyncServer_Auth_TokenIsNotLogged)
{
    TEST_DIR(server_dir);
    auto logger = std::make_shared<CapturingLogger>();
    {
        TestServer server(server_dir, test_public_key(), make_server_config(logger));
        Outcome outcome = run_session(test_context, server.port(), g_signed_test_user_token);
        CHECK(outcome.connected);
    }
    std::string log = logger->text();
    // Make sure the request was actually logged, so the check below means
    // something.
    CHECK(log.find("HTTP request received") != std::string::npos);
    CHECK(log.find("<redacted>") != std::string::npos);
    // The payload part of the token must not appear anywhere.
    std::string token = g_signed_test_user_token;
    std::string payload = token.substr(0, token.find(':'));
    CHECK(log.find(payload) == std::string::npos);
}
