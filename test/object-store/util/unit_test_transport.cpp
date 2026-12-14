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

#include "util/unit_test_transport.hpp"

#include "util/test_utils.hpp"

#include <realm/object-store/sync/app_utils.hpp>
#include <realm/util/uri.hpp>

#include <catch2/catch_all.hpp>

#include <algorithm>

using namespace realm;
using namespace realm::app;

static const std::string access_token = encode_fake_jwt("fake access token");
static const std::string refresh_token = encode_fake_jwt("fake refresh token");
const std::string UnitTestTransport::sync_route = "wss://some.fake.url/realm-sync";

static Response json_response(int status, const nlohmann::json& body)
{
    return Response{status, 0, {{"Content-Type", "application/json"}}, body.dump()};
}

// The last path segment, so that a base url with a path works too
static std::string endpoint_of(const std::string& url)
{
    std::string path = util::Uri::parse(url).get_path();
    auto slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash);
}

void UnitTestTransport::check_common(const Request& request)
{
    auto content_type = AppUtils::find_header("Content-Type", request.headers);
    CHECK(content_type);
    if (content_type)
        CHECK(content_type->second == "application/json;charset=utf-8");
    CHECK(request.timeout_ms == m_request_timeout);
}

// The same rule as realm-token-issuer's
static bool is_valid_username(const std::string& name)
{
    return !name.empty() && name.size() <= 64 && std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
               c == '-';
    });
}

void UnitTestTransport::handle_login(const Request& request, util::UniqueFunction<void(const Response&)>&& completion)
{
    check_common(request);
    CHECK(!AppUtils::find_header("Authorization", request.headers));

    auto body = nlohmann::json::parse(request.body);
    CHECK(body.size() == 3);
    REQUIRE(body["username"].is_string());
    REQUIRE(body["password"].is_string());
    REQUIRE(body["app_id"].is_string());
    if (!is_valid_username(body["username"].get<std::string>())) {
        completion(json_response(400, {{"error", "invalid_request"}}));
        return;
    }

    completion(json_response(200, {{"user_id", body["username"]},
                                   {"access_token", access_token},
                                   {"refresh_token", refresh_token},
                                   {"token_type", "Bearer"},
                                   {"expires_in", 1800}}));
}

void UnitTestTransport::handle_location(const Request& request,
                                        util::UniqueFunction<void(const Response&)>&& completion)
{
    CHECK(request.timeout_ms == m_request_timeout);

    if (m_base_url) {
        CHECK(request.url.find(*m_base_url) != std::string::npos);
        m_location_called = true;
    }

    completion(json_response(200, {{"sync_route", sync_route}}));
}

void UnitTestTransport::handle_session(const Request& request,
                                       util::UniqueFunction<void(const Response&)>&& completion)
{
    check_common(request);
    CHECK(request.body.empty());
    auto authorization = AppUtils::find_header("Authorization", request.headers);
    CHECK(authorization);
    if (authorization)
        CHECK(authorization->second.rfind("Bearer ", 0) == 0);

    if (request.method == HttpMethod::post) {
        completion(
            json_response(200, {{"access_token", access_token}, {"token_type", "Bearer"}, {"expires_in", 1800}}));
    }
    else {
        completion(Response{204, 0, {}, ""});
    }
}

void UnitTestTransport::send_request_to_server(const Request& request,
                                               util::UniqueFunction<void(const Response&)>&& completion)
{
    auto path = endpoint_of(request.url);
    if (path == "/token" && request.method == HttpMethod::post) {
        handle_login(request, std::move(completion));
    }
    else if (path == "/session" && (request.method == HttpMethod::post || request.method == HttpMethod::del)) {
        handle_session(request, std::move(completion));
    }
    else if (path == "/location" && request.method == HttpMethod::get) {
        handle_location(request, std::move(completion));
    }
    else {
        completion(Response{200, 0, {}, ""});
    }
}
