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

#include <util/test_path.hpp>
#include <util/test_utils.hpp>

#include <realm/object-store/sync/default_network_transport.hpp>
#include <realm/sync/network/network.hpp>
#include <realm/sync/noinst/server/token_issuer.hpp>
#include <realm/util/logger.hpp>

#if REALM_APP_SERVICES
#include <realm/object-store/sync/app.hpp>
#include <realm/object-store/sync/app_utils.hpp>
#endif

#include <catch2/catch_all.hpp>
#include <external/json/json.hpp>

#include <future>
#include <thread>
#include <vector>

using namespace realm;
using namespace realm::app;
using namespace realm::sync::token_issuer;

namespace {

const ScryptParams g_fast{1 << 10, 8, 1};

enum class Tls {
    none,
    self_signed, // CN=Test, so it only passes without verification
    localhost,   // for "localhost", issued by the test CA (crt.pem)
};

// realm-token-issuer on its own thread, on 127.0.0.1.
class TestIssuer {
public:
    explicit TestIssuer(Tls tls = Tls::none)
        : m_tls(tls)
        , m_service(make_users(), sync::PKey::load_private(test_util::get_test_resource_path() + "test.pem"),
                    make_config(tls))
    {
        m_service.start();
        m_thread = std::thread([this] {
            m_service.run();
        });
    }
    ~TestIssuer()
    {
        m_service.stop();
        m_thread.join();
    }
    std::string url(const std::string& path, const std::string& host = "127.0.0.1") const
    {
        return util::format("%1://%2:%3%4", m_tls == Tls::none ? "http" : "https", host,
                            m_service.listen_endpoint().port(), path);
    }

private:
    static UserStore make_users()
    {
        UserStore users;
        users.set_password("alice", "correct horse", g_fast);
        users.grant("alice", "notes", {"download", "upload"});
        return users;
    }
    static TokenService::Config make_config(Tls tls)
    {
        TokenService::Config config;
        config.logger = util::Logger::get_default_logger();
        config.listen_port = "";
        config.sync_route = "ws://127.0.0.1:7800/realm-sync";
        std::string dir = test_util::get_test_resource_path();
        if (tls == Tls::self_signed) {
            config.tls_certificate_path = dir + "test_util_network_ssl_ca.pem";
            config.tls_private_key_path = dir + "test_util_network_ssl_key.pem";
        }
        else if (tls == Tls::localhost) {
            config.tls_certificate_path = dir + "localhost-chain.crt.pem";
            config.tls_private_key_path = dir + "localhost-server.key.pem";
        }
        return config;
    }

    const Tls m_tls;
    TokenService m_service;
    std::thread m_thread;
};

// A TCP port on 127.0.0.1 that accepts connections (the kernel completes the
// handshake) but never answers.
class SilentListener {
public:
    SilentListener()
        : m_acceptor(m_service)
    {
        sync::network::Endpoint endpoint(sync::network::make_address("127.0.0.1"), 0);
        m_acceptor.open(endpoint.protocol());
        m_acceptor.bind(endpoint);
        m_acceptor.listen();
    }
    std::string url() const
    {
        return util::format("http://127.0.0.1:%1/token", m_acceptor.local_endpoint().port());
    }

private:
    sync::network::Service m_service;
    sync::network::Acceptor m_acceptor;
};

// A URL on 127.0.0.1 where nothing listens.
std::string refused_url()
{
    sync::network::Service service;
    sync::network::Acceptor acceptor(service);
    sync::network::Endpoint endpoint(sync::network::make_address("127.0.0.1"), 0);
    acceptor.open(endpoint.protocol());
    acceptor.bind(endpoint);
    return util::format("http://127.0.0.1:%1/token", acceptor.local_endpoint().port());
}

Request make_request(HttpMethod method, std::string url, std::string body = {})
{
    Request request;
    request.method = method;
    request.url = std::move(url);
    request.body = std::move(body);
    request.timeout_ms = 10'000;
    request.headers = {{"Content-Type", "application/json"}, {"Accept", "application/json"}};
    return request;
}

Request login_request(const TestIssuer& issuer, const std::string& password)
{
    return make_request(HttpMethod::post, issuer.url("/token"),
                        nlohmann::json{{"username", "alice"}, {"password", password}, {"app_id", "notes"}}.dump());
}

Response send(GenericNetworkTransport& transport, const Request& request)
{
    auto promise = std::make_shared<std::promise<Response>>();
    auto future = promise->get_future();
    transport.send_request_to_server(request, [promise](const Response& response) {
        promise->set_value(response);
    });
    REQUIRE(future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
    return future.get();
}

std::string header(const Response& response, const std::string& name)
{
    for (auto& [key, value] : response.headers) {
        if (key.size() == name.size() && std::equal(key.begin(), key.end(), name.begin(), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            }))
            return value;
    }
    return {};
}

bool is_transport_error(const Response& response)
{
    return response.client_error_code == ErrorCodes::HTTPError && response.http_status_code == 0;
}

} // unnamed namespace


TEST_CASE("DefaultNetworkTransport: requests to the token issuer", "[sync][transport]") {
    TestIssuer issuer;
    DefaultNetworkTransport transport;

    // Login, refresh and logout, as App will do them
    Response login = send(transport, login_request(issuer, "correct horse"));
    REQUIRE(login.http_status_code == 200);
    CHECK_FALSE(login.client_error_code);
    CHECK(header(login, "content-type") == "application/json");
    auto body = nlohmann::json::parse(login.body);
    auto refresh_token = body["refresh_token"].get<std::string>();

    Request refresh = make_request(HttpMethod::post, issuer.url("/session"));
    refresh.headers["Authorization"] = "Bearer " + refresh_token;
    Response refreshed = send(transport, refresh);
    CHECK(refreshed.http_status_code == 200);
    CHECK(nlohmann::json::parse(refreshed.body).contains("access_token"));

    Request logout = make_request(HttpMethod::del, issuer.url("/session"));
    logout.headers["Authorization"] = "Bearer " + refresh_token;
    Response logged_out = send(transport, logout);
    CHECK(logged_out.http_status_code == 204);
    CHECK(logged_out.body.empty());
    CHECK(send(transport, refresh).http_status_code == 401);

    Response location = send(transport, make_request(HttpMethod::get, issuer.url("/location")));
    CHECK(location.http_status_code == 200);
    CHECK(nlohmann::json::parse(location.body)["sync_route"] == "ws://127.0.0.1:7800/realm-sync");

    // HTTP errors are responses, not transport errors
    Response rejected = send(transport, login_request(issuer, "wrong"));
    CHECK(rejected.http_status_code == 401);
    CHECK_FALSE(rejected.client_error_code);
    CHECK(send(transport, make_request(HttpMethod::get, issuer.url("/nope?x=1"))).http_status_code == 404);
#if REALM_APP_SERVICES
    // ... which App turns into errors
    auto error = AppUtils::check_for_errors(rejected);
    REQUIRE(error);
    CHECK(error->additional_status_code == 401);
    CHECK(error->reason() == "invalid_grant");
#endif

    SECTION("concurrent requests") {
        std::vector<std::future<Response>> futures;
        for (int i = 0; i < 20; ++i) {
            auto promise = std::make_shared<std::promise<Response>>();
            futures.push_back(promise->get_future());
            transport.send_request_to_server(make_request(HttpMethod::get, issuer.url("/location")),
                                             [promise](const Response& response) {
                                                 promise->set_value(response);
                                             });
        }
        for (auto& future : futures) {
            REQUIRE(future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
            CHECK(future.get().http_status_code == 200);
        }
    }

    SECTION("a completion handler may start another request") {
        std::promise<Response> second;
        transport.send_request_to_server(make_request(HttpMethod::get, issuer.url("/location")),
                                         [&](const Response&) {
                                             transport.send_request_to_server(login_request(issuer, "correct horse"),
                                                                              [&](const Response& response) {
                                                                                  second.set_value(response);
                                                                              });
                                         });
        auto future = second.get_future();
        REQUIRE(future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        CHECK(future.get().http_status_code == 200);
    }
}


TEST_CASE("DefaultNetworkTransport: failures", "[sync][transport]") {
    DefaultNetworkTransport transport;

    SECTION("invalid URLs") {
        for (const char* url : {"not a url", "ftp://127.0.0.1/x", "http://", "http://user:pw@127.0.0.1/"}) {
            CAPTURE(url);
            CHECK(is_transport_error(send(transport, make_request(HttpMethod::get, url))));
        }
    }

    SECTION("connection refused") {
        Response response = send(transport, make_request(HttpMethod::get, refused_url()));
        CHECK(is_transport_error(response));
        CHECK_THAT(response.body, Catch::Matchers::ContainsSubstring("Failed to connect"));
    }

    SECTION("unknown host") {
        Response response = send(transport, make_request(HttpMethod::get, "http://nonexistent.invalid/"));
        CHECK(is_transport_error(response));
    }

    SECTION("timeout") {
        SilentListener listener;
        Request request = make_request(HttpMethod::get, listener.url());
        request.timeout_ms = 200;
        auto start = std::chrono::steady_clock::now();
        Response response = send(transport, request);
        CHECK(is_transport_error(response));
        CHECK_THAT(response.body, Catch::Matchers::ContainsSubstring("Timed out after 200 ms"));
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
    }

    SECTION("header injection is refused") {
        TestIssuer issuer;
        Request request = make_request(HttpMethod::get, issuer.url("/location"));
        request.headers["Authorization"] = "Bearer x\r\nX-Evil: 1";
        CHECK(is_transport_error(send(transport, request)));
        request = make_request(HttpMethod::get, issuer.url("/location\r\nX-Evil: 1"));
        CHECK(is_transport_error(send(transport, request)));
    }
}


TEST_CASE("DefaultNetworkTransport: https", "[sync][transport]") {
    SECTION("a certificate from a trusted CA") {
        TestIssuer issuer(Tls::localhost);
        DefaultNetworkTransport::Config config;
        config.ssl_trust_certificate_path = test_util::get_test_resource_path() + "crt.pem";
        DefaultNetworkTransport transport(config);
        CHECK(send(transport, make_request(HttpMethod::get, issuer.url("/location", "localhost"))).http_status_code ==
              200);

        // The certificate is for "localhost", not "127.0.0.1"
        Response response = send(transport, make_request(HttpMethod::get, issuer.url("/location", "127.0.0.1")));
        CHECK(is_transport_error(response));
        CHECK_THAT(response.body, Catch::Matchers::ContainsSubstring("TLS handshake"));
    }

    SECTION("a CA that is not trusted") {
        TestIssuer issuer(Tls::localhost);
        DefaultNetworkTransport transport; // system trust store only
        Response response = send(transport, make_request(HttpMethod::get, issuer.url("/location", "localhost")));
        CHECK(is_transport_error(response));
        CHECK_THAT(response.body, Catch::Matchers::ContainsSubstring("TLS handshake"));
    }

    SECTION("without certificate verification") {
        TestIssuer issuer(Tls::self_signed);
        DefaultNetworkTransport::Config config;
        config.verify_ssl_certificate = false;
        DefaultNetworkTransport transport(config);
        CHECK(send(transport, login_request(issuer, "correct horse")).http_status_code == 200);
    }

    SECTION("a self-signed certificate is refused") {
        TestIssuer issuer(Tls::self_signed);
        DefaultNetworkTransport transport;
        Response response = send(transport, login_request(issuer, "correct horse"));
        CHECK(is_transport_error(response));
        CHECK_THAT(response.body, Catch::Matchers::ContainsSubstring("TLS handshake"));
    }
}


TEST_CASE("DefaultNetworkTransport: destruction", "[sync][transport]") {
    SECTION("fails outstanding requests") {
        SilentListener listener;
        auto promise = std::make_shared<std::promise<Response>>();
        auto future = promise->get_future();
        {
            DefaultNetworkTransport transport;
            Request request = make_request(HttpMethod::get, listener.url());
            request.timeout_ms = 60'000;
            transport.send_request_to_server(request, [promise](const Response& response) {
                promise->set_value(response);
            });
            // Let the request get going
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        REQUIRE(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        Response response = future.get();
        CHECK(is_transport_error(response));
        CHECK_THAT(response.body, Catch::Matchers::ContainsSubstring("destroyed"));
    }

    SECTION("from its own completion handler") {
        TestIssuer issuer;
        auto transport = std::make_shared<DefaultNetworkTransport>();
        std::promise<int> done;
        transport->send_request_to_server(make_request(HttpMethod::get, issuer.url("/location")),
                                          [&, keep = transport](const Response& response) mutable {
                                              keep.reset(); // the last reference
                                              done.set_value(response.http_status_code);
                                          });
        transport.reset();
        auto future = done.get_future();
        REQUIRE(future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
        CHECK(future.get() == 200);
    }

    SECTION("requests started during destruction fail at once") {
        SilentListener listener;
        std::promise<Response> second;
        {
            DefaultNetworkTransport transport;
            Request request = make_request(HttpMethod::get, listener.url());
            request.timeout_ms = 60'000;
            // Called with an error while the transport is being destroyed
            transport.send_request_to_server(request, [&](const Response&) {
                transport.send_request_to_server(make_request(HttpMethod::get, listener.url()),
                                                 [&](const Response& response) {
                                                     second.set_value(response);
                                                 });
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        auto future = second.get_future();
        REQUIRE(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        Response response = future.get();
        CHECK(is_transport_error(response));
        CHECK_THAT(response.body, Catch::Matchers::ContainsSubstring("destroyed"));
    }
}


#if REALM_APP_SERVICES
TEST_CASE("DefaultNetworkTransport: App uses it by default", "[sync][transport]") {
    AppConfig config;
    config.app_id = "default-transport";
    config.base_url = "http://127.0.0.1:1";
    config.device_info.platform_version = "test";
    config.device_info.sdk = "test";
    config.device_info.sdk_version = "1";
    config.metadata_mode = AppConfig::MetadataMode::InMemory;
    config.base_file_path = util::make_temp_dir();
    auto app = App::get_app(App::CacheMode::Disabled, config);
    CHECK(std::dynamic_pointer_cast<DefaultNetworkTransport>(app->config().transport));
    app.reset();
    util::try_remove_dir_recursive(config.base_file_path);
}
#endif
