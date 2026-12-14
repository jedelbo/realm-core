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

#ifndef REALM_APP_HPP
#define REALM_APP_HPP

#include <realm/object-store/sync/app_config.hpp>
#include <realm/object-store/sync/app_credentials.hpp>
#include <realm/object-store/sync/generic_network_transport.hpp>
#include <realm/object-store/sync/subscribable.hpp>
#include <realm/object-store/sync/sync_user.hpp>
#include <realm/sync/config.hpp>
#include <realm/util/checked_mutex.hpp>
#include <realm/util/functional.hpp>

#include <unordered_map>

namespace realm {
class SyncSession;
class SyncManager;
class SyncFileManager;

namespace app {

class App;
class MetadataStore;
class User;

typedef std::shared_ptr<App> SharedApp;

/// Logs users in at realm-token-issuer and owns the SyncManager that their
/// sessions run in.
///
/// All requests go to AppConfig::base_url, the issuer's URL:
///   GET /location     the sync server's URL, fetched before the first request
///   POST /token       log in with a username and password
///   POST /session     a new access token, with the refresh token as bearer
///   DELETE /session   revoke the refresh token
class App : public std::enable_shared_from_this<App>, public Subscribable<App> {
    struct Private {};

public:
    // MARK: - App Initialization

    enum class CacheMode {
        Enabled, // Return a cached app instance if one was previously generated for `config`'s app_id+base_url combo,
        Disabled // Bypass the app cache; return a new app instance.
    };

    /// Get a shared pointer to a configured App instance. AppConfig::base_url
    /// must be set.
    static SharedApp get_app(CacheMode mode, const AppConfig& config);

    /// Return a cached app instance if one was previously generated for the `app_id`+`base_url` combo using
    /// `App::get_app()`.
    /// If base_url is not provided, and there are multiple cached apps with the same app_id but different base_urls,
    /// then a non-determinstic one will be returned.
    ///
    /// Prefer using `App::get_app()` or populating `base_url` to avoid the non-deterministic behavior.
    static SharedApp get_cached_app(const std::string& app_id,
                                    const std::optional<std::string>& base_url = std::nullopt);

    /// Clear the cache used for `get_app(CacheMode::Enable)` and `get_cached_app()`.
    static void clear_cached_apps();

    explicit App(Private, const AppConfig& config);
    App(App&&) noexcept = delete;
    App& operator=(App&&) noexcept = delete;
    ~App();

    const AppConfig& config() const
    {
        return m_config;
    }

    const std::string& app_id() const noexcept
    {
        return m_config.app_id;
    }

    // MARK: - Other objects owned by App
    const std::shared_ptr<SyncManager>& sync_manager() const
    {
        return m_sync_manager;
    }

    // MARK: - User Management

    /// Get the last used user.
    std::shared_ptr<User> current_user() REQUIRES(!m_user_mutex);
    /// Get the user object for the given `user_id` if a user with that id is logged in, or nullptr if not.
    std::shared_ptr<User> get_existing_logged_in_user(std::string_view user_id) REQUIRES(!m_user_mutex);
    /// Get all users.
    std::vector<std::shared_ptr<User>> all_users() REQUIRES(!m_user_mutex);
    /// Set the current user to the given one. The user must be logged in and have been obtained from this `App`
    /// instance.
    void switch_user(const std::shared_ptr<User>& user) REQUIRES(!m_user_mutex);

    /// Log in a user and asynchronously retrieve a user object.
    /// If the log in completes successfully, the completion block will be called, and a
    /// `User` representing the logged-in user will be passed to it. This user object
    /// can be used to open `Realm`s and retrieve `SyncSession`s. Otherwise, the
    /// completion block will be called with an error: InvalidPassword if the
    /// issuer rejected the credentials.
    ///
    /// @param credentials An `AppCredentials` object representing the user to log in.
    /// @param completion A callback block to be invoked once the log in completes.
    void log_in_with_credentials(
        const AppCredentials& credentials,
        util::UniqueFunction<void(const std::shared_ptr<User>&, std::optional<AppError>)>&& completion)
        REQUIRES(!m_route_mutex, !m_user_mutex);

    /// Logout the current user.
    void log_out(util::UniqueFunction<void(std::optional<AppError>)>&&) REQUIRES(!m_route_mutex, !m_user_mutex);

    /// Gets a new access token for the user.
    /// @param user The user you want to refresh
    /// @param update_location If true, the location metadata will be updated before refresh
    void refresh_custom_data(const std::shared_ptr<User>& user, bool update_location,
                             util::UniqueFunction<void(std::optional<AppError>)>&& completion)
        REQUIRES(!m_route_mutex);
    void refresh_custom_data(const std::shared_ptr<User>& user,
                             util::UniqueFunction<void(std::optional<AppError>)>&& completion)
        REQUIRES(!m_route_mutex);

    /// Log out the given user if they are not already logged out. This
    /// revokes the user's refresh token at the issuer.
    void log_out(const std::shared_ptr<User>& user, util::UniqueFunction<void(std::optional<AppError>)>&& completion)
        REQUIRES(!m_route_mutex);

    /// Logs out and removes the provided user.
    /// This invokes logout on the server.
    /// @param user the user to remove
    /// @param completion Will return an error if the user is not found or the http request failed.
    void remove_user(const std::shared_ptr<User>& user,
                     util::UniqueFunction<void(std::optional<AppError>)>&& completion)
        REQUIRES(!m_route_mutex, !m_user_mutex);

    /// Creates a fake user with the provided access and refresh tokens. No validation is done to ensure that the
    /// credentials are actually valid and as such, this should only be used for testing purposes.
    /// @param user_id The id of the user that will be created
    /// @param access_token The access token of the user
    /// @param refresh_token The refresh token of the user
    std::shared_ptr<User> create_fake_user_for_testing(const std::string& user_id, const std::string& access_token,
                                                       const std::string& refresh_token) REQUIRES(!m_user_mutex);

    // MARK: - Token issuer

    /// Get the current base URL of the token issuer.
    /// If an update_base_url() operation is currently in progress, this value will not be
    /// updated with the new value until that operation is complete.
    /// @return String containing the current base url value
    std::string get_base_url() const REQUIRES(!m_route_mutex);

    /// Update the base URL after the app has been created. The location info will be retrieved
    /// using the provided base URL. If this operation fails, the app will continue to use the original base URL and
    /// the error will be provided to the completion callback. If the operation is successful, the app and sync
    /// client will use the new location info for future connections.
    /// NOTE: If another App operation is started while this function is in progress, that request will use the
    ///       original base URL location information.
    /// @param base_url The new base URL of the token issuer. Must not be empty.
    /// @param completion A callback block to be invoked once the location update completes.
    void update_base_url(std::string_view base_url, util::UniqueFunction<void(util::Optional<AppError>)>&& completion)
        REQUIRES(!m_route_mutex);

    // MARK: - Sync

    // Immediately close all open sync sessions for all cached apps.
    // Used by JS SDK to ensure no sync clients remain open when a developer
    // reloads an app (#5411).
    static void close_all_sync_sessions();

    // Get the default path for a Realm for the given configuration.
    // The default value is `<rootDir>/<appId>/<userId>/<partitionValue>.realm`.
    // If the file cannot be created at this location, for example due to path length restrictions,
    // this function may pass back `<rootDir>/<hashedFileName>.realm`
    std::string path_for_realm(const SyncConfig& config,
                               std::optional<std::string> custom_file_name = std::nullopt) const;

    // Attempt to perform all pending file actions for the given path. Returns
    // true if any were performed.
    bool immediately_run_file_actions(std::string_view realm_path);

private:
    const AppConfig m_config;

    static SharedApp make_app(const AppConfig& config);

    util::CheckedMutex m_route_mutex;
    // The token issuer's URL, from config.base_url or update_base_url(). All
    // requests go there.
    std::string m_base_url GUARDED_BY(m_route_mutex);
    // If false, the location info will be updated upon the next request
    bool m_location_updated GUARDED_BY(m_route_mutex) = false;

    const uint64_t m_request_timeout_ms;
    std::unique_ptr<SyncFileManager> m_file_manager;
    std::unique_ptr<MetadataStore> m_metadata_store;
    std::shared_ptr<SyncManager> m_sync_manager;
    std::shared_ptr<util::Logger> m_logger_ptr;

    /// m_logger_ptr is not set until the first call to one of these functions.
    /// If configure() not been called, a logger will not be available yet.
    /// @returns true if the logger was set, otherwise false.
    bool init_logger();
    /// These helpers prevent all the checks for if(m_logger_ptr) throughout the
    /// code.
    template <class... Params>
    void log_debug(const char* message, Params&&... params);
    template <class... Params>
    void log_error(const char* message, Params&&... params);

    /// Refreshes the access token for a specified `User`
    /// @param completion Passes an error should one occur.
    /// @param update_location If true, the location metadata will be updated before refresh
    void refresh_access_token(const std::shared_ptr<User>& user, bool update_location,
                              util::UniqueFunction<void(std::optional<AppError>)>&& completion)
        REQUIRES(!m_route_mutex);

    /// The completion type for all intermediate operations which occur before performing the original request
    using IntermediateCompletion = util::UniqueFunction<void(std::unique_ptr<Request>&&, const Response&)>;

    /// The URL of the issuer endpoint `path`, e.g. "/token"
    std::string url_for_path(const std::string& path) const REQUIRES(!m_route_mutex);

    /// Request the location information from the issuer if it has not been processed yet. If
    /// a new hostname is provided, the location will be requested from it.
    /// @param completion The callback that will be called with the error on failure or empty on success
    /// @param new_hostname The new base URL to request the location from
    void request_location(util::UniqueFunction<void(std::optional<app::AppError>)>&& completion,
                          std::optional<std::string>&& new_hostname) REQUIRES(!m_route_mutex);

    /// Update the location metadata from the location response
    /// @param response The response returned from the location request
    /// @param base_url The base URL the location was requested from
    /// @return std::nullopt if the updated was successful, otherwise an AppError with the error
    std::optional<AppError> update_location(const Response& response, const std::string& base_url)
        REQUIRES(!m_route_mutex);

    /// Update the location and then send the request
    /// @param request The original request object that needs to be sent after the update
    /// @param completion The original completion object that will be called with the response to the request
    void update_location_and_resend(std::unique_ptr<Request>&& request, IntermediateCompletion&& completion)
        REQUIRES(!m_route_mutex);

    /// Performs a request to the token issuer.
    /// @param request The request to be performed
    /// @param completion Returns the response from the server
    /// @param update_location Force the location metadata to be updated prior to sending the request
    void do_request(std::unique_ptr<Request>&& request, IntermediateCompletion&& completion,
                    bool update_location = false) REQUIRES(!m_route_mutex);

    std::unique_ptr<Request> make_request(HttpMethod method, std::string&& url, const std::shared_ptr<User>& user,
                                          RequestTokenType, std::string&& body) const;

    bool verify_user_present(const std::shared_ptr<User>& user) const REQUIRES(m_user_mutex);

    void emit_change_to_subscribers() REQUIRES(!m_user_mutex);

    // UserProvider implementation
    friend class User;

    util::CheckedMutex m_user_mutex;
    mutable std::unordered_map<std::string, User*> m_users GUARDED_BY(m_user_mutex);
    User* m_current_user GUARDED_BY(m_user_mutex) = nullptr;

    void register_sync_user(User& sync_user) REQUIRES(m_user_mutex);
    void unregister_sync_user(User& user) REQUIRES(!m_user_mutex);

    // user helpers
    std::shared_ptr<User> get_user_for_id(const std::string& user_id) REQUIRES(m_user_mutex);
    void user_data_updated(const std::string& user_id) REQUIRES(m_user_mutex);
    void log_out(const std::shared_ptr<User>& user, SyncUser::State new_state,
                 util::UniqueFunction<void(std::optional<AppError>)>&& completion) REQUIRES(!m_route_mutex);
};

} // namespace app
} // namespace realm

#endif /* REALM_APP_HPP */
