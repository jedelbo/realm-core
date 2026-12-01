#include <realm/sync/noinst/server/token_issuer.hpp>

#include <realm/sync/noinst/server/access_control.hpp>
#include <realm/util/file.hpp>

#include <external/json/json.hpp>

#include <fstream>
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

// A user store with one read/write user ("alice", path "/alice") and one
// read-only user ("bob", path "/shared").
UserStore make_store()
{
    UserStore store;
    store.set_user("alice", "correct horse", {"download", "upload"}, "/alice", g_fast);
    store.set_user("bob", "battery staple", {"download"}, "/shared", g_fast);
    return store;
}

// A token service running on its own thread on localhost.
class TestTokenService {
public:
    TestTokenService(UserStore store, TokenService::Config config)
        : m_service(std::move(store), PKey::load_private(get_test_resource_path() + "test.pem"),
                    std::move(config))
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

Response login(network::Endpoint::port_type port, const std::string& user, const std::string& password)
{
    return post_json(port, nlohmann::json{{"username", user}, {"password", password}}.dump());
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

    CHECK(is_valid_realm_path("/a"));
    CHECK(is_valid_realm_path("/users/alice.v2"));
    CHECK_NOT(is_valid_realm_path(""));
    CHECK_NOT(is_valid_realm_path("/"));
    CHECK_NOT(is_valid_realm_path("users/alice"));
    CHECK_NOT(is_valid_realm_path("/users//alice"));
    CHECK_NOT(is_valid_realm_path("/users/"));
    CHECK_NOT(is_valid_realm_path("/users/../admin"));
    CHECK_NOT(is_valid_realm_path("/a b"));

    CHECK(is_valid_access({"download"}));
    CHECK(is_valid_access({"download", "upload"}));
    CHECK_NOT(is_valid_access({}));
    CHECK_NOT(is_valid_access({"manage"}));
    CHECK_NOT(is_valid_access({"download", "download"}));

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
    CHECK_THROW(store.set_user("bad name", "long enough", {"download"}, "/x", g_fast), InvalidInput);
    CHECK_THROW(store.set_user("carol", "short", {"download"}, "/x", g_fast), InvalidInput);
    CHECK_THROW(store.set_user("carol", "long enough", {"manage"}, "/x", g_fast), InvalidInput);
    CHECK_THROW(store.set_user("carol", "long enough", {"download"}, "/../x", g_fast), InvalidInput);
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
    CHECK_EQUAL(loaded.users().size(), 2);
    const UserRecord* alice = loaded.find("alice");
    CHECK(alice && verify_password("correct horse", alice->password_hash));
    CHECK(alice && alice->path == std::optional<std::string>("/alice"));
    CHECK(alice && alice->access == (std::vector<std::string>{"download", "upload"}));

    CHECK(loaded.remove_user("bob"));
    CHECK_NOT(loaded.remove_user("bob"));
    loaded.save(file);
    CHECK_EQUAL(UserStore::load(file).users().size(), 1);

    // Malformed files are rejected
    {
        std::ofstream out(file, std::ios::trunc);
        out << "{\"version\": 1, \"users\": {\"x y\": {}}}";
    }
    CHECK_THROW(UserStore::load(file), InvalidInput);
    {
        std::ofstream out(file, std::ios::trunc);
        out << "not json";
    }
    CHECK_THROW(UserStore::load(file), InvalidInput);
}


TEST(TokenIssuer_IssuedTokenIsAcceptedBySyncServerVerifier)
{
    UserStore store = make_store();
    PKey key = PKey::load_private(get_test_resource_path() + "test.pem");
    auto now = std::chrono::system_clock::now();
    std::string token = issue_token(key, "alice", *store.find("alice"), now, std::chrono::minutes(5));

    auto parsed = verify(token);
    CHECK(parsed);
    if (!parsed)
        return;
    CHECK_EQUAL(parsed->identity, "alice");
    CHECK(parsed->path == std::optional<std::string>("/alice"));
    CHECK_EQUAL(parsed->access, std::uint_least32_t(Privilege::Download) | std::uint_least32_t(Privilege::Upload));
    CHECK_NOT(parsed->expired(now));
    CHECK(parsed->expired(now + std::chrono::minutes(6)));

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
        auto parsed = verify(body["access_token"].get<std::string>());
        CHECK(parsed && parsed->identity == "alice");
    }
    // Wrong password and unknown user look the same
    {
        Response wrong = login(port, "alice", "wrong");
        Response unknown = login(port, "mallory", "wrong");
        CHECK_EQUAL(wrong.status, 401);
        CHECK_EQUAL(unknown.status, 401);
        CHECK_EQUAL(wrong.body, unknown.body);
    }
    // Malformed requests
    CHECK_EQUAL(post_json(port, "not json").status, 400);
    CHECK_EQUAL(post_json(port, "{\"username\": \"alice\"}").status, 400);
    CHECK_EQUAL(post_json(port, "{\"username\": 1, \"password\": \"x\"}").status, 400);
    CHECK_EQUAL(login(port, "bad name", "x").status, 400);
    CHECK_EQUAL(post_json(port, "{}", "/other").status, 404);
    CHECK_EQUAL(send_raw(port, "GET /token HTTP/1.1\r\nHost: localhost\r\n\r\n").status, 405);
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
    TokenService service(make_store(), PKey::load_private(get_test_resource_path() + "test.pem"),
                         std::move(config));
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

    // alice can write to /alice
    {
        SHARED_GROUP_TEST_PATH(db_path);
        auto db = DB::create(make_client_replication(), db_path);
        auto session = fixture.make_bound_session(db, "/alice", token);
        WriteTransaction wt(db);
        wt.get_group().add_table_with_primary_key("class_foo", type_Int, "id");
        wt.commit();
        CHECK(session.wait_for_upload_complete_or_client_stopped());
        CHECK_NOT(permission_denied);
    }
    // but not open /bob
    {
        SHARED_GROUP_TEST_PATH(db_path);
        auto db = DB::create(make_client_replication(), db_path);
        auto session = fixture.make_bound_session(db, "/bob", token);
        session.wait_for_download_complete_or_client_stopped();
        CHECK(permission_denied);
    }
}
