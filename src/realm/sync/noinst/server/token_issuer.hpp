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
/// - Tokens are RS256 JWTs signed with an RSA private key. The sync server is
///   given the matching public key.
/// - The service listens for `POST /token` with a JSON body
///   `{"username": "...", "password": "..."}` and replies with
///   `{"access_token": "...", "token_type": "Bearer", "expires_in": N}`.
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
bool is_valid_username(std::string_view);            // 1-64 chars of [A-Za-z0-9._-]
bool is_valid_realm_path(std::string_view);          // "/seg/seg", segs of [A-Za-z0-9._-], no "." or ".."
bool is_acceptable_new_password(std::string_view);   // 8-1024 bytes
bool is_valid_access(const std::vector<std::string>&); // non-empty subset of {"download", "upload"}

/// What the service knows about a user. This is all that is stored.
struct UserRecord {
    std::string password_hash;
    std::vector<std::string> access; // "download" and/or "upload"
    // The only Realm path the user's tokens are valid for. If empty, tokens
    // are valid for every path, and the sync server treats them as admin.
    std::optional<std::string> path;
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

    /// Adds or replaces a user. Throws InvalidInput if any argument is
    /// invalid. `path` must be set unless `all_paths` is true.
    void set_user(std::string_view name, std::string_view password, std::vector<std::string> access,
                  std::optional<std::string> path, const ScryptParams& = {});

    /// Returns false if there was no such user.
    bool remove_user(std::string_view name);

    const UserRecord* find(std::string_view name) const;

    const std::map<std::string, UserRecord, std::less<>>& users() const noexcept
    {
        return m_users;
    }

private:
    std::map<std::string, UserRecord, std::less<>> m_users;
};

/// Creates an RS256 JWT for `user` with the claims `sub`, `access`, `path`
/// (if any), `iat` and `exp`.
std::string issue_token(const PKey& private_key, std::string_view username, const UserRecord& user,
                        std::chrono::system_clock::time_point now, std::chrono::seconds ttl);


class TokenService {
public:
    struct Config {
        std::shared_ptr<util::Logger> logger;

        std::string listen_address = "127.0.0.1";
        std::string listen_port = "8080"; // empty: let the OS choose

        /// Lifetime of issued tokens.
        std::chrono::seconds token_ttl{30 * 60};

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
