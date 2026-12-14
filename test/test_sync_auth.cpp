#include <thread>
#include <mutex>
#include <condition_variable>

#include <realm/binary_data.hpp>
#include <realm/util/base64.hpp>
#include <realm/sync/noinst/server/crypto_server.hpp>
#include <realm/sync/client.hpp>
#include <realm/sync/noinst/server/access_token.hpp>
#include <realm/sync/noinst/server/access_control.hpp>

#include "test.hpp"

using namespace realm;
using namespace realm::util;
using namespace realm::sync;

namespace {

#if !REALM_MOBILE

TEST(Sync_Auth_JWTAccessToken)
{
    AccessToken tok;
    AccessToken::ParseError error = AccessToken::ParseError::none;

    PKey pk1 = PKey::load_public(test_util::get_test_resource_path() + "test_pubkey2.pem");
    AccessControl ctrl(std::move(pk1));

    AccessToken::Verifier& verifier = ctrl.verifier();
    auto exampleJWT =
        "eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9."
        "eyJhcHBJZCI6ImlvLnJlYWxtLkF1dGgiLCJhY2Nlc3MiOlsiZG93bmxvYWQiLCJ1cGxvYWQiXSwic3ViIjoiZGYyZjE4NjBjMTk1MjFiYjk0"
        "NjM0OTRjOTI1MTYyZjciLCJwYXRoIjoiL2RlZmF1bHQvX19wYXJ0aWFsL2RmMmYxODYwYzE5NTIxYmI5NDYzNDk0YzkyNTE2MmY3LzBlYzNj"
        "NjdlMTFjNzFkYmU1ZTgzYmZiNDE3MTViZmJlMGQ5ODNmODYiLCJzeW5jX2xhYmVsIjoiZGVmYXVsdCIsInNhbHQiOiIyY2FmZjhlMCIsImlh"
        "dCI6MTU2NDczNzY1NiwiZXhwIjo0NzIwNDExNjE1LCJhdWQiOiJyZWFsbSIsImlzcyI6InJlYWxtIiwianRpIjoiYmM3MTlkY2ItOTA2Ny00"
        "ZTQ4LWI1NmItYTQ3MzMxZDNmZDgxIn0.SGFUR8A-"
        "XXn2i7LFGcWuUlrfcPgUYRj58ZClZrjsW7NSiE1tI5zZSbrEL7vyTPtwbMbMe1qMgdoB1ZdSzt-HAB9RCIrRk40XlHw7flb8jk_"
        "q0hdqPnKbxEMz9wWzzUGOshXj2Yso1NVEX0q04k-ndpAODtuMDiU5T_3vF1czUFA-WXOMDr9dpX_Wn8KeEO0uOvb4_1AvDM_"
        "wK3RF5D9IsJGuvE2Sqbq5j2DPGCgTkBsTcKJPQPcgEDC270nSb9SfitzLEzxoQbhF9M82MQJqhfj4ZThImG6ed7hjUIqdgBFuyBQ4WaMQgPD"
        "vA5KRPYymC5owAHBmGht9wpUFzAbnBg";
    auto result = AccessToken::parseJWT(StringData(exampleJWT), tok, error, &verifier);

    CHECK(result);
    CHECK(error == AccessToken::ParseError::none);
    CHECK_EQUAL(tok.expires, 4720411615);
    CHECK_EQUAL(tok.identity, "df2f1860c19521bb9463494c925162f7");
    CHECK_EQUAL(tok.sync_label, "default");
}


// A token without a signature must be rejected, not crash the verifier.
TEST(Sync_Auth_EmptySignatureIsRejected)
{
    PKey pk = PKey::load_public(test_util::get_test_resource_path() + "test_pubkey.pem");
    AccessControl ctrl(std::move(pk));

    // {"identity":"x","access":["download","upload"]}
    const char payload[] = "eyJpZGVudGl0eSI6IngiLCJhY2Nlc3MiOlsiZG93bmxvYWQiLCJ1cGxvYWQiXX0=";
    for (std::string token : {std::string(payload), std::string(payload) + ":",
                              std::string("eyJhbGciOiJSUzI1NiJ9.") + payload + "."}) {
        AccessToken::ParseError error = AccessToken::ParseError::none;
        auto result = ctrl.verify_access_token(token, &error);
        CHECK_NOT(result);
        CHECK(error == AccessToken::ParseError::invalid_signature);
    }
}


// The token of an App's user names the App's path, and the App's partitions
// are the Realms below it.
TEST(Sync_Auth_TokenPathCoversTheRealmsBelowIt)
{
    AccessControl ctrl(util::none);
    AccessToken token;
    token.path = RealmFileIdent("/notes");
    token.access = Privilege::Download | Privilege::Upload;

    CHECK(ctrl.can(token, Privilege::Download, "/notes"));
    CHECK(ctrl.can(token, Privilege::Upload, "/notes/default"));
    CHECK(ctrl.can(token, Privilege::Download, "/notes/teams/red"));
    CHECK(ctrl.can(token, Privilege::Download | Privilege::Upload, "/notes/default"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/notes2"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/notes2/default"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/note"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/diary/default"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, ""));

    // The token's access applies below its path too
    token.access = std::uint_least32_t(Privilege::Download);
    CHECK(ctrl.can(token, Privilege::Download, "/notes/default"));
    CHECK_NOT(ctrl.can(token, Privilege::Upload, "/notes/default"));

    // A token without a path is good for every Realm
    token.path = util::none;
    CHECK(ctrl.can(token, Privilege::Download, "/diary/default"));
}


// The `realms` claim gives the access in particular Realms and the Realms
// below them, taking precedence over `access`: the rule of the longest path
// that is the Realm's own or a parent of it applies.
TEST(Sync_Auth_TokenRealmRules)
{
    AccessControl ctrl(util::none);
    const std::uint_least32_t read_write = Privilege::Download | Privilege::Upload;
    const std::uint_least32_t read = 0 | Privilege::Download;
    AccessToken token;
    token.path = RealmFileIdent("/notes");
    token.access = read_write;
    token.realms = {{"/notes/users", 0}, {"/notes/users/alice", read_write}, {"/notes/teams/red", read}};

    // A Realm without a rule of its own or of a parent has the token's access
    CHECK(ctrl.can(token, read_write, "/notes/default"));
    CHECK(ctrl.can(token, read_write, "/notes/teams/blue"));
    CHECK(ctrl.can(token, read_write, "/notes/users2"));
    // The longest of the matching rules applies, and no access refuses the Realm
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/notes/users"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/notes/users/bob"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/notes/users/bob/drafts"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/notes/users/alice2"));
    CHECK(ctrl.can(token, read_write, "/notes/users/alice"));
    CHECK(ctrl.can(token, read_write, "/notes/users/alice/drafts"));
    // A rule may give less than the token's access
    CHECK(ctrl.can(token, Privilege::Download, "/notes/teams/red"));
    CHECK_NOT(ctrl.can(token, Privilege::Upload, "/notes/teams/red"));
    CHECK_NOT(ctrl.can(token, Privilege::Upload, "/notes/teams/red/drafts"));
    // or more
    token.access = read;
    CHECK(ctrl.can(token, Privilege::Upload, "/notes/users/alice"));
    CHECK_NOT(ctrl.can(token, Privilege::Upload, "/notes/default"));
    // A token without access in the app's Realms gives access by its rules only
    token.access = 0;
    CHECK(ctrl.can(token, Privilege::Download, "/notes/teams/red"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/notes/default"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/notes"));

    // Rules do not reach beyond the token's path, but one for the path itself applies
    token.access = read_write;
    token.realms = {{"/", read_write}, {"/diary", read_write}, {"/notes", 0}};
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/diary"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/diary/default"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/notes/default"));
    CHECK_NOT(ctrl.can(token, Privilege::Download, "/notes"));

    // Without a path, the rules apply to every Realm
    token.path = util::none;
    token.realms = {{"/diary", read}};
    CHECK(ctrl.can(token, read_write, "/notes/default"));
    CHECK(ctrl.can(token, Privilege::Download, "/diary/default"));
    CHECK_NOT(ctrl.can(token, Privilege::Upload, "/diary/default"));
}


TEST(Sync_Auth_TokenRealmsClaimIsParsed)
{
    // Without a verifier, a token in the old format is just the Base64 of its claims
    auto parse = [](const std::string& claims, AccessToken& token) {
        std::string encoded(util::base64_encoded_size(claims.size()), '\0');
        encoded.resize(util::base64_encode({claims.data(), claims.size()}, {encoded.data(), encoded.size()}));
        AccessToken::ParseError error = AccessToken::ParseError::none;
        return AccessToken::parse(encoded, token, error, nullptr);
    };
    const std::uint_least32_t read_write = Privilege::Download | Privilege::Upload;

    {
        AccessToken token;
        CHECK(parse(R"({"path": "/notes", "access": ["download", "upload"],
                        "realms": {"/notes/users": [], "\/notes\/users\/alice": ["download", "upload"],
                                   "/notes/teams/red": ["download", "other"]},
                        "later": {"nested": [1, {"a": []}]}, "sub": "alice"})",
                    token));
        CHECK(token.path == util::Optional<RealmFileIdent>("/notes"));
        CHECK_EQUAL(token.access, read_write);
        CHECK_EQUAL(token.identity, "alice");
        CHECK_EQUAL(token.realms.size(), 3);
        CHECK((token.realms == decltype(token.realms){{"/notes/users", 0},
                                                      {"/notes/users/alice", read_write},
                                                      {"/notes/teams/red", 0 | Privilege::Download}}));
    }
    {
        // An empty claim, and none
        AccessToken token;
        CHECK(parse(R"({"path": "/notes", "access": [], "realms": {}})", token));
        CHECK(token.realms.empty());
        CHECK_EQUAL(token.access, 0);
        CHECK(parse(R"({"path": "/notes"})", token));
        CHECK(token.realms.empty());
    }
    {
        // Paths are in lower case, as the sync server compares Realm paths
        AccessToken token;
        CHECK(parse(R"({"path": "/Notes", "realms": {"/Notes/Teams/Red": ["download"]}})", token));
        CHECK(token.path == util::Optional<RealmFileIdent>("/notes"));
        CHECK((token.realms == decltype(token.realms){{"/notes/teams/red", 0 | Privilege::Download}}));
    }
    // A malformed claim makes the token unusable, as do two rules for one
    // Realm, also when their paths differ only by case
    for (const char* claims : {R"({"realms": []})", R"({"realms": {"/notes": "download"}})",
                               R"({"realms": {"/notes": [["download"]]}})", R"({"realms": {"/notes": {}}})",
                               R"({"realms": "/notes"})", R"({"realms": {"/notes/a": ["download"], "/notes/a": []}})",
                               R"({"realms": {"/notes/a": ["download"], "/notes/A": []}})"}) {
        AccessToken token;
        CHECK_NOT(parse(claims, token));
    }
}


TEST(Sync_Auth_TokenExpiryBeyondTheClocksRange)
{
    auto parse = [](const std::string& claims, AccessToken& token) {
        std::string encoded(util::base64_encoded_size(claims.size()), '\0');
        encoded.resize(util::base64_encode({claims.data(), claims.size()}, {encoded.data(), encoded.size()}));
        AccessToken::ParseError error = AccessToken::ParseError::none;
        return AccessToken::parse(encoded, token, error, nullptr);
    };
    using time_point = std::chrono::system_clock::time_point;
    const auto now = time_point{std::chrono::seconds{2000000000}};

    // Later than system_clock can represent (in nanoseconds, the year 2262),
    // and later than an int64 can hold
    for (const char* claims : {R"({"exp": 100000000000})", R"({"exp": 1e300})"}) {
        AccessToken token;
        CHECK(parse(claims, token));
        CHECK(token.expiry_time() == time_point::max());
        CHECK_NOT(token.expired(now));
        CHECK_NOT(token.expired(time_point::max()));
    }
    {
        AccessToken token;
        CHECK(parse(R"({"exp": 1e300})", token));
        CHECK_EQUAL(token.expires, std::numeric_limits<std::int_fast64_t>::max());
    }
    // Long before
    for (const char* claims : {R"({"exp": -100000000000})", R"({"exp": -1e300})"}) {
        AccessToken token;
        CHECK(parse(claims, token));
        CHECK(token.expiry_time() == time_point::min());
        CHECK(token.expired(now));
    }
    // No expiry
    {
        AccessToken token;
        CHECK(parse(R"({"exp": null})", token));
        CHECK_NOT(token.expiry_time());
        CHECK_NOT(token.expired(time_point::max()));
    }
    // In range
    {
        AccessToken token;
        CHECK(parse(R"({"exp": 3000000000})", token));
        CHECK(token.expiry_time() == time_point{std::chrono::seconds{3000000000}});
        CHECK_NOT(token.expired(time_point{std::chrono::seconds{3000000000}}));
        CHECK(token.expired(time_point{std::chrono::seconds{3000000001}}));
    }
}

#endif // !REALM_MOBILE

} // unnamed namespace
