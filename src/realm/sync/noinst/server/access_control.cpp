#include <realm/sync/noinst/server/access_control.hpp>

#include <string_view>

using namespace realm;
using namespace realm::sync;

struct AccessControl::Impl final : public AccessToken::Verifier {
    util::Optional<PKey> m_public_key;

    Impl(util::Optional<PKey> public_key)
        : m_public_key(std::move(public_key))
    {
    }

    // Overriding members of AccessToken::Verifier
    bool verify(BinaryData access_token, BinaryData signature) const override final
    {
        REALM_ASSERT(m_public_key);
        return m_public_key->verify(access_token, signature); // Throws
    }
};

AccessControl::AccessControl(util::Optional<PKey> public_key)
    : m_impl(new Impl(std::move(public_key)))
{
}

AccessControl::~AccessControl() {}

util::Optional<AccessToken> AccessControl::verify_access_token(StringData signed_token,
                                                               AccessToken::ParseError* out_error) const
{
    AccessToken::ParseError error;
    AccessToken token;
    // For the purpose of testing, public key is allowed to be absent. When it
    // is absent, we set `out_error` to
    // `AccessToken::ParseError::invalid_signature` but still pass the parsed
    // token back to the caller.
    AccessToken::Verifier* verifier = nullptr;
    if (REALM_LIKELY(m_impl->m_public_key))
        verifier = &*m_impl;
    if (REALM_LIKELY(AccessToken::parse(signed_token, token, error, verifier))) {
        if (REALM_LIKELY(out_error)) {
            if (REALM_LIKELY(m_impl->m_public_key)) {
                *out_error = AccessToken::ParseError::none;
            }
            else {
                *out_error = AccessToken::ParseError::invalid_signature;
            }
        }
        return token;
    }
    if (out_error)
        *out_error = error;
    return util::none;
}

namespace {

// A token with a path is good for the Realm at that path and for every Realm below it: the token of an App's user
// names the App's path, and the App's partitions are the Realms below it. A token without a path is good for all.
bool token_covers(const AccessToken& token, const RealmFileIdent& realm_file) noexcept
{
    if (!token.path)
        return true;
    const RealmFileIdent& path = *token.path;
    if (realm_file.size() == path.size())
        return realm_file == path;
    return realm_file.size() > path.size() && realm_file.compare(0, path.size(), path) == 0 &&
           realm_file[path.size()] == '/';
}

// The access a token gives in a Realm it covers: that of the rule in its `realms` claim for the longest path that is
// the Realm's own or a parent of it, or else its `access`. Only rules at or below the token's path are looked at, so
// a rule cannot reach beyond the Realms the token covers.
std::uint_least32_t access_in(const AccessToken& token, std::string_view realm_file) noexcept
{
    if (token.realms.empty())
        return token.access;
    // A Realm's path starts with "/", and so does the token's
    const std::size_t lowest = token.path ? token.path->size() : 1;
    std::string_view path = realm_file;
    for (;;) {
        auto i = token.realms.find(path);
        if (i != token.realms.end())
            return i->second;
        auto slash = path.rfind('/');
        if (slash == std::string_view::npos || slash < lowest)
            return token.access;
        path = path.substr(0, slash);
    }
}

} // unnamed namespace

bool AccessControl::can(const AccessToken& token, Privilege permission,
                        const RealmFileIdent& realm_file) const noexcept
{
    return can(token, static_cast<unsigned int>(permission), realm_file);
}

bool AccessControl::can(const AccessToken& token, unsigned int mask, const RealmFileIdent& realm_file) const noexcept
{
    if (!token_covers(token, realm_file)) {
        return false;
    }
    return (access_in(token, realm_file) & mask) == mask;
}

AccessToken::Verifier& AccessControl::verifier() const noexcept
{
    return *m_impl;
}

// This is_admin() function is more complicated than it should be due to
// the current format of the tokens and behavior of ROS.
// This function can be simplified with new a token format.
bool AccessControl::is_admin(const AccessToken& token) const noexcept
{
    if (token.admin_field)
        return token.admin;

    if (!token.path)
        return true;

    // This will catch admins due to the way ROS makes access tokens.
    // It is not safe since it might be too liberal. This function will be
    // replaced as described above.
    if (token.access & (Privilege::ModifySchema | Privilege::SetPermissions))
        return true;

    return false;
}
