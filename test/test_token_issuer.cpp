// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include <realm/sync/noinst/server/token_issuer.hpp>

#include <realm/sync/noinst/server/access_control.hpp>
#include <realm/util/file.hpp>

#include <external/json/json.hpp>

#include <fstream>
#include <mutex>
#include <sstream>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "sync_fixtures.hpp"
#include "test.hpp"
#include "util/thread_wrapper.hpp"

using namespace realm;
using namespace realm::sync;
using namespace realm::sync::token_issuer;
using namespace realm::test_util;

namespace {

// Cheap scrypt parameters, so the tests run fast. Production uses the defaults.
const ScryptParams g_fast{1 << 10, 8, 1};

std::string read_file(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

const std::vector<std::string> g_read_write{"download", "upload"};

// A user store where "alice" may read and write in the app "notes", "bob" may
// only read in it, and "root" may read and write in every app.
UserStore make_store()
{
    UserStore store;
    store.set_password("alice", "correct horse", g_fast);
    store.grant("alice", "notes", g_read_write);
    store.set_password("bob", "battery staple", g_fast);
    store.grant("bob", "notes", {"download"});
    store.set_password("root", "root password", g_fast);
    store.grant("root", g_all_apps, g_read_write);
    return store;
}

// A token service running on its own thread on localhost.
class TestTokenService {
public:
    TestTokenService(UserStore store, TokenService::Config config)
        : m_service(std::move(store), PKey::load_private(get_test_resource_path() + "test.pem"), std::move(config))
    {
        m_service.start();
        m_thread.start([this] {
            m_service.run();
        });
    }
    ~TestTokenService()
    {
        m_service.stop();
        m_thread.join();
    }
    network::Endpoint::port_type port() const
    {
        return m_service.listen_endpoint().port();
    }

private:
    TokenService m_service;
    ThreadWrapper m_thread;
};

TokenService::Config make_config(unit_test::TestContext& test_context)
{
    TokenService::Config config;
    config.logger = test_context.logger;
    config.listen_address = "localhost";
    config.listen_port = "";
    return config;
}

struct Response {
    int status = 0;
    std::string body;
};

// Sends a raw HTTP request and reads the response until the server closes
// the connection.
Response send_raw(network::Endpoint::port_type port, const std::string& request)
{
    network::Service service;
    network::Socket socket(service);
    network::Resolver resolver(service);
    auto endpoints = resolver.resolve(network::Resolver::Query("localhost", util::to_string(port)));
    socket.connect(*endpoints.begin());
    socket.write(request.data(), request.size());
    std::string raw;
    char buffer[4096];
    std::error_code ec;
    while (std::size_t n = socket.read_some(buffer, sizeof buffer, ec))
        raw.append(buffer, n);

    Response response;
    if (raw.rfind("HTTP/1.1 ", 0) == 0)
        response.status = std::stoi(raw.substr(9, 3));
    if (auto i = raw.find("\r\n\r\n"); i != std::string::npos)
        response.body = raw.substr(i + 4);
    return response;
}

Response post_json(network::Endpoint::port_type port, const std::string& body, const std::string& path = "/token")
{
    return send_raw(port, "POST " + path +
                              " HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\n"
                              "Content-Length: " +
                              util::to_string(body.size()) + "\r\n\r\n" + body);
}

Response login(network::Endpoint::port_type port, const std::string& user, const std::string& password,
               const std::string& app_id = "notes")
{
    return post_json(port, nlohmann::json{{"username", user}, {"password", password}, {"app_id", app_id}}.dump());
}

std::string error_code_of(const Response& r)
{
    auto body = nlohmann::json::parse(r.body, nullptr, false);
    if (!body.is_object() || !body.contains("error_code"))
        return {};
    return body["error_code"].get<std::string>();
}

// Logs in and returns the refresh token, or an empty string.
std::string login_for_refresh_token(network::Endpoint::port_type port, const std::string& user,
                                    const std::string& password, const std::string& app_id = "notes")
{
    Response r = login(port, user, password, app_id);
    if (r.status != 200)
        return {};
    return nlohmann::json::parse(r.body)["refresh_token"].get<std::string>();
}

// POST or DELETE /session with `token` as the bearer token.
Response session_request(network::Endpoint::port_type port, const std::string& method, const std::string& token)
{
    return send_raw(port, method + " /session HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " + token +
                              "\r\nContent-Length: 0\r\n\r\n");
}

std::optional<AccessToken> verify(const std::string& token)
{
    AccessControl access_control(PKey::load_public(get_test_resource_path() + "test_pubkey.pem"));
    AccessToken::ParseError error;
    auto parsed = access_control.verify_access_token(token, &error);
    if (error != AccessToken::ParseError::none)
        return std::nullopt;
    return parsed;
}

// The access token of a successful login.
std::string access_token_of(unit_test::TestContext& test_context, network::Endpoint::port_type port,
                            const std::string& user, const std::string& password, const std::string& app_id = "notes")
{
    Response r = login(port, user, password, app_id);
    CHECK_EQUAL(r.status, 200);
    return r.status == 200 ? nlohmann::json::parse(r.body)["access_token"].get<std::string>() : std::string();
}

const std::uint_least32_t g_read_write_bits = Privilege::Download | Privilege::Upload;
const std::uint_least32_t g_read_bits = 0 | Privilege::Download;

// Syncs a new local Realm with the Realm at `path` on a new sync server,
// using `token`: downloads it, or with `write`, writes to it and uploads.
// Returns the error the client got, if any.
std::optional<ErrorCodes::Error> sync_with_server(unit_test::TestContext& test_context, const std::string& token,
                                                  const std::string& path, bool write)
{
    TEST_DIR(server_dir);
    fixtures::ClientServerFixture fixture(server_dir, test_context);
    std::mutex mutex;
    std::optional<ErrorCodes::Error> error;
    fixture.set_client_side_error_handler([&](Status status, bool) {
        {
            std::lock_guard lock(mutex);
            if (!error)
                error = status.code();
        }
        fixture.get_client().shutdown();
    });
    fixture.start();

    SHARED_GROUP_TEST_PATH(db_path);
    auto db = DB::create(make_client_replication(), db_path);
    auto session = fixture.make_bound_session(db, path, token);
    if (write) {
        WriteTransaction wt(db);
        wt.get_group().add_table_with_primary_key("class_foo", type_Int, "id");
        wt.commit();
        session.wait_for_upload_complete_or_client_stopped();
    }
    else {
        session.wait_for_download_complete_or_client_stopped();
    }
    std::lock_guard lock(mutex);
    return error;
}

} // unnamed namespace


TEST(TokenIssuer_PasswordHash)
{
    std::string hash = hash_password("s3cret password", g_fast);
    CHECK(hash.rfind("scrypt$10$8$1$", 0) == 0);
    CHECK(hash.find("s3cret") == std::string::npos);
    CHECK(verify_password("s3cret password", hash));
    CHECK_NOT(verify_password("s3cret passwore", hash));
    CHECK_NOT(verify_password("", hash));

    // Salted: the same password gives different hashes
    CHECK_NOT_EQUAL(hash, hash_password("s3cret password", g_fast));

    // Malformed or tampered hashes never match
    CHECK_NOT(verify_password("x", ""));
    CHECK_NOT(verify_password("x", "plain$x"));
    CHECK_NOT(verify_password("x", "scrypt$10$8$1$$"));
    auto parts = hash.substr(std::string("scrypt$10$8$1$").size());
    CHECK_NOT(verify_password("s3cret password", "scrypt$30$8$1$" + parts)); // N too large
    CHECK_NOT(verify_password("s3cret password", "scrypt$10$0$1$" + parts)); // r == 0
    CHECK_NOT(verify_password("s3cret password", "scrypt$11$8$1$" + parts)); // other N

    CHECK_THROW(hash_password("x", ScryptParams{1000, 8, 1}), InvalidInput); // N not a power of two
    CHECK_THROW(hash_password(std::string(2000, 'x'), g_fast), InvalidInput);
}


TEST(TokenIssuer_Validation)
{
    CHECK(is_valid_username("alice"));
    CHECK(is_valid_username("a.b_c-1"));
    CHECK_NOT(is_valid_username(""));
    CHECK_NOT(is_valid_username(std::string(65, 'a')));
    CHECK_NOT(is_valid_username("al ice"));
    CHECK_NOT(is_valid_username("alice\n"));
    CHECK_NOT(is_valid_username("al\"ice"));
    // A user's private Realm is the partition users/<username>
    CHECK_NOT(is_valid_username(".alice"));
    CHECK_NOT(is_valid_username("alice.realm"));
    CHECK_NOT(is_valid_username("alice/bob"));

    CHECK(is_valid_app_path("/a"));
    CHECK(is_valid_app_path("/shared.v2"));
    CHECK(is_valid_app_path("/" + std::string(64, 'a')));
    CHECK_NOT(is_valid_app_path("/" + std::string(65, 'a')));
    CHECK_NOT(is_valid_app_path(""));
    CHECK_NOT(is_valid_app_path("/"));
    CHECK_NOT(is_valid_app_path("shared"));
    // The Realms below an app's path are its partitions, so an app's path is
    // never below another app's
    CHECK_NOT(is_valid_app_path("/users/alice"));
    CHECK_NOT(is_valid_app_path("/users/"));
    CHECK_NOT(is_valid_app_path("/.."));
    CHECK_NOT(is_valid_app_path("/a b"));
    CHECK_NOT(is_valid_app_path("/.hidden"));
    CHECK_NOT(is_valid_app_path("/notes.realm"));

    CHECK(is_valid_app_id("notes"));
    CHECK(is_valid_app_id("my-app.v2_1"));
    CHECK(is_valid_app_id(std::string(64, 'a')));
    CHECK_NOT(is_valid_app_id(""));
    CHECK_NOT(is_valid_app_id(std::string(65, 'a')));
    CHECK_NOT(is_valid_app_id("my app"));
    CHECK_NOT(is_valid_app_id("a/b"));
    CHECK_NOT(is_valid_app_id(".notes"));
    CHECK_NOT(is_valid_app_id("notes.realm.state"));
    CHECK_NOT(is_valid_app_id("notes.realm"));
    CHECK_NOT(is_valid_app_id("notes.realm.lock"));
    CHECK_NOT(is_valid_app_id(g_all_apps));

    CHECK(is_valid_access({"download"}));
    CHECK(is_valid_access({"download", "upload"}));
    CHECK_NOT(is_valid_access({}));
    CHECK_NOT(is_valid_access({"manage"}));
    CHECK_NOT(is_valid_access({"download", "download"}));

    // A Realm granted on its own may be refused
    CHECK(is_valid_realm_access({}));
    CHECK(is_valid_realm_access({"download"}));
    CHECK(is_valid_realm_access({"upload", "download"}));
    CHECK_NOT(is_valid_realm_access({"manage"}));
    CHECK_NOT(is_valid_realm_access({""}));

    CHECK_NOT(is_acceptable_new_password("short"));
    CHECK(is_acceptable_new_password("long enough"));
}


TEST(TokenIssuer_UserStore)
{
    TEST_DIR(dir);
    std::string file = util::File::resolve("users.json", dir);

    // Missing file gives an empty store
    CHECK(UserStore::load(file).users().empty());

    UserStore store = make_store();
    CHECK_THROW(store.set_password("bad name", "long enough", g_fast), InvalidInput);
    CHECK_THROW(store.set_password("carol", "short", g_fast), InvalidInput);
    CHECK_THROW(store.grant("carol", "notes", {"download"}), InvalidInput); // no such user
    CHECK_THROW(store.grant("alice", "my app", {"download"}), InvalidInput);
    CHECK_THROW(store.grant("alice", "diary", {"manage"}), InvalidInput);
    CHECK_THROW(store.revoke("carol", "notes"), InvalidInput);
    CHECK_THROW(store.map_app("my app", "/x"), InvalidInput);
    CHECK_THROW(store.map_app("notes", "/../x"), InvalidInput);
    CHECK_THROW(store.map_app("diary", "/notes/diary"), InvalidInput); // a partition of notes
    store.grant("alice", "diary", {"download"});
    store.map_app("diary", "/shared");
    store.save(file);

    // Only hashes are stored
    std::string text = read_file(file);
    CHECK(text.find("correct horse") == std::string::npos);
    CHECK(text.find("battery staple") == std::string::npos);
#ifndef _WIN32
    struct stat st;
    CHECK_EQUAL(::stat(file.c_str(), &st), 0);
    CHECK_EQUAL(st.st_mode & 0777, 0600);
#endif

    UserStore loaded = UserStore::load(file);
    CHECK_EQUAL(loaded.users().size(), 3);
    const UserRecord* alice = loaded.find("alice");
    CHECK(alice && verify_password("correct horse", alice->password_hash));
    CHECK(alice && alice->apps.size() == 2);
    CHECK(alice && alice->access_to("notes") && *alice->access_to("notes") == g_read_write);
    CHECK(alice && alice->access_to("diary") && *alice->access_to("diary") == std::vector<std::string>{"download"});
    CHECK(alice && !alice->access_to("other"));
    CHECK_EQUAL(loaded.app_path("notes"), "/notes");
    CHECK_EQUAL(loaded.app_path("diary"), "/shared");

    // A grant for all apps applies where there is no grant of the app's own
    loaded.grant("bob", g_all_apps, g_read_write);
    const UserRecord* bob = loaded.find("bob");
    CHECK(bob->access_to("anything") && *bob->access_to("anything") == g_read_write);
    CHECK(*bob->access_to("notes") == std::vector<std::string>{"download"});
    CHECK(loaded.revoke("bob", g_all_apps));
    CHECK_NOT(bob->access_to("anything"));

    // A new password keeps the grants
    loaded.set_password("alice", "new password", g_fast);
    CHECK(alice->access_to("notes") && verify_password("new password", alice->password_hash));

    CHECK(loaded.revoke("alice", "diary"));
    CHECK_NOT(loaded.revoke("alice", "diary"));
    CHECK_NOT(alice->access_to("diary"));
    CHECK(loaded.unmap_app("diary"));
    CHECK_NOT(loaded.unmap_app("diary"));
    CHECK_EQUAL(loaded.app_path("diary"), "/diary");

    CHECK(loaded.remove_user("bob"));
    CHECK_NOT(loaded.remove_user("bob"));
    loaded.save(file);
    CHECK_EQUAL(UserStore::load(file).users().size(), 2);
    CHECK(UserStore::load(file).app_paths().empty());

    // An unknown field is refused, so that a mistyped one does not silently take away a grant
    {
        std::ofstream out(file, std::ios::trunc);
        out << "{\"version\": 1, \"users\": {\"alice\": {\"password\": \"" << alice->password_hash
            << "\", \"app\": {\"notes\": [\"download\"]}}}}";
    }
    CHECK_THROW(UserStore::load(file), InvalidInput);
    // Malformed files and other versions are rejected
    for (const char* content :
         {"not json", "{\"version\": 3, \"users\": {}}", "{\"version\": 1, \"users\": {\"x y\": {}}}",
          "{\"version\": 1, \"users\": {}, \"apps\": {\"notes\": {\"path\": \"x\"}}}",
          "{\"version\": 1, \"users\": {}, \"apps\": {\"notes\": {\"path\": \"/a/b\"}}}",
          "{\"version\": 1, \"users\": {\"alice\": {\"password\": \"x\", \"apps\": "
          "{\"my app\": [\"download\"]}}}}"}) {
        {
            std::ofstream out(file, std::ios::trunc);
            out << content;
        }
        CHECK_THROW(UserStore::load(file), InvalidInput);
    }
}


// A user's name names their private Realm's file, and on a case-insensitive
// filesystem "Alice" and "alice" are the same file.
TEST(TokenIssuer_UsernamesDifferingOnlyByCase)
{
    TEST_DIR(dir);
    std::string file = util::File::resolve("users.json", dir);
    const std::vector<std::string> none;

    // No new user may differ from another only by case
    UserStore store = make_store();
    CHECK_THROW(store.set_password("Alice", "long enough", g_fast), InvalidInput);
    CHECK_THROW(store.set_password("ALICE", "long enough", g_fast), InvalidInput);
    CHECK_NOT(store.find("Alice"));
    CHECK_NOT(store.find_case_twin("alice"));
    // but the user may change their password
    store.set_password("alice", "new password", g_fast);
    CHECK(verify_password("new password", store.find("alice")->password_hash));

    // A file written by hand may have such users. It is still loaded, so that
    // one of them can be removed, but neither gets a private Realm.
    store.save(file);
    {
        nlohmann::json doc;
        std::ifstream(file) >> doc;
        doc["users"]["Alice"] = doc["users"]["alice"];
        std::ofstream(file, std::ios::trunc) << doc.dump();
    }
    UserStore loaded = UserStore::load(file);
    CHECK(loaded.find_case_twin("alice") && *loaded.find_case_twin("alice") == "Alice");
    CHECK(loaded.find_case_twin("Alice") && *loaded.find_case_twin("Alice") == "alice");
    CHECK_NOT(loaded.find_case_twin("bob"));
    for (std::string_view name : {"alice", "Alice"}) {
        auto scope = loaded.scope_for(name, "notes");
        CHECK(scope && scope->access == g_read_write);
        CHECK((scope && scope->realms == UserRecord::Grants{{"/notes/users", none}}));
    }
    CHECK(loaded.remove_user("Alice"));
    auto alice = loaded.scope_for("alice", "notes");
    CHECK(
        (alice && alice->realms == UserRecord::Grants{{"/notes/users", none}, {"/notes/users/alice", g_read_write}}));
}


// The sync server takes Realm paths that differ only by case for the same
// Realm, so app ids, and the partitions of a user's grants for an app, may not
// differ only by case either, and the paths of a token are in lower case.
TEST(TokenIssuer_AppsAndPartitionsDifferingOnlyByCase)
{
    TEST_DIR(dir);
    std::string file = util::File::resolve("users.json", dir);
    const std::vector<std::string> none, read{"download"};

    // make_store() granted "notes" to alice and bob, and every app to root
    UserStore store = make_store();
    CHECK(store.find_app_case_twin("Notes") && *store.find_app_case_twin("Notes") == "notes");
    CHECK_NOT(store.find_app_case_twin("notes"));
    CHECK_NOT(store.find_app_case_twin("diary"));
    CHECK_THROW(store.grant("bob", "Notes", read), InvalidInput);
    CHECK_THROW(store.grant_realm("bob", "NOTES", "board", read), InvalidInput);
    CHECK_THROW(store.map_app("Notes", "/shared"), InvalidInput);
    CHECK_NOT(store.find("bob")->access_to("Notes"));
    // and no one may log in to it, as it would have the Realms of "notes"
    CHECK(store.scope_for("root", "diary"));
    CHECK_NOT(store.scope_for("root", "Notes"));
    // A mapped path is kept in lower case
    store.map_app("diary", "/Shared");
    CHECK_EQUAL(store.app_path("diary"), "/shared");

    // A partition that differs only by case from another of the user's grants
    // for the app is refused, but the same partition replaces the grant
    store.grant_realm("bob", "notes", "teams/red", read);
    CHECK_THROW(store.grant_realm("bob", "notes", "Teams/Red", none), InvalidInput);
    store.grant_realm("bob", "notes", "teams/red", g_read_write);
    // A grant for every app may differ by case, and the app's own grant takes
    // precedence over it, as the paths in the token are in lower case
    store.grant_realm("bob", g_all_apps, "Teams/Red", none);
    auto bob = store.scope_for("bob", "notes");
    CHECK((bob && bob->realms == UserRecord::Grants{{"/notes/teams/red", g_read_write},
                                                    {"/notes/users", none},
                                                    {"/notes/users/bob", read}}));
    // Names in mixed case give paths in lower case
    store.set_password("Erin", "erin's password", g_fast);
    store.grant("Erin", "MyApp", read);
    store.grant_realm("Erin", "MyApp", "Board", none);
    auto erin = store.scope_for("Erin", "MyApp");
    CHECK(erin && erin->path == "/myapp");
    CHECK((erin && erin->realms == UserRecord::Grants{
                                       {"/myapp/board", none}, {"/myapp/users", none}, {"/myapp/users/erin", read}}));

    // A users file written by hand may have such grants and apps. It is still
    // loaded, so that they can be revoked, but the Realm with two grants is
    // refused,
    store.save(file);
    auto edit_file = [&](auto&& change) {
        nlohmann::json doc;
        std::ifstream(file) >> doc;
        change(doc);
        std::ofstream(file, std::ios::trunc) << doc.dump();
    };
    edit_file([](nlohmann::json& doc) {
        doc["users"]["bob"]["realms"]["notes"]["Teams/Red"] = {"download", "upload"};
    });
    {
        UserStore loaded = UserStore::load(file);
        auto bob = loaded.scope_for("bob", "notes");
        CHECK(bob && bob->realms.at("/notes/teams/red") == none);
        CHECK(loaded.revoke_realm("bob", "notes", "Teams/Red"));
        bob = loaded.scope_for("bob", "notes");
        CHECK(bob && bob->realms.at("/notes/teams/red") == g_read_write);
    }
    // and no one may log in to apps whose ids differ only by case
    edit_file([](nlohmann::json& doc) {
        doc["users"]["alice"]["apps"]["NOTES"] = {"download"};
    });
    {
        UserStore loaded = UserStore::load(file);
        CHECK_NOT(loaded.scope_for("alice", "notes"));
        CHECK_NOT(loaded.scope_for("alice", "NOTES"));
        CHECK_NOT(loaded.scope_for("bob", "notes"));
        CHECK(loaded.revoke("alice", "NOTES"));
        CHECK(loaded.scope_for("alice", "notes"));
        CHECK(loaded.scope_for("bob", "notes"));
    }
}


TEST(TokenIssuer_IssuedTokenIsAcceptedBySyncServerVerifier)
{
    UserStore store = make_store();
    PKey key = PKey::load_private(get_test_resource_path() + "test.pem");
    auto now = std::chrono::system_clock::now();
    std::string token =
        issue_token(key, "alice", "notes", TokenScope{"/notes", g_read_write, {}}, now, std::chrono::minutes(5));

    auto parsed = verify(token);
    CHECK(parsed);
    if (!parsed)
        return;
    CHECK_EQUAL(parsed->identity, "alice");
    CHECK(parsed->token_use == std::optional<std::string>("access"));
    CHECK(parsed->path == std::optional<std::string>("/notes"));
    CHECK_EQUAL(parsed->access, std::uint_least32_t(Privilege::Download) | std::uint_least32_t(Privilege::Upload));
    CHECK(parsed->realms.empty());
    CHECK_NOT(parsed->expired(now));
    CHECK(parsed->expired(now + std::chrono::minutes(6)));

    // The rules of the scope are the token's `realms` claim
    TokenScope scope{"/notes", {}, {{"/notes/teams/red", {"download"}}, {"/notes/board", {}}}};
    auto with_realms = verify(issue_token(key, "bob", "notes", scope, now, std::chrono::minutes(5)));
    CHECK(with_realms && with_realms->access == 0);
    CHECK((with_realms && with_realms->realms ==
                              decltype(with_realms->realms){{"/notes/board", 0}, {"/notes/teams/red", g_read_bits}}));

    // Signed with a different key: rejected
    AccessControl other(PKey::load_public(get_test_resource_path() + "test_pubkey2.pem"));
    AccessToken::ParseError error;
    CHECK_NOT(other.verify_access_token(token, &error));
}


TEST(TokenIssuer_Service)
{
    auto config = make_config(test_context);
    config.max_failed_logins = 3;
    TestTokenService service(make_store(), std::move(config));
    auto port = service.port();

    // Correct credentials
    {
        Response r = login(port, "alice", "correct horse");
        CHECK_EQUAL(r.status, 200);
        auto body = nlohmann::json::parse(r.body);
        CHECK_EQUAL(body["token_type"].get<std::string>(), "Bearer");
        CHECK_EQUAL(body["user_id"].get<std::string>(), "alice");
        CHECK(body["refresh_token"].is_string());
        auto parsed = verify(body["access_token"].get<std::string>());
        CHECK(parsed && parsed->identity == "alice");
        CHECK(parsed && parsed->path == std::optional<std::string>("/notes"));
    }
    // Wrong password and unknown user look the same
    {
        Response wrong = login(port, "alice", "wrong");
        Response unknown = login(port, "mallory", "wrong");
        CHECK_EQUAL(wrong.status, 401);
        CHECK_EQUAL(unknown.status, 401);
        CHECK_EQUAL(wrong.body, unknown.body);
        // App maps error_code to one of Realm's ErrorCodes
        CHECK_EQUAL(error_code_of(wrong), "InvalidPassword");
    }
    // Malformed requests
    CHECK_EQUAL(post_json(port, "not json").status, 400);
    CHECK_EQUAL(post_json(port, "{\"username\": \"alice\"}").status, 400);
    CHECK_EQUAL(post_json(port, "{\"username\": 1, \"password\": \"x\", \"app_id\": \"notes\"}").status, 400);
    CHECK_EQUAL(post_json(port, "{\"username\": \"alice\", \"password\": \"correct horse\"}").status, 400);
    CHECK_EQUAL(login(port, "bad name", "x").status, 400);
    CHECK_EQUAL(login(port, "alice", "correct horse", "my app").status, 400);
    CHECK_EQUAL(login(port, "alice", "correct horse", "*").status, 400);
    CHECK_EQUAL(post_json(port, "{}", "/other").status, 404);
    CHECK_EQUAL(send_raw(port, "GET /token HTTP/1.1\r\nHost: localhost\r\n\r\n").status, 405);
    CHECK_EQUAL(send_raw(port, "GET /session HTTP/1.1\r\nHost: localhost\r\n\r\n").status, 405);
    // A chunk larger than the parser's buffer is refused, not written past it
    CHECK_EQUAL(send_raw(port, "POST /token HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\n"
                               "Transfer-Encoding: chunked\r\n\r\nFFFFF\r\n" +
                                   std::string(100, 'x'))
                    .status,
                400);

    // Lockout: after 3 failures, even the right password fails
    login(port, "bob", "wrong 1");
    login(port, "bob", "wrong 2");
    login(port, "bob", "wrong 3");
    CHECK_EQUAL(login(port, "bob", "battery staple").status, 401);
    // Other users are not affected
    CHECK_EQUAL(login(port, "alice", "correct horse").status, 200);
}


// Users log in to the apps they have been granted, and get tokens for the
// app's Realms.
TEST(TokenIssuer_Apps)
{
    UserStore store = make_store();
    store.grant("alice", "diary", {"download"});
    store.map_app("diary", "/shared");
    TestTokenService service(std::move(store), make_config(test_context));
    auto port = service.port();

    auto token_for = [&](const std::string& user, const std::string& password, const std::string& app_id) {
        Response r = login(port, user, password, app_id);
        CHECK_EQUAL(r.status, 200);
        return r.status == 200 ? verify(nlohmann::json::parse(r.body)["access_token"].get<std::string>())
                               : std::nullopt;
    };
    const auto read_write = std::uint_least32_t(Privilege::Download) | std::uint_least32_t(Privilege::Upload);

    // An app's Realms are below /<app id>, or below where the app is mapped to
    auto notes = token_for("alice", "correct horse", "notes");
    CHECK(notes && notes->path == std::optional<std::string>("/notes") && notes->access == read_write);
    auto diary = token_for("alice", "correct horse", "diary");
    CHECK(diary && diary->path == std::optional<std::string>("/shared") &&
          diary->access == std::uint_least32_t(Privilege::Download));

    // An app that has not been granted is refused with its own error, which
    // App reports as UserAppDomainMismatch
    Response refused = login(port, "bob", "battery staple", "diary");
    CHECK_EQUAL(refused.status, 403);
    CHECK_EQUAL(error_code_of(refused), "UserAppDomainMismatch");
    // but only to someone who knows the password
    CHECK_EQUAL(login(port, "bob", "wrong", "diary").status, 401);
    CHECK_EQUAL(login(port, "mallory", "wrong", "diary").status, 401);

    // A user granted all apps may log in to any app, and gets a token for its
    // Realms only
    auto any = token_for("root", "root password", "anything");
    CHECK(any && any->path == std::optional<std::string>("/anything") && any->access == read_write);
    auto mapped = token_for("root", "root password", "diary");
    CHECK(mapped && mapped->path == std::optional<std::string>("/shared"));
}


TEST(TokenIssuer_LockoutExpires)
{
    struct TestClock : sync::Clock {
        std::atomic<std::int64_t> seconds{2000000000};
        time_point now() const noexcept override
        {
            return time_point{std::chrono::seconds{seconds.load()}};
        }
    } clock;
    auto config = make_config(test_context);
    config.max_failed_logins = 2;
    config.lockout_duration = std::chrono::seconds(60);
    config.clock = &clock;
    TestTokenService service(make_store(), std::move(config));
    auto port = service.port();

    login(port, "bob", "wrong 1");
    login(port, "bob", "wrong 2");
    CHECK_EQUAL(login(port, "bob", "battery staple").status, 401);
    clock.seconds += 61;
    CHECK_EQUAL(login(port, "bob", "battery staple").status, 200);
}


TEST(TokenIssuer_RefusesPlainHttpOnPublicAddress)
{
    auto config = make_config(test_context);
    config.listen_address = "0.0.0.0";
    TokenService service(make_store(), PKey::load_private(get_test_resource_path() + "test.pem"), std::move(config));
    CHECK_THROW(service.start(), InvalidInput);
}


TEST(TokenIssuer_RequiresPrivateKey)
{
    CHECK_THROW(TokenService(make_store(), PKey::load_public(get_test_resource_path() + "test_pubkey.pem"),
                             make_config(test_context)),
                InvalidInput);
}


// Log in at the token service, then use the token to sync with a sync server
// that has the matching public key.
TEST(TokenIssuer_EndToEndWithSyncServer)
{
    TestTokenService token_service(make_store(), make_config(test_context));

    TEST_DIR(server_dir);
    fixtures::ClientServerFixture fixture(server_dir, test_context);
    std::atomic<bool> permission_denied{false};
    fixture.set_client_side_error_handler([&](Status status, bool) {
        if (status == ErrorCodes::SyncPermissionDenied)
            permission_denied = true;
        fixture.get_client().shutdown();
    });
    fixture.start();

    Response r = login(token_service.port(), "alice", "correct horse");
    CHECK_EQUAL(r.status, 200);
    std::string token = nlohmann::json::parse(r.body)["access_token"].get<std::string>();

    // alice can write to the Realm of the app she logged in to
    {
        SHARED_GROUP_TEST_PATH(db_path);
        auto db = DB::create(make_client_replication(), db_path);
        auto session = fixture.make_bound_session(db, "/notes", token);
        WriteTransaction wt(db);
        wt.get_group().add_table_with_primary_key("class_foo", type_Int, "id");
        wt.commit();
        CHECK(session.wait_for_upload_complete_or_client_stopped());
        CHECK_NOT(permission_denied);
    }
    // but not open another app's Realm with that token
    {
        SHARED_GROUP_TEST_PATH(db_path);
        auto db = DB::create(make_client_replication(), db_path);
        auto session = fixture.make_bound_session(db, "/diary", token);
        session.wait_for_download_complete_or_client_stopped();
        CHECK(permission_denied);
    }
}


TEST(TokenIssuer_RefreshToken)
{
    UserStore store = make_store();
    const UserRecord& alice = *store.find("alice");
    PKey key = PKey::load_private(get_test_resource_path() + "test.pem");
    auto now = std::chrono::system_clock::now();
    std::string token = issue_refresh_token(key, "alice", "notes", alice, now, std::chrono::hours(1));

    auto claims = verify_refresh_token(key, token, now);
    CHECK(claims);
    if (!claims)
        return;
    CHECK_EQUAL(claims->username, "alice");
    CHECK_EQUAL(claims->app_id, "notes");
    CHECK_EQUAL(claims->credential, credential_fingerprint(alice));
    CHECK_NOT(claims->id.empty());

    // Every refresh token has its own id
    auto other =
        verify_refresh_token(key, issue_refresh_token(key, "alice", "notes", alice, now, std::chrono::hours(1)), now);
    CHECK(other && other->id != claims->id);

    // Expired
    CHECK_NOT(verify_refresh_token(key, token, now + std::chrono::hours(2)));
    // Signed with another key
    PKey other_key = PKey::load_public(get_test_resource_path() + "test_pubkey2.pem");
    CHECK_NOT(verify_refresh_token(other_key, token, now));
    // Payload swapped for another user's
    std::string bobs = issue_refresh_token(key, "bob", "notes", *store.find("bob"), now, std::chrono::hours(1));
    auto payload_of = [](const std::string& t) {
        auto a = t.find('.');
        return t.substr(a, t.find('.', a + 1) - a);
    };
    std::string tampered = token;
    tampered.replace(tampered.find(payload_of(token)), payload_of(token).size(), payload_of(bobs));
    CHECK_NOT(verify_refresh_token(key, tampered, now));
    // An access token is not a refresh token
    CHECK_NOT(verify_refresh_token(
        key, issue_token(key, "alice", "notes", TokenScope{"/notes", g_read_write, {}}, now, std::chrono::hours(1)),
        now));
    // Garbage
    CHECK_NOT(verify_refresh_token(key, "", now));
    CHECK_NOT(verify_refresh_token(key, "a.b.c", now));
    CHECK_NOT(verify_refresh_token(key, token + "x", now));

    // The sync server does not accept it as an access token: it parses, but
    // is marked as a refresh token (the server refuses those).
    auto parsed = verify(token);
    CHECK(parsed && parsed->token_use == std::optional<std::string>("refresh"));
    CHECK(parsed && parsed->access == 0);

    // Setting the password again, even to the same one, changes the fingerprint
    std::string before = credential_fingerprint(alice);
    store.set_password("alice", "correct horse", g_fast);
    CHECK_NOT_EQUAL(credential_fingerprint(*store.find("alice")), before);
}


TEST(TokenIssuer_SyncRouteFromUrl)
{
    CHECK_EQUAL(sync_route_from_url("wss://sync.example.com"), "wss://sync.example.com/realm-sync");
    CHECK_EQUAL(sync_route_from_url("ws://127.0.0.1:7800"), "ws://127.0.0.1:7800/realm-sync");
    CHECK_EQUAL(sync_route_from_url("wss://example.com/proxy/realm-sync"), "wss://example.com/proxy/realm-sync");
    CHECK_THROW(sync_route_from_url("https://example.com"), InvalidInput);
    CHECK_THROW(sync_route_from_url("wss://"), InvalidInput);
    CHECK_THROW(sync_route_from_url("wss:///realm-sync"), InvalidInput);
    CHECK_THROW(sync_route_from_url("wss://exa mple.com"), InvalidInput);
    CHECK_THROW(sync_route_from_url("wss://example.com/\"x"), InvalidInput);
}


TEST(TokenIssuer_Location)
{
    {
        TestTokenService service(make_store(), make_config(test_context));
        CHECK_EQUAL(send_raw(service.port(), "GET /location HTTP/1.1\r\nHost: localhost\r\n\r\n").status, 404);
    }
    auto config = make_config(test_context);
    config.sync_route = "wss://sync.example.com/realm-sync";
    TestTokenService service(make_store(), std::move(config));
    Response r = send_raw(service.port(), "GET /location HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK_EQUAL(r.status, 200);
    CHECK_EQUAL(nlohmann::json::parse(r.body)["sync_route"].get<std::string>(), "wss://sync.example.com/realm-sync");
    CHECK_EQUAL(post_json(service.port(), "{}", "/location").status, 405);
}


TEST(TokenIssuer_RefreshAndRevoke)
{
    TEST_DIR(dir);
    auto config = make_config(test_context);
    config.revocation_file = util::File::resolve("revoked.json", dir);
    // The same users across restarts: make_store() would hash the passwords
    // again, which counts as a password change.
    UserStore store = make_store();
    std::string kept, revoked;
    {
        TestTokenService service(store, config);
        auto port = service.port();
        kept = login_for_refresh_token(port, "alice", "correct horse");
        revoked = login_for_refresh_token(port, "alice", "correct horse");
        CHECK_NOT(kept.empty());

        // A refresh token gives a new access token
        Response r = session_request(port, "POST", kept);
        CHECK_EQUAL(r.status, 200);
        auto body = nlohmann::json::parse(r.body);
        CHECK_NOT(body.contains("refresh_token"));
        auto parsed = verify(body["access_token"].get<std::string>());
        CHECK(parsed && parsed->identity == "alice" && parsed->token_use == std::optional<std::string>("access"));
        CHECK(parsed && parsed->path == std::optional<std::string>("/notes"));

        // Missing, malformed and access tokens are refused
        CHECK_EQUAL(send_raw(port, "POST /session HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n").status,
                    401);
        Response nonsense = session_request(port, "POST", "nonsense");
        CHECK_EQUAL(nonsense.status, 401);
        CHECK_EQUAL(error_code_of(nonsense), "InvalidSession");
        CHECK_EQUAL(session_request(port, "POST", body["access_token"].get<std::string>()).status, 401);
        Response revoke_nonsense = session_request(port, "DELETE", "nonsense");
        CHECK_EQUAL(revoke_nonsense.status, 401);
        CHECK_EQUAL(error_code_of(revoke_nonsense), "InvalidSession");

        // Revoking one refresh token leaves the others working
        CHECK_EQUAL(session_request(port, "POST", revoked).status, 200);
        CHECK_EQUAL(session_request(port, "DELETE", revoked).status, 204);
        CHECK_EQUAL(session_request(port, "POST", revoked).status, 401);
        CHECK_EQUAL(session_request(port, "DELETE", revoked).status, 204); // idempotent
        CHECK_EQUAL(session_request(port, "POST", kept).status, 200);
    }
    // Revocations survive a restart
    std::string text = read_file(config.revocation_file);
    CHECK(text.find(kept) == std::string::npos);
    {
        TestTokenService service(store, config);
        CHECK_EQUAL(session_request(service.port(), "POST", revoked).status, 401);
        CHECK_EQUAL(session_request(service.port(), "POST", kept).status, 200);
    }
    // A damaged revocation file stops the service from starting, rather than
    // making revoked tokens valid again
    {
        std::ofstream out(config.revocation_file, std::ios::trunc);
        out << "not json";
    }
    CHECK_THROW(TokenService(store, PKey::load_private(get_test_resource_path() + "test.pem"), config), InvalidInput);
}


TEST(TokenIssuer_RefreshTokenExpires)
{
    struct TestClock : sync::Clock {
        std::atomic<std::int64_t> seconds{2000000000};
        time_point now() const noexcept override
        {
            return time_point{std::chrono::seconds{seconds.load()}};
        }
    } clock;
    auto config = make_config(test_context);
    config.refresh_token_ttl = std::chrono::hours(1);
    config.clock = &clock;
    TestTokenService service(make_store(), std::move(config));
    std::string token = login_for_refresh_token(service.port(), "alice", "correct horse");
    clock.seconds += 3599;
    CHECK_EQUAL(session_request(service.port(), "POST", token).status, 200);
    clock.seconds += 2;
    CHECK_EQUAL(session_request(service.port(), "POST", token).status, 401);
}


// The service picks up changes to the users file while it runs.
TEST(TokenIssuer_ReloadsUsers)
{
    TEST_DIR(dir);
    std::string file = util::File::resolve("users.json", dir);
    UserStore store = make_store();
    store.save(file);
    auto config = make_config(test_context);
    config.users_file = file;
    TestTokenService service(UserStore::load(file), std::move(config));
    auto port = service.port();

    std::string alice = login_for_refresh_token(port, "alice", "correct horse");
    std::string bob = login_for_refresh_token(port, "bob", "battery staple");
    CHECK_NOT(alice.empty());
    CHECK_NOT(bob.empty());

    // A new user can log in
    store.set_password("carol", "carol's password", g_fast);
    store.grant("carol", "notes", {"download"});
    store.save(file);
    CHECK_EQUAL(login(port, "carol", "carol's password").status, 200);

    // A refresh gives a token for the app's Realms where they are now
    store.map_app("notes", "/shared");
    store.save(file);
    {
        Response r = session_request(port, "POST", alice);
        CHECK_EQUAL(r.status, 200);
        auto parsed = verify(nlohmann::json::parse(r.body)["access_token"].get<std::string>());
        CHECK(parsed && parsed->path == std::optional<std::string>("/shared"));
    }

    // Taking away the app makes the refresh fail with UserAppDomainMismatch,
    // which logs the user out of App; granting it again makes it work again
    store.revoke("alice", "notes");
    store.save(file);
    Response refused = session_request(port, "POST", alice);
    CHECK_EQUAL(refused.status, 403);
    CHECK_EQUAL(error_code_of(refused), "UserAppDomainMismatch");
    CHECK_EQUAL(login(port, "alice", "correct horse").status, 403);
    // A Realm of the app is enough, and the new token has the access to it only
    store.grant_realm("alice", "notes", "teams/red", {"download"});
    store.save(file);
    {
        Response r = session_request(port, "POST", alice);
        CHECK_EQUAL(r.status, 200);
        auto parsed = verify(nlohmann::json::parse(r.body)["access_token"].get<std::string>());
        CHECK(parsed && parsed->access == 0);
        CHECK((parsed && parsed->realms == decltype(parsed->realms){{"/shared/teams/red", g_read_bits}}));
    }
    store.revoke_realm("alice", "notes", "teams/red");
    store.grant("alice", "notes", g_read_write);
    store.save(file);
    CHECK_EQUAL(session_request(port, "POST", alice).status, 200);

    // A removed user can neither log in nor refresh
    store.remove_user("bob");
    store.save(file);
    CHECK_EQUAL(login(port, "bob", "battery staple").status, 401);
    CHECK_EQUAL(session_request(port, "POST", bob).status, 401);

    // A new password invalidates the user's refresh tokens
    CHECK_EQUAL(session_request(port, "POST", alice).status, 200);
    store.set_password("alice", "new password", g_fast);
    store.save(file);
    CHECK_EQUAL(session_request(port, "POST", alice).status, 401);
    CHECK_EQUAL(login(port, "alice", "correct horse").status, 401);
    CHECK_EQUAL(login(port, "alice", "new password").status, 200);

    // A broken file is ignored, and the previous users stay
    {
        std::ofstream out(file, std::ios::trunc);
        out << "not json";
    }
    CHECK_EQUAL(login(port, "alice", "new password").status, 200);
}


// The sync server refuses a refresh token presented as an access token.
TEST(TokenIssuer_SyncServerRefusesRefreshToken)
{
    TestTokenService token_service(make_store(), make_config(test_context));
    std::string refresh_token = login_for_refresh_token(token_service.port(), "alice", "correct horse");
    CHECK_NOT(refresh_token.empty());

    TEST_DIR(server_dir);
    fixtures::ClientServerFixture fixture(server_dir, test_context);
    std::atomic<bool> auth_error{false};
    fixture.set_client_side_error_handler([&](Status status, bool) {
        if (status == ErrorCodes::AuthError)
            auth_error = true;
        fixture.get_client().shutdown();
    });
    fixture.start();

    SHARED_GROUP_TEST_PATH(db_path);
    auto db = DB::create(make_client_replication(), db_path);
    auto session = fixture.make_bound_session(db, "/notes", refresh_token);
    session.wait_for_download_complete_or_client_stopped();
    CHECK(auth_error);
}


// Grants of particular Realms, and what tokens are good for.
TEST(TokenIssuer_RealmGrants)
{
    TEST_DIR(dir);
    std::string file = util::File::resolve("users.json", dir);
    const std::vector<std::string> none, read{"download"};

    UserStore store = make_store();
    CHECK_THROW(store.grant_realm("carol", "notes", "teams/red", read), InvalidInput); // no such user
    CHECK_THROW(store.grant_realm("bob", "my app", "teams/red", read), InvalidInput);
    for (const std::string& partition : std::vector<std::string>{
             "", "/teams", "teams/", "teams//red", ".hidden", "teams/../red", "notes.realm", std::string(129, 'x')})
        CHECK_THROW(store.grant_realm("bob", "notes", partition, read), InvalidInput);
    CHECK_THROW(store.grant_realm("bob", "notes", "teams/red", {"manage"}), InvalidInput);
    CHECK(store.find("bob")->realms.empty());

    // bob may write to the red team's Realm, may not see the board, and may
    // read the announcements of every app
    store.grant_realm("bob", "notes", "teams/red", g_read_write);
    store.grant_realm("bob", "notes", "board", none);
    store.grant_realm("bob", g_all_apps, "announcements", read);
    store.grant_realm("bob", g_all_apps, "teams/red", none);
    // carol may only read the red team's Realm
    store.set_password("carol", "carol's password", g_fast);
    store.grant_realm("carol", "notes", "teams/red", read);
    // dave has only been refused a Realm
    store.set_password("dave", "dave's password", g_fast);
    store.grant_realm("dave", "notes", "board", none);
    store.map_app("diary", "/shared");

    // A user granted the app has their private Realm, and no one else's
    auto alice = store.scope_for("alice", "notes");
    CHECK(alice && alice->path == "/notes" && alice->access == g_read_write);
    CHECK(
        (alice && alice->realms == UserRecord::Grants{{"/notes/users", none}, {"/notes/users/alice", g_read_write}}));
    // with the access they have in the app. Their Realm grants come after,
    // those of the app taking precedence over those for every app.
    auto bob = store.scope_for("bob", "notes");
    CHECK(bob && bob->access == read);
    CHECK((bob && bob->realms == UserRecord::Grants{{"/notes/announcements", read},
                                                    {"/notes/board", none},
                                                    {"/notes/teams/red", g_read_write},
                                                    {"/notes/users", none},
                                                    {"/notes/users/bob", read}}));
    // A Realm granted in every app lets the user log in to every app
    auto bob_in_diary = store.scope_for("bob", "diary");
    CHECK(bob_in_diary && bob_in_diary->path == "/shared" && bob_in_diary->access.empty());
    CHECK((bob_in_diary &&
           bob_in_diary->realms == UserRecord::Grants{{"/shared/announcements", read}, {"/shared/teams/red", none}}));
    // A user granted some Realms of an app may log in to it, and has no other access in it
    auto carol = store.scope_for("carol", "notes");
    CHECK((carol && carol->access.empty() && carol->realms == UserRecord::Grants{{"/notes/teams/red", read}}));
    CHECK_NOT(store.scope_for("carol", "diary"));
    // A refused Realm is not a reason to let the user in
    CHECK_NOT(store.scope_for("dave", "notes"));
    CHECK_NOT(store.scope_for("mallory", "notes"));
    // Nor is a Realm granted in every app that the app's own grant refuses,
    // while it still lets the user in to the other apps
    {
        UserStore erin_store = make_store();
        erin_store.set_password("erin", "erin's password", g_fast);
        erin_store.grant_realm("erin", g_all_apps, "teams/red", read);
        erin_store.grant_realm("erin", "notes", "teams/red", none);
        CHECK_NOT(erin_store.scope_for("erin", "notes"));
        auto erin_in_diary = erin_store.scope_for("erin", "diary");
        CHECK((erin_in_diary && erin_in_diary->realms == UserRecord::Grants{{"/diary/teams/red", read}}));
        // and a Realm granted in the app lets the user in, even if the grant
        // for every app refuses it
        erin_store.grant_realm("erin", g_all_apps, "board", none);
        erin_store.grant_realm("erin", "notes", "board", read);
        auto erin = erin_store.scope_for("erin", "notes");
        CHECK((erin && erin->realms == UserRecord::Grants{{"/notes/board", read}, {"/notes/teams/red", none}}));
    }

    // Stored and loaded
    store.save(file);
    CHECK(read_file(file).find("\"version\": 2") != std::string::npos);
    UserStore loaded = UserStore::load(file);
    CHECK(loaded.find("bob") && loaded.find("bob")->realms == store.find("bob")->realms);
    CHECK(loaded.find("dave") && loaded.find("dave")->realms == store.find("dave")->realms);
    CHECK(loaded.find("alice") && loaded.find("alice")->realms.empty());

    // Revoked
    CHECK(loaded.revoke_realm("bob", g_all_apps, "announcements"));
    CHECK_NOT(loaded.revoke_realm("bob", g_all_apps, "announcements"));
    CHECK_NOT(loaded.revoke_realm("bob", "diary", "board"));
    CHECK_THROW(loaded.revoke_realm("mallory", "notes", "board"), InvalidInput);
    CHECK_NOT(loaded.scope_for("bob", "diary"));
    // Taking away the grant of the app keeps those of its Realms
    CHECK(loaded.revoke("bob", "notes"));
    auto bob_now = loaded.scope_for("bob", "notes");
    CHECK(bob_now && bob_now->access.empty());
    CHECK((bob_now &&
           bob_now->realms == UserRecord::Grants{{"/notes/board", none}, {"/notes/teams/red", g_read_write}}));

    // A version 1 file, which has no Realm grants, is still read, but Realm
    // grants need version 2
    const std::string hash = store.find("alice")->password_hash;
    auto write_users = [&](int version, const std::string& realms) {
        std::ofstream out(file, std::ios::trunc);
        out << "{\"version\": " << version << R"(, "users": {"alice": {"password": ")" << hash
            << R"(", "apps": {"notes": ["download"]})" << (realms.empty() ? "" : ", \"realms\": " + realms) << "}}}";
    };
    write_users(1, "");
    CHECK(UserStore::load(file).scope_for("alice", "notes"));
    write_users(1, R"({"notes": {"teams/red": ["download"]}})");
    CHECK_THROW(UserStore::load(file), InvalidInput);
    write_users(2, R"({"notes": {"teams/red": ["download"]}, "*": {"board": []}})");
    CHECK(UserStore::load(file).find("alice")->realms.size() == 2);
    for (const char* realms :
         {R"({"my app": {"x": []}})", R"({"notes": {"/x": []}})", R"({"notes": {"x": ["manage"]}})",
          R"({"notes": ["x"]})", R"({"notes": {"x": "download"}})"}) {
        write_users(2, realms);
        CHECK_THROW(UserStore::load(file), InvalidInput);
    }
}


// Each user granted an app has a private Realm in it, and particular Realms
// may be granted on their own. The sync server enforces both.
TEST(TokenIssuer_PrivateAndGrantedRealmsWithSyncServer)
{
    UserStore store = make_store();
    // bob, who may only read in the app, may also write to the red team's
    // Realm, but may not see the board
    store.grant_realm("bob", "notes", "teams/red", g_read_write);
    store.grant_realm("bob", "notes", "board", {});
    store.set_password("carol", "carol's password", g_fast);
    store.grant_realm("carol", "notes", "teams/red", {"download"});
    store.set_password("dave", "dave's password", g_fast);
    TestTokenService token_service(std::move(store), make_config(test_context));
    auto port = token_service.port();

    std::string alice = access_token_of(test_context, port, "alice", "correct horse");
    std::string bob = access_token_of(test_context, port, "bob", "battery staple");
    std::string carol = access_token_of(test_context, port, "carol", "carol's password");
    // dave has been granted nothing
    Response refused = login(port, "dave", "dave's password");
    CHECK_EQUAL(refused.status, 403);
    CHECK_EQUAL(error_code_of(refused), "UserAppDomainMismatch");

    auto parsed = verify(bob);
    CHECK(parsed && parsed->path == std::optional<std::string>("/notes") && parsed->access == g_read_bits);
    CHECK((parsed && parsed->realms == decltype(parsed->realms){{"/notes/board", 0},
                                                                {"/notes/teams/red", g_read_write_bits},
                                                                {"/notes/users", 0},
                                                                {"/notes/users/bob", g_read_bits}}));

    const std::optional<ErrorCodes::Error> ok;
    const std::optional<ErrorCodes::Error> denied = ErrorCodes::SyncPermissionDenied;
    // A private Realm is its user's only
    CHECK(sync_with_server(test_context, alice, "/notes/users/alice", true) == ok);
    CHECK(sync_with_server(test_context, alice, "/notes/users/alice/drafts", true) == ok);
    CHECK(sync_with_server(test_context, bob, "/notes/users/alice", false) == denied);
    CHECK(sync_with_server(test_context, alice, "/notes/users/bob", false) == denied);
    CHECK(sync_with_server(test_context, alice, "/notes/users", false) == denied);
    // with the access the user has in the app
    CHECK(sync_with_server(test_context, bob, "/notes/users/bob", false) == ok);
    CHECK(sync_with_server(test_context, bob, "/notes/users/bob", true) == denied);
    // A Realm granted on its own
    CHECK(sync_with_server(test_context, bob, "/notes/teams/red", true) == ok);
    CHECK(sync_with_server(test_context, bob, "/notes/teams/blue", true) == denied);
    CHECK(sync_with_server(test_context, bob, "/notes/board", false) == denied);
    CHECK(sync_with_server(test_context, alice, "/notes/board", true) == ok);
    CHECK(sync_with_server(test_context, carol, "/notes/teams/red", false) == ok);
    CHECK(sync_with_server(test_context, carol, "/notes/teams/red", true) == denied);
    CHECK(sync_with_server(test_context, carol, "/notes/default", false) == denied);
    // Paths that differ only by case are the same Realm, so the rules for it apply
    CHECK(sync_with_server(test_context, bob, "/notes/Board", false) == denied);
    CHECK(sync_with_server(test_context, bob, "/NOTES/teams/RED", true) == ok);
    CHECK(sync_with_server(test_context, alice, "/notes/users/Bob", false) == denied);
    CHECK(sync_with_server(test_context, alice, "/notes/Users/Alice", true) == ok);
}


// A user's Realm grants are limited, so that their tokens fit in the request
// line of the sync server's HTTP parser, even with the longest names.
TEST(TokenIssuer_RealmGrantsAreLimited)
{
    UserStore store;
    const std::string user(64, 'u');
    const std::string app_id(64, 'a');
    store.set_password(user, "long enough", g_fast);
    store.grant(user, app_id, g_read_write);
    std::string last_partition;
    for (int i = 1000;; ++i) {
        std::string partition = std::string(124, 'p') + util::to_string(i); // 128 characters
        try {
            store.grant_realm(user, app_id, partition, g_read_write);
        }
        catch (const InvalidInput&) {
            break;
        }
        last_partition = partition;
    }
    // The refused grant changed nothing
    CHECK_EQUAL(store.find(user)->realms.at(app_id).size(), g_max_realm_grants_size / (128 + 100));
    CHECK(realm_grants_size(*store.find(user)) <= g_max_realm_grants_size);

    TestTokenService token_service(std::move(store), make_config(test_context));
    std::string token = access_token_of(test_context, token_service.port(), user, "long enough", app_id);
    CHECK_LESS(token.size(), 8000);
    CHECK(sync_with_server(test_context, token, "/" + app_id + "/" + last_partition, true) == std::nullopt);
}
