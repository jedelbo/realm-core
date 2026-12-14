#ifndef REALM_SYNC_ACCESS_TOKEN_HPP
#define REALM_SYNC_ACCESS_TOKEN_HPP

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <chrono>

#include <realm/util/optional.hpp>
#include <realm/string_data.hpp>
#include <realm/binary_data.hpp>

namespace realm {
namespace sync {

using UserIdent = std::string;
using AppIdent = std::string;
using SyncLabel = std::string;
using RealmFileIdent = std::string; // path

struct AccessToken {
    class Verifier;

    enum class ParseError {
        none = 0, // std::error_code compatibility
        invalid_base64,
        invalid_json,
        invalid_signature,
        invalid_jwt,
    };

    UserIdent identity;

    // If the admin_field is absent in the token, the token is of the old type.
    //
    // FIXME: Remove this field later.
    bool admin_field = false;
    bool admin = false;

    AppIdent app_id;

    // The label used for load balancing. It is only used by the server to
    // implement the LoadBalancing feature gating.
    util::Optional<SyncLabel> sync_label;

    /// The permissions encoded in the token are valid for the Realm at this
    /// path and for every Realm below it. If the access token is missing a
    /// 'path' field, they are presumed to be valid for ALL paths! I.e. the
    /// user is an admin or global listener. In lower case, as the sync server
    /// compares Realm paths in lower case.
    util::Optional<RealmFileIdent> path;

    /// The number of seconds since Jan 1 00:00:00 UTC 1970 (UNIX epoch)
    /// according to the Gregorian calendar, and while not taking leap seconds
    /// into account. This agrees with the definition of UNIX time. For example,
    /// 1483257600 means Jan 1 00:00:00 PST 2017.
    std::int_fast64_t timestamp = 0;
    std::int_fast64_t expires = 0;

    std::uint_least32_t access = 0; // bitfield, see sync::PrivilegeLevel

    /// The `realms` claim: the access in particular Realms and the Realms
    /// below them, which takes precedence over `access`. Each is a bitfield
    /// like `access`, and 0 refuses the Realm. For a Realm, the rule of the
    /// longest path that is the Realm's own or a parent of it applies, but
    /// only rules at or below `path` (see AccessControl::can()). The paths
    /// are in lower case, and a claim with two rules for one path, or for
    /// paths that differ only by case, makes the token invalid.
    std::map<RealmFileIdent, std::uint_least32_t, std::less<>> realms;

    /// The `token_use` claim, if present. realm-token-issuer sets it to
    /// "access" for access tokens and "refresh" for refresh tokens. Only
    /// tokens without it, or with "access", may be used to sync.
    util::Optional<std::string> token_use;

    bool expired(std::chrono::system_clock::time_point now) const noexcept;

    /// The time at which the token expires, or none if it never expires. An
    /// `expires` beyond what system_clock can represent is clamped to its
    /// range.
    std::optional<std::chrono::system_clock::time_point> expiry_time() const noexcept;

    static bool parseJWT(StringData signed_access_token, AccessToken&, ParseError&, Verifier* = nullptr);

    static bool parse(StringData signed_access_token, AccessToken&, ParseError&, Verifier* = nullptr);
};


class AccessToken::Verifier {
public:
    virtual bool verify(BinaryData access_token, BinaryData signature) const = 0;

protected:
    ~Verifier() = default;
};


// Implementation

inline std::optional<std::chrono::system_clock::time_point> AccessToken::expiry_time() const noexcept
{
    using time_point = std::chrono::system_clock::time_point;
    if (!expires)
        return std::nullopt;
    // Converting seconds to system_clock's (finer) duration would overflow
    constexpr auto max_seconds = std::chrono::floor<std::chrono::seconds>(time_point::max().time_since_epoch());
    constexpr auto min_seconds = std::chrono::ceil<std::chrono::seconds>(time_point::min().time_since_epoch());
    if (expires >= max_seconds.count())
        return time_point::max();
    if (expires <= min_seconds.count())
        return time_point::min();
    return time_point{std::chrono::seconds{expires}};
}

inline bool AccessToken::expired(std::chrono::system_clock::time_point now) const noexcept
{
    auto expiry = expiry_time();
    return expiry && now > *expiry;
}

} // namespace sync
} // namespace realm

#endif // REALM_SYNC_ACCESS_TOKEN_HPP
