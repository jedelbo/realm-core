////////////////////////////////////////////////////////////////////////////
//
// Copyright 2023 Realm Inc.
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

#ifndef REALM_TEST_UTIL_TRANSPORT_HPP
#define REALM_TEST_UTIL_TRANSPORT_HPP

#include <realm/object-store/sync/generic_network_transport.hpp>

#include <external/json/json.hpp>

/// Answers App's requests the way realm-token-issuer does: GET /location,
/// POST /token, POST /session and DELETE /session. A login succeeds for any
/// username and password, and the user id is the username. Other requests get
/// an empty 200 response.
class UnitTestTransport : public realm::app::GenericNetworkTransport {
public:
    explicit UnitTestTransport(uint64_t request_timeout = 60000)
        : m_request_timeout(request_timeout)
    {
    }

    static const std::string sync_route;

    void set_base_url(const std::string_view base_url)
    {
        m_base_url = std::string(base_url);
        m_location_called = false;
    }

    bool get_location_called() const
    {
        return m_location_called;
    }

    void send_request_to_server(const realm::app::Request& request,
                                realm::util::UniqueFunction<void(const realm::app::Response&)>&& completion) override;

private:
    uint64_t m_request_timeout = 60000;
    realm::util::Optional<std::string> m_base_url = realm::util::none;
    bool m_location_called = false;

    void check_common(const realm::app::Request& request);
    void handle_login(const realm::app::Request& request,
                      realm::util::UniqueFunction<void(const realm::app::Response&)>&& completion);
    void handle_location(const realm::app::Request& request,
                         realm::util::UniqueFunction<void(const realm::app::Response&)>&& completion);
    void handle_session(const realm::app::Request& request,
                        realm::util::UniqueFunction<void(const realm::app::Response&)>&& completion);
};

#endif // REALM_TEST_UTIL_TRANSPORT_HPP
