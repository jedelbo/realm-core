////////////////////////////////////////////////////////////////////////////
//
// Copyright 2026 Realm Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
////////////////////////////////////////////////////////////////////////////

// App against a real realm-token-issuer, with App's default HTTP transport,
// and syncing through a sync server that verifies the issuer's tokens.

#include <util/test_file.hpp>
#include <util/test_path.hpp>
#include <util/test_utils.hpp>
#include <util/sync/sync_test_utils.hpp>

#if REALM_APP_SERVICES

#include <realm/object-store/object_schema.hpp>
#include <realm/object-store/property.hpp>
#include <realm/object-store/schema.hpp>

#include <realm/object-store/sync/app.hpp>
#include <realm/object-store/sync/app_user.hpp>
#include <realm/object-store/sync/default_network_transport.hpp>
#include <realm/object-store/sync/sync_manager.hpp>
#include <realm/object-store/sync/sync_session.hpp>
#include <realm/sync/noinst/server/access_control.hpp>
#include <realm/sync/noinst/server/server.hpp>
#include <realm/sync/noinst/server/token_issuer.hpp>
#include <realm/util/file.hpp>

#include <catch2/catch_all.hpp>

#include <future>
#include <thread>

using namespace realm;
using namespace realm::app;
using namespace realm::sync::token_issuer;

namespace {

// Cheap scrypt parameters, so that the tests don't spend their time hashing.
const ScryptParams g_fast{1 << 10, 8, 1};

std::string private_key_path()
{
    return test_util::get_test_resource_path() + "test.pem";
}

std::string public_key_path()
{
    return test_util::get_test_resource_path() + "test_pubkey.pem";
}

// A sync server that verifies tokens with the issuer's public key.
class TestServer {
public:
    TestServer()
        : m_dir(util::make_temp_dir())
        , m_server(m_dir, sync::PKey::load_public(public_key_path()), make_config())
    {
        m_server.start();
        m_thread = std::thread([this] {
            m_server.run();
        });
    }
    ~TestServer()
    {
        m_server.stop();
        m_thread.join();
        util::try_remove_dir_recursive(m_dir);
    }
    std::string sync_route() const
    {
        return util::format("ws://127.0.0.1:%1/realm-sync", m_server.listen_endpoint().port());
    }

private:
    static sync::Server::Config make_config()
    {
        sync::Server::Config config;
        config.logger = util::Logger::get_default_logger();
        config.listen_address = "127.0.0.1";
        config.listen_port = "";
        config.disable_sync_to_disk = true;
        config.require_token_expiry = true;
        return config;
    }

    std::string m_dir;
    sync::Server m_server;
    std::thread m_thread;
};

// A token issuer on its own thread, on an OS-chosen loopback port. alice may
// use the app "notes", and bob the apps "notes" and "diary".
class TestIssuer {
public:
    explicit TestIssuer(std::string sync_route = "ws://127.0.0.1:1/realm-sync")
        : m_dir(util::make_temp_dir())
        , m_users_file(save_users(m_dir))
        , m_service(UserStore::load(m_users_file), sync::PKey::load_private(private_key_path()),
                    make_config(std::move(sync_route), m_users_file))
    {
        m_service.start();
        m_thread = std::thread([this] {
            m_service.run();
        });
    }
    ~TestIssuer()
    {
        stop();
        util::try_remove_dir_recursive(m_dir);
    }
    void stop()
    {
        m_service.stop();
        if (m_thread.joinable())
            m_thread.join();
    }
    std::string url(const std::string& path = "") const
    {
        return util::format("http://127.0.0.1:%1%2", m_service.listen_endpoint().port(), path);
    }
    // Changes the users file, which the issuer rereads at its next request.
    template <class Change>
    void change_users(Change&& change)
    {
        UserStore users = UserStore::load(m_users_file);
        change(users);
        users.save(m_users_file);
    }

private:
    static std::string save_users(const std::string& dir)
    {
        UserStore users;
        users.set_password("alice", "correct horse", g_fast);
        users.grant("alice", "notes", {"download", "upload"});
        users.set_password("bob", "battery staple", g_fast);
        users.grant("bob", "notes", {"download", "upload"});
        users.grant("bob", "diary", {"download", "upload"});
        std::string file = util::File::resolve("users.json", dir);
        users.save(file);
        return file;
    }
    static TokenService::Config make_config(std::string sync_route, const std::string& users_file)
    {
        TokenService::Config config;
        config.logger = util::Logger::get_default_logger();
        config.listen_port = "";
        config.sync_route = std::move(sync_route);
        config.users_file = users_file;
        return config;
    }

    const std::string m_dir;
    const std::string m_users_file;
    TokenService m_service;
    std::thread m_thread;
};

// An App with the id `app_id` for the issuer at `base_url`, with its files in `dir`.
SharedApp make_app(const std::string& base_url, const std::string& dir, const std::string& app_id = "notes",
                   AppConfig::MetadataMode metadata_mode = AppConfig::MetadataMode::InMemory)
{
    AppConfig config;
    config.app_id = app_id;
    config.base_url = base_url;
    config.metadata_mode = metadata_mode;
    config.base_file_path = dir;
    // A stopped issuer keeps its listening socket, so requests to it time
    // out rather than being refused. Keep that short.
    config.default_request_timeout_ms = 2000;
    return App::get_app(App::CacheMode::Disabled, config);
}

// The completion handlers run on the transport's thread.
std::pair<std::shared_ptr<User>, std::optional<AppError>> log_in(App& app, const std::string& username,
                                                                 const std::string& password)
{
    auto promise = std::make_shared<std::promise<std::pair<std::shared_ptr<User>, std::optional<AppError>>>>();
    auto future = promise->get_future();
    app.log_in_with_credentials(AppCredentials::username_password(username, password),
                                [promise](const std::shared_ptr<User>& user, std::optional<AppError> error) {
                                    promise->set_value({user, std::move(error)});
                                });
    REQUIRE(future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
    return future.get();
}

std::shared_ptr<User> log_in_ok(App& app, const std::string& username, const std::string& password)
{
    auto [user, error] = log_in(app, username, password);
    REQUIRE_FALSE(error);
    REQUIRE(user);
    return user;
}

template <class Start>
std::optional<AppError> wait_for(Start&& start)
{
    auto promise = std::make_shared<std::promise<std::optional<AppError>>>();
    auto future = promise->get_future();
    start([promise](std::optional<AppError> error) {
        promise->set_value(std::move(error));
    });
    REQUIRE(future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
    return future.get();
}

std::optional<AppError> refresh(App& app, const std::shared_ptr<User>& user)
{
    return wait_for([&](auto&& done) {
        app.refresh_custom_data(user, std::move(done));
    });
}

Schema note_schema()
{
    return Schema{ObjectSchema(
        "Note", {{"_id", PropertyType::Int, Property::IsPrimary{true}}, {"text", PropertyType::String}})};
}

struct ErrorCollector {
    std::mutex mutex;
    std::vector<SyncError> errors;
    std::vector<SyncError> get()
    {
        std::lock_guard lock(mutex);
        return errors;
    }
};

// A file that syncs a partition of the user's app.
SyncTestFile make_file(std::shared_ptr<User> user, std::shared_ptr<ErrorCollector> errors,
                       std::string partition = std::string(SyncConfig::default_partition))
{
    SyncConfig config(user, std::move(partition));
    SyncTestFile file(config, SyncSessionStopPolicy::Immediately,
                      [errors](std::shared_ptr<SyncSession>, SyncError e) {
                          std::lock_guard lock(errors->mutex);
                          errors->errors.push_back(std::move(e));
                      });
    file.schema = note_schema();
    file.schema_version = 1;
    return file;
}

void add_note(Realm& realm, int64_t id, const std::string& text)
{
    realm.begin_transaction();
    realm.read_group().get_table("class_Note")->create_object_with_primary_key(id).set("text", text);
    realm.commit_transaction();
}

// The notes in the Realm after downloading the server's state.
std::vector<std::string> downloaded_notes(Realm& realm)
{
    REQUIRE(!wait_for_download(realm));
    realm.refresh();
    std::vector<std::string> notes;
    for (auto& obj : *realm.read_group().get_table("class_Note"))
        notes.push_back(obj.get<String>("text"));
    return notes;
}

} // unnamed namespace

TEST_CASE("App with realm-token-issuer: log in", "[sync][app][token issuer]") {
    TestIssuer issuer("wss://sync.example.com/realm-sync");
    test_util::TestDirGuard dir(util::make_temp_dir());
    auto app = make_app(issuer.url(), dir);

    SECTION("valid credentials") {
        auto user = log_in_ok(*app, "alice", "correct horse");
        CHECK(user->user_id() == "alice");
        CHECK(user->is_logged_in());
        CHECK(app->current_user() == user);
        CHECK_FALSE(user->access_token_refresh_required());

        // The issuer's access token is accepted by the sync server
        sync::AccessControl access_control(sync::PKey::load_public(public_key_path()));
        sync::AccessToken::ParseError parse_error;
        auto access = access_control.verify_access_token(user->access_token(), &parse_error);
        CHECK(parse_error == sync::AccessToken::ParseError::none);
        REQUIRE(access);
        CHECK(access->identity == "alice");
        // for the Realm of the app
        CHECK(access->path == std::optional<std::string>("/notes"));

        // The sync route comes from the issuer
        auto [sync_route, verified] = app->sync_manager()->sync_route();
        CHECK(sync_route == "wss://sync.example.com/realm-sync");
        CHECK(verified);
    }

    SECTION("a wrong password") {
        auto [user, error] = log_in(*app, "alice", "wrong password");
        CHECK_FALSE(user);
        REQUIRE(error);
        CHECK(error->code() == ErrorCodes::InvalidPassword);
        CHECK(error->additional_status_code == 401);
        CHECK(app->all_users().empty());
    }

    SECTION("an app the user has not been granted") {
        test_util::TestDirGuard dir2(util::make_temp_dir());
        auto diary = make_app(issuer.url(), dir2, "diary");
        auto [user, error] = log_in(*diary, "alice", "correct horse");
        CHECK_FALSE(user);
        REQUIRE(error);
        CHECK(error->code() == ErrorCodes::UserAppDomainMismatch);
        CHECK(error->additional_status_code == 403);
        CHECK(diary->all_users().empty());
    }

    SECTION("an unknown user looks like a wrong password") {
        auto [user, error] = log_in(*app, "mallory", "correct horse");
        CHECK_FALSE(user);
        REQUIRE(error);
        CHECK(error->code() == ErrorCodes::InvalidPassword);
    }

    SECTION("an unreachable issuer") {
        issuer.stop();
        auto [user, error] = log_in(*app, "alice", "correct horse");
        CHECK_FALSE(user);
        REQUIRE(error);
        CHECK(error->code() == ErrorCodes::HTTPError);
        CHECK_THAT(std::string(error->reason()), Catch::Matchers::ContainsSubstring("Timed out"));
        CHECK(error->additional_status_code.value_or(0) == 0);
        CHECK_FALSE(app->sync_manager()->sync_route().second);
    }

    SECTION("an issuer without a sync route") {
        TestIssuer no_route("");
        test_util::TestDirGuard dir2(util::make_temp_dir());
        auto app2 = make_app(no_route.url(), dir2);
        auto [user, error] = log_in(*app2, "alice", "correct horse");
        CHECK_FALSE(user);
        REQUIRE(error);
        CHECK(error->additional_status_code == 404);
    }

    SECTION("unusable base URLs") {
        for (std::string url : {"ftp://127.0.0.1", "http://", "http://user:pw@127.0.0.1"}) {
            CAPTURE(url);
            test_util::TestDirGuard dir2(util::make_temp_dir());
            // Either App rejects the URL up front or the login fails
            bool failed = false;
            try {
                auto app2 = make_app(url, dir2);
                failed = log_in(*app2, "alice", "correct horse").second.has_value();
            }
            catch (const Exception&) {
                failed = true;
            }
            CHECK(failed);
        }
    }
}

TEST_CASE("App with realm-token-issuer: refresh and log out", "[sync][app][token issuer]") {
    TestIssuer issuer;
    test_util::TestDirGuard dir(util::make_temp_dir());
    auto app = make_app(issuer.url(), dir);
    auto user = log_in_ok(*app, "alice", "correct horse");
    std::string first_token = user->access_token();

    SECTION("refresh gets a new access token") {
        // Tokens issued within the same second are identical; wait for a
        // different "iat".
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        CHECK_FALSE(refresh(*app, user));
        CHECK(user->access_token() != first_token);
        CHECK(user->is_logged_in());
    }

    SECTION("a failed refresh keeps the user logged in") {
        issuer.stop();
        auto error = refresh(*app, user);
        REQUIRE(error);
        CHECK(error->additional_status_code.value_or(0) == 0);
        CHECK(user->is_logged_in());
        CHECK(user->access_token() == first_token);
    }

    SECTION("log out revokes the refresh token") {
        std::string refresh_token = user->refresh_token();
        CHECK_FALSE(wait_for([&](auto&& done) {
            app->log_out(user, std::move(done));
        }));
        CHECK_FALSE(user->is_logged_in());
        CHECK(user->access_token().empty());

        auto error = refresh(*app, user);
        REQUIRE(error);
        CHECK(error->code() == ErrorCodes::ClientUserNotLoggedIn);

        Request request;
        request.method = HttpMethod::post;
        request.url = issuer.url("/session");
        request.timeout_ms = 10'000;
        request.headers = {{"Authorization", "Bearer " + refresh_token}};
        auto promise = std::make_shared<std::promise<Response>>();
        auto future = promise->get_future();
        app->config().transport->send_request_to_server(request, [promise](const Response& response) {
            promise->set_value(response);
        });
        REQUIRE(future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        CHECK(future.get().http_status_code == 401);

        // Logging in again revives the same user
        auto again = log_in_ok(*app, "alice", "correct horse");
        CHECK(again == user);
        CHECK(user->is_logged_in());
    }
}

TEST_CASE("App with realm-token-issuer: sync through a server that verifies tokens", "[sync][app][token issuer]") {
    TestServer server;
    TestIssuer issuer(server.sync_route());
    test_util::TestDirGuard dir(util::make_temp_dir());
    auto app = make_app(issuer.url(), dir);
    auto alice = log_in_ok(*app, "alice", "correct horse");
    auto errors = std::make_shared<ErrorCollector>();

    SECTION("two devices of the same user see each other's writes") {
        auto file_1 = make_file(alice, errors);
        auto file_2 = make_file(alice, errors);
        auto realm_1 = Realm::get_shared_realm(file_1);
        auto realm_2 = Realm::get_shared_realm(file_2);

        add_note(*realm_1, 1, "hello");
        REQUIRE(!wait_for_upload(*realm_1));
        CHECK(downloaded_notes(*realm_2) == std::vector<std::string>{"hello"});
        CHECK(errors->get().empty());
    }

    SECTION("the users of an app share its Realm, and each app has its own") {
        auto alices_file = make_file(alice, errors);
        auto alices = Realm::get_shared_realm(alices_file);
        add_note(*alices, 1, "from alice");
        REQUIRE(!wait_for_upload(*alices));

        auto bob = log_in_ok(*app, "bob", "battery staple");
        auto bobs_file = make_file(bob, errors);
        auto bobs = Realm::get_shared_realm(bobs_file);
        CHECK(downloaded_notes(*bobs) == std::vector<std::string>{"from alice"});

        test_util::TestDirGuard diary_dir(util::make_temp_dir());
        auto diary = make_app(issuer.url(), diary_dir, "diary");
        auto bob_in_diary = log_in_ok(*diary, "bob", "battery staple");
        auto diary_realm_file = make_file(bob_in_diary, errors);
        auto diary_realm = Realm::get_shared_realm(diary_realm_file);
        CHECK(downloaded_notes(*diary_realm).empty());
        CHECK(errors->get().empty());
        diary_realm->close();
        diary->sync_manager()->tear_down_for_testing();
    }

    SECTION("each partition of an app is a Realm of its own, shared by the app's users") {
        auto reds_file = make_file(alice, errors, "teams/red");
        auto reds = Realm::get_shared_realm(reds_file);
        add_note(*reds, 1, "in red");
        REQUIRE(!wait_for_upload(*reds));

        auto defaults_file = make_file(alice, errors);
        auto defaults = Realm::get_shared_realm(defaults_file);
        CHECK(downloaded_notes(*defaults).empty());

        auto bob = log_in_ok(*app, "bob", "battery staple");
        auto bobs_red_file = make_file(bob, errors, "teams/red");
        auto bobs_red = Realm::get_shared_realm(bobs_red_file);
        CHECK(downloaded_notes(*bobs_red) == std::vector<std::string>{"in red"});
        auto bobs_blue_file = make_file(bob, errors, "teams/blue");
        auto bobs_blue = Realm::get_shared_realm(bobs_blue_file);
        CHECK(downloaded_notes(*bobs_blue).empty());
        CHECK(errors->get().empty());
    }

    SECTION("the partitions of another app are not among an app's") {
        auto alices_file = make_file(alice, errors, "shared");
        auto alices = Realm::get_shared_realm(alices_file);
        add_note(*alices, 1, "in notes");
        REQUIRE(!wait_for_upload(*alices));

        test_util::TestDirGuard diary_dir(util::make_temp_dir());
        auto diary = make_app(issuer.url(), diary_dir, "diary");
        auto bob = log_in_ok(*diary, "bob", "battery staple");
        auto bobs_file = make_file(bob, errors, "shared");
        auto bobs = Realm::get_shared_realm(bobs_file);
        CHECK(downloaded_notes(*bobs).empty());
        CHECK(errors->get().empty());
        bobs->close();
        diary->sync_manager()->tear_down_for_testing();
    }

    SECTION("a user's private Realm, users/<user id>, is theirs alone") {
        auto alices_file = make_file(alice, errors, "users/" + alice->user_id());
        auto alices = Realm::get_shared_realm(alices_file);
        add_note(*alices, 1, "alice's");
        REQUIRE(!wait_for_upload(*alices));
        CHECK(errors->get().empty());

        auto bob = log_in_ok(*app, "bob", "battery staple");
        auto bobs_errors = std::make_shared<ErrorCollector>();
        auto bobs_file = make_file(bob, bobs_errors, "users/" + alice->user_id());
        auto bobs = Realm::get_shared_realm(bobs_file);
        timed_sleeping_wait_for([&] {
            return !bobs_errors->get().empty();
        });
        CHECK(bobs_errors->get()[0].status == ErrorCodes::SyncPermissionDenied);
        bobs->close();
    }

    SECTION("a user granted only a Realm of an app may log in to it, and use that Realm only") {
        auto reds_file = make_file(alice, errors, "teams/red");
        auto reds = Realm::get_shared_realm(reds_file);
        add_note(*reds, 1, "in red");
        REQUIRE(!wait_for_upload(*reds));

        issuer.change_users([](UserStore& users) {
            users.set_password("carol", "carol's password", g_fast);
            users.grant_realm("carol", "notes", "teams/red", {"download"});
        });
        auto carol = log_in_ok(*app, "carol", "carol's password");
        auto carols_red_file = make_file(carol, errors, "teams/red");
        auto carols_red = Realm::get_shared_realm(carols_red_file);
        CHECK(downloaded_notes(*carols_red) == std::vector<std::string>{"in red"});
        CHECK(errors->get().empty());

        auto carols_errors = std::make_shared<ErrorCollector>();
        auto carols_default_file = make_file(carol, carols_errors);
        auto carols_default = Realm::get_shared_realm(carols_default_file);
        timed_sleeping_wait_for([&] {
            return !carols_errors->get().empty();
        });
        CHECK(carols_errors->get()[0].status == ErrorCodes::SyncPermissionDenied);
        carols_default->close();
    }

    SECTION("an app's Realms are where the issuer has mapped the app to") {
        auto alices_file = make_file(alice, errors);
        auto alices = Realm::get_shared_realm(alices_file);
        add_note(*alices, 1, "in notes");
        REQUIRE(!wait_for_upload(*alices));

        issuer.change_users([](UserStore& users) {
            users.map_app("diary", "/notes");
        });
        test_util::TestDirGuard diary_dir(util::make_temp_dir());
        auto diary = make_app(issuer.url(), diary_dir, "diary");
        auto bob = log_in_ok(*diary, "bob", "battery staple");
        auto bobs_file = make_file(bob, errors);
        auto bobs = Realm::get_shared_realm(bobs_file);
        CHECK(downloaded_notes(*bobs) == std::vector<std::string>{"in notes"});
        CHECK(errors->get().empty());
        bobs->close();
        diary->sync_manager()->tear_down_for_testing();
    }

    SECTION("an expired access token is renewed before the session connects") {
        alice->update_data_for_testing([](UserData& data) {
            data.access_token = RealmJWT(encode_fake_jwt("expired", 123, 456));
        });
        REQUIRE(alice->access_token_refresh_required());

        auto file = make_file(alice, errors);
        auto realm = Realm::get_shared_realm(file);
        add_note(*realm, 2, "renewed");
        REQUIRE(!wait_for_upload(*realm));
        CHECK_FALSE(alice->access_token_refresh_required());
        CHECK(errors->get().empty());
    }

    SECTION("a user whose app is taken away is logged out at the next token refresh") {
        issuer.change_users([](UserStore& users) {
            users.revoke("alice", "notes");
        });
        alice->update_data_for_testing([](UserData& data) {
            data.access_token = RealmJWT(encode_fake_jwt("expired", 123, 456));
        });

        auto file = make_file(alice, errors);
        auto realm = Realm::get_shared_realm(file);
        timed_sleeping_wait_for([&] {
            return !errors->get().empty();
        });
        auto collected = errors->get();
        REQUIRE(collected.size() == 1);
        CHECK(collected[0].status == ErrorCodes::AuthError);
        timed_sleeping_wait_for([&] {
            return !alice->is_logged_in();
        });
    }

    app->sync_manager()->tear_down_for_testing();
}

TEST_CASE("App with realm-token-issuer: a restarted App fetches the sync route before syncing",
          "[sync][app][token issuer]") {
    TestServer server;
    TestIssuer issuer(server.sync_route());
    test_util::TestDirGuard dir(util::make_temp_dir());
    {
        auto app = make_app(issuer.url(), dir, "notes", AppConfig::MetadataMode::NoEncryption);
        log_in_ok(*app, "bob", "battery staple");
        app->sync_manager()->tear_down_for_testing();
    }

    auto app = make_app(issuer.url(), dir, "notes", AppConfig::MetadataMode::NoEncryption);
    auto bob = app->current_user();
    REQUIRE(bob);
    CHECK(bob->user_id() == "bob");
    CHECK(bob->is_logged_in());
    // The persisted access token is still valid, but the sync route is not
    // known until the location has been fetched again
    CHECK_FALSE(app->sync_manager()->sync_route().second);
    CHECK(bob->access_token_refresh_required());

    auto errors = std::make_shared<ErrorCollector>();
    auto file = make_file(bob, errors);
    auto realm = Realm::get_shared_realm(file);
    add_note(*realm, 3, "after restart");
    REQUIRE(!wait_for_upload(*realm));
    auto [sync_route, verified] = app->sync_manager()->sync_route();
    CHECK(sync_route == server.sync_route());
    CHECK(verified);
    CHECK(errors->get().empty());

    realm->close();
    app->sync_manager()->tear_down_for_testing();
}

#endif // REALM_APP_SERVICES
