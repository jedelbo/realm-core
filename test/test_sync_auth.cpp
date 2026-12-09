#include <thread>
#include <mutex>
#include <condition_variable>

#include <realm/binary_data.hpp>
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

#endif // !REALM_MOBILE

} // unnamed namespace
