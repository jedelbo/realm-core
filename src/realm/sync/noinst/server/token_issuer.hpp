// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#ifndef REALM_SYNC_TOKEN_ISSUER_HPP
#define REALM_SYNC_TOKEN_ISSUER_HPP

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <realm/sync/network/network.hpp>
#include <realm/sync/noinst/server/clock.hpp>
#include <realm/sync/noinst/server/crypto_server.hpp>
#include <realm/util/logger.hpp>

/// A small service that exchanges a username and password for a signed access
/// token accepted by sync::Server.
///
/// - Users are kept in a JSON file (see UserStore). Passwords are stored as
///   salted scrypt hashes, never in plain text.
/// - Each app (the client's AppConfig::app_id) has its Realms on the sync
///   server below "/<app id>", unless the user store maps the app to another
///   path: one Realm per partition (SyncConfig::partition), such as
///   "/<app id>/default". A user may only log in to the apps they have been
///   granted, and their tokens are only valid for that app's Realms. A user
///   granted all apps (an admin) may log in to any app.
/// - Each user granted an app has a private Realm in it, the partition
///   "users/<username>", with the access granted in the app. The other users
///   of the app may not use it, nor any other Realm below "users".
/// - Particular Realms of an app may also be granted on their own, with an
///   access that takes precedence over the app's, or none, which refuses the
///   Realm. A user granted only some Realms of an app may log in to it, and
///   use those Realms only.
/// - Tokens are RS256 JWTs signed with an RSA private key. The sync server is
///   given the matching public key.
/// - Access tokens are short-lived. Refresh tokens are long-lived and can only
///   be exchanged here for new access tokens; the sync server refuses them.
///
/// HTTP API (all responses are JSON):
///
///   POST /token      {"username": "...", "password": "...", "app_id": "..."}
///                    -> {"user_id", "access_token", "refresh_token", "token_type": "Bearer", "expires_in"}
///   POST /session    Authorization: Bearer <refresh token>
///                    -> {"access_token", "token_type": "Bearer", "expires_in"}
///   DELETE /session  Authorization: Bearer <refresh token>
///                    Revokes that refresh token. -> 204
///   GET /location    -> {"sync_route": "wss://..."}, the URL clients sync with
///
/// Errors are {"error": "..."}. A 401 or 403 also has "error_code", one of
/// Realm's ErrorCodes names, which App reports: InvalidPassword (401) for a
/// failed login, InvalidSession (401) for a refresh token that is not
/// accepted, and UserAppDomainMismatch (403) when the user has been granted
/// neither the app nor any of its Realms, at login or at refresh.
///
/// A refresh token is for the app it was issued for. It stops working when it
/// expires, when it is revoked, when its user is removed, or when its user's
/// password is changed. Taking away the user's grants for the app and its
/// Realms makes it fail with 403. Changes to the grants apply to the access
/// tokens issued after them.
namespace realm::sync::token_issuer {

struct InvalidInput : std::invalid_argument {
    using std::invalid_argument::invalid_argument;
};

/// scrypt cost parameters. The defaults (N=2^15, r=8, p=1) use 32 MiB of
/// memory and take on the order of 100 ms per hash.
struct ScryptParams {
    std::uint64_t N = 1 << 15;
    std::uint32_t r = 8;
    std::uint32_t p = 1;
};

/// Hashes `password` with a random salt. The result encodes the parameters,
/// salt and hash, as `scrypt$<log2 N>$<r>$<p>$<salt>$<hash>` (Base64).
std::string hash_password(std::string_view password, const ScryptParams& = {});

/// Returns true if `password` matches `encoded_hash` (as produced by
/// hash_password()). Malformed hashes never match. Runs in time independent
/// of where the hashes differ.
bool verify_password(std::string_view password, std::string_view encoded_hash);

/// Input validation shared by the user store and the HTTP service.
///
/// App ids follow the sync server's rules for a path segment: characters
/// from [A-Za-z0-9._-], not starting with "." and not ending with ".realm",
/// ".realm.lock", ".realm.management" or ".realm.state". An app's default path is
/// "/<app id>", and a path it is mapped to is a single segment too: the
/// Realms below an app's path are its partitions, so an app mapped below
/// another app's path would have its Realms among the other app's.
/// Usernames are path segments too, as a user's private Realm is the
/// partition "users/<username>".
bool is_valid_username(std::string_view);                    // 1-64 chars, a valid path segment
bool is_valid_app_id(std::string_view);                      // 1-64 chars, a valid path segment
bool is_valid_app_path(std::string_view);                    // "/" and a segment like an app id
bool is_acceptable_new_password(std::string_view);           // 8-1024 bytes
bool is_valid_access(const std::vector<std::string>&);       // non-empty subset of {"download", "upload"}
bool is_valid_realm_access(const std::vector<std::string>&); // the same, or empty (the Realm is refused)

/// The key under which a grant for all apps is stored. A user with such a
/// grant is an admin, and may log in to any app.
constexpr std::string_view g_all_apps = "*";

/// The partition below which the private Realms of an app's users are, one
/// per user: "users/<username>".
constexpr std::string_view g_private_realms = "users";

/// Every Realm granted on its own adds a rule to the user's access tokens,
/// and a client sends its token to the sync server in the first line of an
/// HTTP request, which is at most 8 KiB. So a user's Realm grants are limited
/// to this many bytes, counting the partition of each and 100 bytes for the
/// rest of its rule (see realm_grants_size()). That is about 30 Realms with
/// short partitions, such as "teams/red".
constexpr std::size_t g_max_realm_grants_size = 4096;

/// What the service knows about a user. This is all that is stored.
struct UserRecord {
    using Grants = std::map<std::string, std::vector<std::string>, std::less<>>;

    std::string password_hash;
    // The apps the user may log in to, each with the access granted in it
    // ("download" and/or "upload"). A grant under g_all_apps applies to every
    // app that has no grant of its own.
    Grants apps;
    // Realms granted on their own, by app id (or g_all_apps, for every app)
    // and partition, each with the access granted in it, which may be none.
    std::map<std::string, Grants, std::less<>> realms;

    /// The access the user has in `app_id` as a whole, or nullptr if they
    /// have not been granted it (but maybe some of its Realms).
    const std::vector<std::string>* access_to(std::string_view app_id) const;
};

/// The size that the Realm grants of `user` count against
/// g_max_realm_grants_size.
std::size_t realm_grants_size(const UserRecord& user);

/// The Realms an access token is good for, and the access it gives in them:
/// its `path`, `access` and `realms` claims.
struct TokenScope {
    /// The path of the app's Realms. The token is good for the Realms below
    /// it only.
    std::string path;
    /// The access in the app's Realms. Empty if the user has only been
    /// granted some of them.
    std::vector<std::string> access;
    /// The access in particular Realms and the Realms below them, by path,
    /// which takes precedence over `access`. Empty access refuses the Realm.
    UserRecord::Grants realms;
};

/// The set of users that may obtain tokens, persisted as a JSON file.
class UserStore {
public:
    /// Loads the store from `file`. A missing file gives an empty store.
    /// Throws InvalidInput if the file is malformed.
    static UserStore load(const std::string& file);

    /// Writes the store to `file`, replacing it atomically. The file is
    /// created readable and writable by the owner only.
    void save(const std::string& file) const;

    /// Adds a user without any grants, or sets the password of an existing
    /// user, keeping their grants. Throws InvalidInput if any argument is
    /// invalid, or if the name differs from another user's only by case.
    void set_password(std::string_view name, std::string_view password, const ScryptParams& = {});

    /// Returns false if there was no such user.
    bool remove_user(std::string_view name);

    /// Grants the user `access` in `app_id`, or in every app if `app_id` is
    /// g_all_apps, replacing an earlier grant for it. Throws InvalidInput if
    /// there is no such user, any argument is invalid, or `app_id` differs
    /// only by case from another app (see find_app_case_twin()).
    void grant(std::string_view name, std::string_view app_id, std::vector<std::string> access);

    /// Takes away the user's grant for `app_id` (or for all apps). Returns
    /// false if they had none. Throws InvalidInput if there is no such user.
    /// Their grants of particular Realms of the app stay.
    bool revoke(std::string_view name, std::string_view app_id);

    /// Grants the user `access` in the Realm `partition` of `app_id` (or of
    /// every app, if `app_id` is g_all_apps) and the Realms below it,
    /// replacing an earlier grant for it. `access` may be empty, which
    /// refuses the Realm even to a user granted the app. Throws InvalidInput
    /// if there is no such user, any argument is invalid, `app_id` differs
    /// only by case from another app (see find_app_case_twin()), `partition`
    /// differs only by case from another of the user's grants for `app_id`
    /// (the sync server would take them for the same Realm), or the user's
    /// Realm grants would exceed g_max_realm_grants_size.
    void grant_realm(std::string_view name, std::string_view app_id, std::string_view partition,
                     std::vector<std::string> access);

    /// Takes away the user's grant for the Realm `partition` of `app_id` (or
    /// of every app). Returns false if they had none. Throws InvalidInput if
    /// there is no such user.
    bool revoke_realm(std::string_view name, std::string_view app_id, std::string_view partition);

    /// What a token of the user's for `app_id` is good for, or nullopt if
    /// the user may not log in to the app: they have been granted neither the
    /// app nor any of its Realms. A user granted the app gets their private
    /// Realm, "<app path>/users/<name>", with the access they have in the
    /// app, and the other Realms below "<app path>/users" are refused. The
    /// user's grants of particular Realms come after, those of the app taking
    /// precedence over those for every app.
    ///
    /// The paths are in lower case, as the sync server compares Realm paths
    /// in lower case. So, for a users file written by hand: a user whose name
    /// differs from another's only by case gets no private Realm, as the two
    /// would be the same Realm; grants of one app whose partitions differ only
    /// by case refuse the Realm; and no one may log in to an app whose id
    /// differs from another's only by case.
    std::optional<TokenScope> scope_for(std::string_view name, std::string_view app_id) const;

    const UserRecord* find(std::string_view name) const;

    /// Another user whose name differs from `name` only by case (ASCII), or
    /// null if there is none. set_password() refuses to create such a user,
    /// but a users file may have been written by hand.
    const std::string* find_case_twin(std::string_view name) const;

    /// Another app whose id differs from `app_id` only by case, among the
    /// apps granted, or Realms of which are granted, to any user, or that are
    /// mapped to a path; or null if there is none. Such apps would share
    /// their Realms, as the sync server compares Realm paths in lower case,
    /// so grant(), grant_realm() and map_app() refuse to make one, and
    /// scope_for() refuses to let anyone log in to one.
    const std::string* find_app_case_twin(std::string_view app_id) const;

    const std::map<std::string, UserRecord, std::less<>>& users() const noexcept
    {
        return m_users;
    }

    /// Keeps the Realms of `app_id` below `path` on the sync server instead
    /// of below "/<app id>". Several apps may share a path, and so their
    /// Realms. The path is kept in lower case, as the sync server compares
    /// Realm paths in lower case. Throws InvalidInput if either argument is
    /// invalid, or `app_id` differs only by case from another app (see
    /// find_app_case_twin()).
    void map_app(std::string_view app_id, std::string_view path);

    /// Returns false if the app had no mapping.
    bool unmap_app(std::string_view app_id);

    /// The path below which the sync server keeps the Realms of `app_id`.
    std::string app_path(std::string_view app_id) const;

    /// Apps whose Realms are not below "/<app id>", and where they are.
    const std::map<std::string, std::string, std::less<>>& app_paths() const noexcept
    {
        return m_app_paths;
    }

private:
    void refuse_app_case_twin(std::string_view app_id) const;

    std::map<std::string, UserRecord, std::less<>> m_users;
    std::map<std::string, std::string, std::less<>> m_app_paths;
};

/// Creates an RS256 access token for `username` in `app_id`, with the claims
/// `token_use` ("access"), `sub`, `app_id`, `path` (the sync server accepts
/// the token for the Realms below it), `access`, `realms` (if there are any
/// rules), `iat` and `exp`, the claims of `scope` being those of a TokenScope.
std::string issue_token(const PKey& private_key, std::string_view username, std::string_view app_id,
                        const TokenScope& scope, std::chrono::system_clock::time_point now, std::chrono::seconds ttl);

/// Identifies the password a refresh token was issued under, without
/// revealing anything about it. Changes whenever the password is set, even to
/// the same password, because the hash is salted.
std::string credential_fingerprint(const UserRecord& user);

/// Creates an RS256 refresh token for `user` in `app_id` with the claims
/// `token_use` ("refresh"), `sub`, `app_id`, `jti` (random), `cred`
/// (credential_fingerprint()), `iat` and `exp`. It has no `access` or `path`
/// claims.
std::string issue_refresh_token(const PKey& private_key, std::string_view username, std::string_view app_id,
                                const UserRecord& user, std::chrono::system_clock::time_point now,
                                std::chrono::seconds ttl);

struct RefreshTokenClaims {
    std::string username;
    std::string app_id;
    std::string id;           // jti
    std::string credential;   // cred
    std::int64_t expires = 0; // exp, seconds since the epoch
};

/// Checks the signature, `token_use` and expiry of a refresh token issued
/// with `key`. Does not check revocation, or whether the user still exists
/// with the same password. Returns nullopt if the token is not acceptable.
std::optional<RefreshTokenClaims> verify_refresh_token(const PKey& key, std::string_view token,
                                                       std::chrono::system_clock::time_point now);

/// Returns the sync route for a sync server URL given as ws://host[:port][/path]
/// or wss://..., adding the path "/realm-sync" if there is none. Throws
/// InvalidInput for anything else.
std::string sync_route_from_url(std::string_view url);


class TokenService {
public:
    struct Config {
        std::shared_ptr<util::Logger> logger;

        std::string listen_address = "127.0.0.1";
        std::string listen_port = "8080"; // empty: let the OS choose

        /// Lifetime of issued access tokens.
        std::chrono::seconds token_ttl{30 * 60};

        /// Lifetime of issued refresh tokens. A client that has not refreshed
        /// within this time must log in with its password again.
        std::chrono::seconds refresh_token_ttl{30 * 24 * 3600};

        /// Returned by GET /location (see sync_route_from_url()). If empty,
        /// GET /location answers 404.
        std::string sync_route;

        /// If set, the file the user store was loaded from. The service reads
        /// it again whenever it has changed, so that users added, removed or
        /// given a new password take effect without a restart. If the file
        /// cannot be read, the service keeps the users it has.
        std::string users_file;

        /// If set, revoked refresh tokens are kept in this file, so that they
        /// stay revoked across restarts. Entries are dropped once the token
        /// has expired.
        std::string revocation_file;

        /// Passwords travel to this service, so it only serves plain HTTP on
        /// a loopback address (for use behind a TLS-terminating proxy), unless
        /// TLS is configured or `allow_insecure_http` is set.
        std::string tls_certificate_path;
        std::string tls_private_key_path;
        bool allow_insecure_http = false;

        /// After this many failed logins for a user, further attempts for
        /// that user fail for `lockout_duration`, without checking the
        /// password.
        unsigned max_failed_logins = 5;
        std::chrono::seconds lockout_duration{60};

        /// Optional clock for tests. Defaults to the system clock.
        const Clock* clock = nullptr;
    };

    /// `private_key` must contain the private part (PKey::load_private()).
    TokenService(UserStore, PKey private_key, Config);
    ~TokenService();

    /// Binds the listening socket. Throws on failure, or if the configuration
    /// would serve passwords over plain HTTP on a non-loopback address.
    void start();

    network::Endpoint listen_endpoint() const;

    /// Runs the event loop until stop() is called. At most one thread may
    /// call run() at a time.
    void run();

    /// May be called from any thread.
    void stop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace realm::sync::token_issuer

#endif // REALM_SYNC_TOKEN_ISSUER_HPP
