set(SERVER_SOURCES
    access_control.cpp
    access_token.cpp
    flx_download.cpp
    flx_query.cpp
    server.cpp
    server_dir.cpp
    server_file_access_cache.cpp
    server_history.cpp
    state_realm.cpp
)

set(SERVER_HEADERS
    access_control.hpp
    access_token.hpp
    clock.hpp
    crypto_server.hpp
    flx_download.hpp
    flx_query.hpp
    permissions.hpp
    server.hpp
    server_dir.hpp
    server_file_access_cache.hpp
    server_history.hpp
    server_impl_base.hpp
    state_realm.hpp
)


add_library(SyncServer STATIC EXCLUDE_FROM_ALL ${SERVER_SOURCES} ${SERVER_HEADERS})
add_library(Realm::SyncServer ALIAS SyncServer)

set_target_properties(SyncServer PROPERTIES
    OUTPUT_NAME "realm-server"
)
target_link_libraries(SyncServer PUBLIC Sync QueryParser)

if(APPLE AND NOT REALM_FORCE_OPENSSL)
    target_sources(SyncServer PRIVATE crypto_server_apple.mm)
elseif(REALM_HAVE_OPENSSL)
    target_sources(SyncServer PRIVATE crypto_server_openssl.cpp)
else()
    target_sources(SyncServer PRIVATE crypto_server_stub.cpp)
endif()

# The sync server as a standalone program.
add_executable(RealmSyncServer EXCLUDE_FROM_ALL sync_server_tool.cpp)
set_target_properties(RealmSyncServer PROPERTIES OUTPUT_NAME "realm-sync-server")
target_link_libraries(RealmSyncServer SyncServer)

# Token issuing service: exchanges a username and password for an access
# token signed with the private key matching the sync server's public key.
# Needs OpenSSL (for scrypt password hashing and RSA signing).
if(REALM_HAVE_OPENSSL)
    add_library(TokenIssuer STATIC EXCLUDE_FROM_ALL token_issuer.cpp token_issuer.hpp)
    add_library(Realm::TokenIssuer ALIAS TokenIssuer)
    target_link_libraries(TokenIssuer PUBLIC SyncServer OpenSSL::Crypto)

    add_executable(RealmTokenIssuer EXCLUDE_FROM_ALL token_issuer_tool.cpp)
    set_target_properties(RealmTokenIssuer PROPERTIES OUTPUT_NAME "realm-token-issuer")
    target_link_libraries(RealmTokenIssuer TokenIssuer)
endif()
