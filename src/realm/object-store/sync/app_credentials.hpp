////////////////////////////////////////////////////////////////////////////
//
// Copyright 2020 Realm Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or utilied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
////////////////////////////////////////////////////////////////////////////

#ifndef REALM_APP_CREDENTIALS_HPP
#define REALM_APP_CREDENTIALS_HPP

#include <string>

namespace realm::app {

// The username and password App logs in with at the token issuer
// (POST /token).
struct AppCredentials {
    static AppCredentials username_password(std::string username, std::string password);

    const std::string& username() const noexcept
    {
        return m_username;
    }
    const std::string& password() const noexcept
    {
        return m_password;
    }

    AppCredentials() = default;

private:
    AppCredentials(std::string username, std::string password);

    std::string m_username;
    std::string m_password;
};

} // namespace realm::app

#endif /* REALM_APP_CREDENTIALS_HPP */
