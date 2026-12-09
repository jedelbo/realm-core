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

#ifndef REALM_OS_SYNC_DEFAULT_NETWORK_TRANSPORT_HPP
#define REALM_OS_SYNC_DEFAULT_NETWORK_TRANSPORT_HPP

#include <realm/object-store/sync/generic_network_transport.hpp>

#include <chrono>
#include <memory>
#include <optional>
#include <string>

namespace realm::util {
class Logger;
}

namespace realm::app {

/// A GenericNetworkTransport built on the sync client's own network and TLS
/// stack, so it needs no HTTP library from the platform. App uses it when
/// AppConfig::transport is not set (except under Emscripten, which has its own).
///
/// It is meant for the small JSON exchanges with realm-token-issuer, not as a
/// general HTTP client:
/// - http:// and https:// URLs only. No proxies, redirects or keep-alive: each
///   request uses a new connection.
/// - A response body is only read if the server sends Content-Length (at most
///   8 KiB) or uses chunked transfer encoding (at most 128 KiB in total).
///
/// Requests run on a worker thread owned by the transport, and completion
/// handlers are called on that thread. A handler may start new requests, and
/// may drop the last reference to the transport: the worker thread is then
/// detached instead of joined, and finishes on its own. App's handlers hold the
/// App, and so its transport, so that happens when the App's owner lets go of
/// it before the handler of its last request has. A program that exits soon
/// after must not let that happen: it should wait until it holds the only
/// reference to the App, and release it itself. Failures to reach the server
/// are reported as a Response with `client_error_code` set to
/// ErrorCodes::HTTPError and a description in `body`. Destroying the transport
/// fails all outstanding requests that way.
class DefaultNetworkTransport final : public GenericNetworkTransport {
public:
    struct Config {
        /// For https: verify the server's certificate and host name, against
        /// `ssl_trust_certificate_path` if set, or else the system trust store.
        bool verify_ssl_certificate = true;
        std::optional<std::string> ssl_trust_certificate_path;

        /// Used when a request has no timeout (Request::timeout_ms == 0). The
        /// timeout covers the whole request: resolve, connect, TLS, HTTP.
        std::chrono::milliseconds default_timeout{60'000};

        /// Sent unless the request has its own User-Agent header.
        std::string user_agent = "RealmCore";

        /// Defaults to util::Logger::get_default_logger().
        std::shared_ptr<util::Logger> logger;
    };

    DefaultNetworkTransport();
    explicit DefaultNetworkTransport(Config);
    ~DefaultNetworkTransport();

    void send_request_to_server(const Request& request,
                                util::UniqueFunction<void(const Response&)>&& completion) override;

private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};

} // namespace realm::app

#endif // REALM_OS_SYNC_DEFAULT_NETWORK_TRANSPORT_HPP
