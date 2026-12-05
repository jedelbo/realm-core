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

#include <realm/object-store/sync/default_network_transport.hpp>

#include <realm/sync/network/http.hpp>
#include <realm/sync/network/network.hpp>
#include <realm/sync/network/network_ssl.hpp>
#include <realm/util/logger.hpp>
#include <realm/util/to_string.hpp>
#include <realm/util/uri.hpp>

#include <cstdint>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace realm::app {
namespace {

using namespace realm::sync;
using Completion = util::UniqueFunction<void(const Response&)>;

Response error_response(std::string message)
{
    Response response;
    response.http_status_code = 0;
    response.custom_status_code = 0;
    response.body = std::move(message);
    response.client_error_code = ErrorCodes::HTTPError;
    return response;
}

struct RequestError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

HTTPMethod to_http_method(HttpMethod method)
{
    switch (method) {
        case HttpMethod::get:
            return HTTPMethod::Get;
        case HttpMethod::post:
            return HTTPMethod::Post;
        case HttpMethod::patch:
            return HTTPMethod::Patch;
        case HttpMethod::put:
            return HTTPMethod::Put;
        case HttpMethod::del:
            return HTTPMethod::Delete;
    }
    throw RequestError("Unsupported HTTP method");
}

bool has_line_break(std::string_view s)
{
    return s.find_first_of("\r\n") != std::string_view::npos;
}

// Where a request goes, from its URL.
struct Target {
    bool tls = false;
    std::string host;        // without brackets, for the resolver
    std::string host_header; // as written in the URL
    std::string port;
    std::string path; // including the query, if any
};

Target parse_target(const std::string& url)
{
    auto uri = util::Uri::try_parse(url);
    if (!uri.is_ok())
        throw RequestError(util::format("Invalid URL '%1'", url));

    Target target;
    const std::string& scheme = uri.get_value().get_scheme();
    if (scheme == "https:")
        target.tls = true;
    else if (scheme != "http:")
        throw RequestError(util::format("URL '%1' must start with http:// or https://", url));

    std::string userinfo, host, port;
    if (!uri.get_value().get_auth(userinfo, host, port) || host.empty())
        throw RequestError(util::format("URL '%1' has no host", url));
    if (!userinfo.empty())
        throw RequestError("Credentials in URLs are not supported");

    target.host_header = port.empty() ? host : host + ":" + port;
    if (host.size() > 2 && host.front() == '[' && host.back() == ']')
        host = host.substr(1, host.size() - 2);
    target.host = std::move(host);
    target.port = port.empty() ? (target.tls ? "443" : "80") : port;

    target.path = uri.get_value().get_path();
    if (target.path.empty())
        target.path = "/";
    target.path += uri.get_value().get_query();
    if (has_line_break(target.path) || target.path.find(' ') != std::string::npos)
        throw RequestError(util::format("Invalid URL '%1'", url));
    return target;
}

} // unnamed namespace


struct DefaultNetworkTransport::Impl {
    class Exchange;

    explicit Impl(Config c)
        : config(std::move(c))
        , logger(config.logger ? config.logger : util::Logger::get_default_logger())
    {
    }

    // Runs on the worker thread until shut_down().
    void run();
    // Any thread.
    void submit(Request, Completion);
    void shut_down();
    // Event loop thread only.
    void start_exchange(Request, Completion);

    const Config config;
    const std::shared_ptr<util::Logger> logger;

    // Declared before `exchanges`, which refer to it, so that it is
    // destroyed after them.
    network::Service service;
    std::map<std::uint64_t, std::unique_ptr<Exchange>> exchanges; // event loop thread only
    std::uint64_t next_id = 0;                                    // event loop thread only

    std::mutex mutex;
    bool stopping = false; // guarded by mutex

    std::thread thread;
};


// One request: resolve, connect, TLS handshake, HTTP request and response.
// Lives on the event loop thread. finish() reports the result exactly once,
// and the exchange is destroyed afterwards by a posted handler. Handlers
// that run after finish() see m_done and return; handlers of operations
// still pending at destruction get operation_aborted and return without
// touching the exchange.
class DefaultNetworkTransport::Impl::Exchange {
public:
    Exchange(Impl& impl, std::uint64_t id, Request request, Completion completion)
        : m_impl(impl)
        , m_id(id)
        , m_request(std::move(request))
        , m_completion(std::move(completion))
        , m_http(*this, impl.logger)
    {
    }

    void start()
    {
        try {
            m_target = parse_target(m_request.url);
            build_http_request();
        }
        catch (const RequestError& e) {
            return fail(e.what());
        }
        auto timeout =
            m_request.timeout_ms ? std::chrono::milliseconds(m_request.timeout_ms) : m_impl.config.default_timeout;
        m_timer.async_wait(timeout, [this, timeout](Status status) {
            if (status == ErrorCodes::OperationAborted)
                return;
            fail(util::format("Timed out after %1 ms waiting for %2", timeout.count(), m_target.host_header));
        });
        m_resolver.async_resolve(network::Resolver::Query(m_target.host, m_target.port),
                                 [this](std::error_code ec, network::Endpoint::List endpoints) {
                                     if (ec == util::error::operation_aborted || m_done)
                                         return;
                                     if (ec)
                                         return fail(
                                             util::format("Failed to resolve '%1': %2", m_target.host, ec.message()));
                                     m_endpoints = std::move(endpoints);
                                     connect(0);
                                 });
    }

    void abort(std::string message)
    {
        fail(std::move(message));
    }

    // Stream interface used by HTTPClient.
    template <class H>
    void async_read(char* buffer, std::size_t size, H handler)
    {
        if (m_ssl)
            m_ssl->async_read(buffer, size, m_read_ahead, std::move(handler));
        else
            m_socket.async_read(buffer, size, m_read_ahead, std::move(handler));
    }
    template <class H>
    void async_read_until(char* buffer, std::size_t size, char delim, H handler)
    {
        if (m_ssl)
            m_ssl->async_read_until(buffer, size, delim, m_read_ahead, std::move(handler));
        else
            m_socket.async_read_until(buffer, size, delim, m_read_ahead, std::move(handler));
    }
    template <class H>
    void async_write(const char* data, std::size_t size, H handler)
    {
        if (m_ssl)
            m_ssl->async_write(data, size, std::move(handler));
        else
            m_socket.async_write(data, size, std::move(handler));
    }

private:
    void build_http_request()
    {
        m_http_request.method = to_http_method(m_request.method);
        m_http_request.path = m_target.path;
        for (auto& [name, value] : m_request.headers) {
            if (name.empty() || has_line_break(name) || has_line_break(value) || name.find(':') != std::string::npos)
                throw RequestError("Invalid HTTP header in request");
            m_http_request.headers[name] = value;
        }
        // HTTPHeaders compares names case-insensitively, so these replace any
        // variant the caller sent.
        m_http_request.headers.erase("Transfer-Encoding");
        m_http_request.headers["Host"] = m_target.host_header;
        m_http_request.headers["Connection"] = "close";
        if (m_http_request.headers.count("User-Agent") == 0 && !m_impl.config.user_agent.empty())
            m_http_request.headers["User-Agent"] = m_impl.config.user_agent;
        bool sends_body = !m_request.body.empty() || m_request.method == HttpMethod::post ||
                          m_request.method == HttpMethod::put || m_request.method == HttpMethod::patch;
        if (sends_body) {
            m_http_request.headers["Content-Length"] = util::to_string(m_request.body.size());
            m_http_request.body = m_request.body;
        }
        else {
            m_http_request.headers.erase("Content-Length");
        }
    }

    void connect(std::size_t i)
    {
        if (i == m_endpoints.size())
            return fail(util::format("Failed to connect to %1:%2", m_target.host, m_target.port));
        if (m_socket.is_open())
            m_socket.close();
        m_socket.async_connect(*(m_endpoints.begin() + i), [this, i](std::error_code ec) {
            if (ec == util::error::operation_aborted || m_done)
                return;
            if (ec)
                return connect(i + 1);
            if (m_target.tls)
                return handshake();
            send_request();
        });
    }

    void handshake()
    {
        using namespace network::ssl;
        const Config& config = m_impl.config;
        try {
            if (config.verify_ssl_certificate) {
                if (config.ssl_trust_certificate_path) {
                    m_ssl_context.use_verify_file(*config.ssl_trust_certificate_path);
                }
                else {
                    m_ssl_context.use_default_verify();
#if REALM_INCLUDE_CERTS
                    m_ssl_context.use_included_certificate_roots();
#endif
                }
            }
            m_ssl.emplace(m_socket, m_ssl_context, Stream::client);
            m_ssl->set_logger(m_impl.logger.get());
            m_ssl->set_host_name(m_target.host);
            if (config.verify_ssl_certificate) {
                m_ssl->set_verify_mode(VerifyMode::peer);
                m_ssl->set_server_port(network::Endpoint::port_type(std::stoul(m_target.port)));
            }
        }
        catch (const std::exception& e) {
            return fail(util::format("TLS setup failed: %1", e.what()));
        }
        m_ssl->async_handshake([this](std::error_code ec) {
            if (ec == util::error::operation_aborted || m_done)
                return;
            if (ec)
                return fail(util::format("TLS handshake with %1 failed: %2", m_target.host_header, ec.message()));
            send_request();
        });
    }

    void send_request()
    {
        m_http.async_request(m_http_request, [this](HTTPResponse http_response, std::error_code ec) {
            if (ec == util::error::operation_aborted || m_done)
                return;
            if (ec)
                return fail(util::format("HTTP request to %1 failed: %2", m_target.host_header, ec.message()));
            Response response;
            response.http_status_code = int(http_response.status);
            response.custom_status_code = 0;
            for (auto& [name, value] : http_response.headers)
                response.headers.emplace(name, value);
            if (http_response.body)
                response.body = std::move(*http_response.body);
            m_impl.logger->debug(util::LogCategory::network, "DefaultNetworkTransport: %1 %2%3 -> %4",
                                 m_http_request.method, m_target.host_header,
                                 m_target.path.substr(0, m_target.path.find('?')), response.http_status_code);
            finish(std::move(response));
        });
    }

    void fail(std::string message)
    {
        if (!m_done)
            m_impl.logger->debug(util::LogCategory::network, "DefaultNetworkTransport: %1", message);
        finish(error_response(std::move(message)));
    }

    void finish(Response response)
    {
        if (m_done)
            return;
        m_done = true;
        m_timer.cancel();
        Completion completion = std::move(m_completion);
        // Destroy the exchange once the handler that is running now (one of
        // its own) has returned.
        m_impl.service.post([impl = &m_impl, id = m_id](Status) {
            impl->exchanges.erase(id);
        });
        try {
            completion(response);
        }
        catch (const std::exception& e) {
            m_impl.logger->error("DefaultNetworkTransport: completion handler threw: %1", e.what());
        }
    }

    Impl& m_impl;
    const std::uint64_t m_id;
    const Request m_request;
    Completion m_completion;
    bool m_done = false;

    Target m_target;
    HTTPRequest m_http_request;
    network::Resolver m_resolver{m_impl.service};
    network::Socket m_socket{m_impl.service};
    network::DeadlineTimer m_timer{m_impl.service};
    network::ReadAheadBuffer m_read_ahead;
    network::Endpoint::List m_endpoints;
    network::ssl::Context m_ssl_context;
    std::optional<network::ssl::Stream> m_ssl;
    HTTPClient<Exchange> m_http;
};


void DefaultNetworkTransport::Impl::run()
{
    for (;;) {
        try {
            service.run_until_stopped();
            return;
        }
        catch (const std::exception& e) {
            // Keep serving the other requests.
            logger->error("DefaultNetworkTransport: %1", e.what());
        }
    }
}


void DefaultNetworkTransport::Impl::submit(Request request, Completion completion)
{
    {
        std::lock_guard lock(mutex);
        if (!stopping) {
            // Handlers run in the order they are posted, so this one runs
            // before the one shut_down() posts, and its completion is called.
            service.post([this, request = std::move(request), completion = std::move(completion)](Status) mutable {
                start_exchange(std::move(request), std::move(completion));
            });
            return;
        }
    }
    completion(error_response("The network transport has been destroyed"));
}


void DefaultNetworkTransport::Impl::start_exchange(Request request, Completion completion)
{
    auto id = ++next_id;
    auto& exchange =
        *exchanges.emplace(id, std::make_unique<Exchange>(*this, id, std::move(request), std::move(completion)))
             .first->second;
    exchange.start();
}


void DefaultNetworkTransport::Impl::shut_down()
{
    {
        std::lock_guard lock(mutex);
        stopping = true;
        service.post([this](Status) {
            // Completion handlers may submit new requests, which fail at once
            // now, so `exchanges` does not change during the loop.
            for (auto& [id, exchange] : exchanges)
                exchange->abort("The network transport has been destroyed");
            service.stop();
        });
    }
    // The transport may be destroyed by one of its own completion handlers,
    // on the worker thread. The thread then finishes on its own, and keeps
    // Impl alive until it has.
    if (thread.get_id() == std::this_thread::get_id())
        thread.detach();
    else
        thread.join();
}


DefaultNetworkTransport::DefaultNetworkTransport()
    : DefaultNetworkTransport(Config{})
{
}

DefaultNetworkTransport::DefaultNetworkTransport(Config config)
    : m_impl(std::make_shared<Impl>(std::move(config)))
{
    m_impl->thread = std::thread([impl = m_impl] {
        impl->run();
    });
}

DefaultNetworkTransport::~DefaultNetworkTransport()
{
    m_impl->shut_down();
}

void DefaultNetworkTransport::send_request_to_server(const Request& request, Completion&& completion)
{
    REALM_ASSERT(completion);
    m_impl->submit(request, std::move(completion));
}

} // namespace realm::app
