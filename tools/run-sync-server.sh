#!/usr/bin/env bash
#
# Copyright 2026 Jørgen Edelbo
# SPDX-License-Identifier: Apache-2.0
#
# Run a Realm sync server together with its token issuer.
#
#   tools/run-sync-server.sh [start] [options]     start both services
#   tools/run-sync-server.sh add-user NAME [--app ID | --all-apps] [--access download,upload]
#   tools/run-sync-server.sh remove-user NAME
#   tools/run-sync-server.sh grant NAME (--app ID | --all-apps) [--realm PARTITION]
#                                  [--access download,upload | --access none]
#   tools/run-sync-server.sh revoke NAME (--app ID | --all-apps) [--realm PARTITION]
#   tools/run-sync-server.sh map-app ID --path /NAME
#   tools/run-sync-server.sh unmap-app ID
#   tools/run-sync-server.sh list-users
#   tools/run-sync-server.sh list-apps
#
# A user logs in to an app (the app id of the client's App) and may do so if
# the app has been granted to them. The app's Realms on the sync server are
# below /<app id>, one per partition the clients choose (such as
# /<app id>/default), unless map-app put them below another path. Each user
# granted an app has a private Realm in it, the partition users/<name>, and
# grant --realm grants a particular Realm of an app.
#
# Everything lives in one data directory (default ./sync-server-data):
#
#   keys/private.pem   RSA key the token issuer signs tokens with (created on first start)
#   keys/public.pem    matching public key the sync server verifies tokens with
#   users.json         users of the token issuer (hashed passwords), their apps and
#                      the app mappings; changes take effect without a restart
#   users.json.revoked.json  refresh tokens revoked by logging out
#   realms/            the sync server's Realm files
#
# Clients only need the token issuer's URL, http(s)://ADDRESS:ISSUER_PORT. They
# log in at /token, and GET /location tells them where the sync server is
# (--sync-url, by default ws(s)://ADDRESS:SYNC_PORT/realm-sync).

set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo_dir=$(dirname "$script_dir")

data_dir=${REALM_SERVER_DATA:-./sync-server-data}
build_dir=${REALM_BUILD_DIR:-$repo_dir/.build.debug}
address=127.0.0.1
sync_port=7800
issuer_port=8080
ttl=1800
refresh_ttl=2592000
sync_url=
tls_cert=
tls_key=
log_level=info
history_ttl=
allow_insecure=0
build=0

usage() {
    cat <<EOF
Usage: $(basename "$0") [start] [options]
       $(basename "$0") add-user NAME [--app ID | --all-apps] [--access download,upload] [--password-stdin]
       $(basename "$0") remove-user NAME
       $(basename "$0") grant NAME (--app ID | --all-apps) [--realm PARTITION]
                    [--access download,upload | --access none]
       $(basename "$0") revoke NAME (--app ID | --all-apps) [--realm PARTITION]
       $(basename "$0") map-app ID --path /NAME
       $(basename "$0") unmap-app ID
       $(basename "$0") list-users
       $(basename "$0") list-apps

A user may log in to the apps granted to them. --all-apps grants every app
(an admin). add-user on an existing user changes the password and keeps the
grants. An app's Realms are below /<app id> on the sync server, one per
partition the clients choose (such as /<app id>/default), unless map-app put
them below another path.

Each user granted an app has a private Realm in it, the partition
users/<name>, with the access granted in the app; the app's other users may
not use it. grant --realm grants a Realm of an app, and the Realms below it,
on its own, taking precedence over the grant of the app; --access none
refuses it. A user granted only some Realms of an app may log in to it and
use those.

The sync server takes Realm paths that differ only by case for the same
Realm (it keeps them in lower case), so usernames, app ids, and the
partitions of a user's grants for an app may not differ only by case.

Options (all commands):
  --data DIR             Data directory (default ./sync-server-data, or \$REALM_SERVER_DATA).
  --build-dir DIR        CMake build directory with the binaries
                         (default <repo>/.build.debug, or \$REALM_BUILD_DIR).
  --build                Build the binaries before running.

Options (start):
  --address ADDR         Listen address of both services (default 127.0.0.1).
  --sync-port PORT       Sync server port (default 7800).
  --issuer-port PORT     Token issuer port (default 8080).
  --ttl SECONDS          Lifetime of access tokens (default 1800, at least 60).
  --refresh-ttl SECONDS  Lifetime of refresh tokens (default 2592000 = 30 days).
  --sync-url URL         Where clients reach the sync server, as told by the token
                         issuer (default ws(s)://ADDRESS:SYNC_PORT/realm-sync).
                         Required when ADDRESS is a wildcard such as 0.0.0.0, or
                         when clients connect through a proxy or another name.
  --tls-cert FILE        Certificate chain (PEM); enables TLS on both services.
  --tls-key FILE         Private key of the certificate (PEM).
  --allow-insecure       Allow plain ws:// and http:// on a non-loopback address.
                         Passwords and tokens then travel unencrypted.
  --log-level LEVEL      Sync server log level (default info).
  --history-ttl DURATION Trim the history of each app's Realm, letting go of clients
                         that have not connected for DURATION (for example 30d; units
                         s, m, h, d). They must reset when they come back. Default:
                         no trimming.
  -h, --help             Show this text.
EOF
}

die() {
    echo "Error: $*" >&2
    exit 2
}

command=start
case "${1:-}" in
    start|add-user|remove-user|grant|revoke|map-app|unmap-app|list-users|list-apps) command=$1; shift ;;
esac

# The options each user and app command hands to realm-token-issuer
only_with() {
    local option=$1
    shift
    for c in "$@"; do
        [[ $command == "$c" ]] && return 0
    done
    die "$option is only valid with: $*"
}

passthrough=()
case $command in
    add-user|remove-user|grant|revoke)
        [[ $# -gt 0 && $1 != -* ]] || die "$command needs a user name"
        passthrough=(--user "$1")
        shift ;;
    map-app|unmap-app)
        [[ $# -gt 0 && $1 != -* ]] || die "$command needs an app id"
        passthrough=(--app "$1")
        shift ;;
esac

while [[ $# -gt 0 ]]; do
    case "$1" in
        --data) data_dir=$2; shift 2 ;;
        --build-dir) build_dir=$2; shift 2 ;;
        --build) build=1; shift ;;
        --address) address=$2; shift 2 ;;
        --sync-port) sync_port=$2; shift 2 ;;
        --issuer-port) issuer_port=$2; shift 2 ;;
        --ttl) ttl=$2; shift 2 ;;
        --refresh-ttl) refresh_ttl=$2; shift 2 ;;
        --sync-url) sync_url=$2; shift 2 ;;
        --tls-cert) tls_cert=$2; shift 2 ;;
        --tls-key) tls_key=$2; shift 2 ;;
        --allow-insecure) allow_insecure=1; shift ;;
        --log-level) log_level=$2; shift 2 ;;
        --history-ttl) history_ttl=$2; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        # Options of the user and app commands are handed to realm-token-issuer
        --app) only_with "$1" add-user grant revoke; passthrough+=("$1" "$2"); shift 2 ;;
        --all-apps) only_with "$1" add-user grant revoke; passthrough+=("$1"); shift ;;
        --realm) only_with "$1" grant revoke; passthrough+=("$1" "$2"); shift 2 ;;
        --access) only_with "$1" add-user grant; passthrough+=("$1" "$2"); shift 2 ;;
        --password-stdin) only_with "$1" add-user; passthrough+=("$1"); shift ;;
        --path) only_with "$1" map-app; passthrough+=("$1" "$2"); shift 2 ;;
        *) die "unknown option '$1' (see --help)" ;;
    esac
done

[[ -n $tls_cert && -z $tls_key || -z $tls_cert && -n $tls_key ]] && die "give both --tls-cert and --tls-key, or neither"

server_dir=$build_dir/src/realm/sync/noinst/server
sync_server=$server_dir/realm-sync-server
token_issuer=$server_dir/realm-token-issuer

if [[ $build == 1 ]]; then
    cmake --build "$build_dir" --target RealmSyncServer RealmTokenIssuer
fi
for bin in "$sync_server" "$token_issuer"; do
    [[ -x $bin ]] || die "$bin not found. Build it with:
  cmake --build $build_dir --target RealmSyncServer RealmTokenIssuer
or run this script with --build (and --build-dir if the build is elsewhere)."
done

mkdir -p "$data_dir"
data_dir=$(cd "$data_dir" && pwd)
users=$data_dir/users.json

# User and app management is a thin wrapper around realm-token-issuer.
if [[ $command != start ]]; then
    exec "$token_issuer" "$command" --users "$users" "${passthrough[@]}"
fi

# --- start ---

keys=$data_dir/keys
if [[ ! -f $keys/private.pem ]]; then
    command -v openssl >/dev/null || die "openssl is needed to create the signing key"
    echo "Creating signing key pair in $keys"
    (umask 077 && mkdir -p "$keys" &&
        openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$keys/private.pem" 2>/dev/null)
    openssl pkey -in "$keys/private.pem" -pubout -out "$keys/public.pem"
elif [[ ! -f $keys/public.pem ]]; then
    openssl pkey -in "$keys/private.pem" -pubout -out "$keys/public.pem"
fi

if [[ ! -s $users ]] || ! "$token_issuer" list-users --users "$users" | grep -q .; then
    echo "Warning: no users yet, so nobody can log in. Add one with:" >&2
    echo "  $0 add-user NAME --app APP_ID --data $data_dir" >&2
fi

if [[ -n $tls_cert ]]; then
    http=https ws=wss
else
    http=http ws=ws
fi
if [[ -z $sync_url ]]; then
    case $address in
        0.0.0.0|::|'[::]') die "--address $address does not say how clients reach this host; give --sync-url, e.g. --sync-url $ws://sync.example.com:$sync_port" ;;
        *:*) sync_url=$ws://[$address]:$sync_port/realm-sync ;; # IPv6 literal
        *) sync_url=$ws://$address:$sync_port/realm-sync ;;
    esac
fi

issuer_args=(serve --users "$users" --key "$keys/private.pem" --sync-url "$sync_url"
             --address "$address" --port "$issuer_port" --ttl "$ttl" --refresh-ttl "$refresh_ttl")
server_args=(--root "$data_dir/realms" --public-key "$keys/public.pem"
             --address "$address" --port "$sync_port" --require-token-expiry --log-level "$log_level")
if [[ -n $tls_cert ]]; then
    issuer_args+=(--tls-cert "$tls_cert" --tls-key "$tls_key")
    server_args+=(--tls-certificate "$tls_cert" --tls-private-key "$tls_key")
fi
if [[ -n $history_ttl ]]; then
    server_args+=(--history-ttl "$history_ttl")
fi
if [[ $allow_insecure == 1 ]]; then
    issuer_args+=(--allow-insecure-http)
    server_args+=(--allow-insecure-transport)
fi

pids=()
stop() {
    trap - INT TERM
    for pid in "${pids[@]}"; do
        kill -TERM "$pid" 2>/dev/null || true
    done
    wait "${pids[@]}" 2>/dev/null || true
}
trap 'stop; exit 0' INT TERM

"$token_issuer" "${issuer_args[@]}" &
pids+=($!)
"$sync_server" "${server_args[@]}" &
pids+=($!)

echo "Token issuer: $http://$address:$issuer_port"
echo "Sync server:  $sync_url (listening on $address:$sync_port)"
echo "Data:         $data_dir"
echo "Press Ctrl-C to stop."

# If either service exits (for example because its port is taken), stop
# the other one too.
set +e
wait -n "${pids[@]}"
status=$?
set -e
echo "A service exited (status $status); stopping." >&2
stop
exit "$status"
