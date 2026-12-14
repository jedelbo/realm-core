// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

// realm-sync-server: run the Realm sync server.
//
//   realm-sync-server --root DIR --public-key FILE [options]
//
// Clients authenticate with access tokens signed by the private key matching
// --public-key (for example issued by realm-token-issuer). See --help.

#include <realm/sync/noinst/server/server.hpp>
#include <realm/util/cli_args.hpp>
#include <realm/util/file.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <csignal>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

#ifndef _WIN32
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace realm;
using namespace realm::sync;
using namespace realm::util;

namespace {

const char g_usage[] =
    "Usage: realm-sync-server --root DIR --public-key FILE [options]\n"
    "\n"
    "Required:\n"
    "  --root DIR                    Directory holding the server's Realm files (created if missing).\n"
    "  --public-key FILE             RSA public key (PEM) for verifying access tokens.\n"
    "\n"
    "Network:\n"
    "  --address ADDR                Listen address (default 127.0.0.1; use 0.0.0.0 for all).\n"
    "  --port PORT                   Listen port (default 7800; 0 lets the OS choose).\n"
    "  --tls-certificate FILE        Certificate chain (PEM). Enables TLS (wss://).\n"
    "  --tls-private-key FILE        Private key for the certificate (PEM).\n"
    "  --allow-insecure-transport    Allow plain ws:// on a non-loopback address. Access tokens\n"
    "                                are sent in the URL, so anyone on the path can steal them.\n"
    "\n"
    "Access control:\n"
    "  --require-token-expiry        Reject tokens that never expire. Recommended.\n"
    "  --allow-unauthenticated       Turn off token verification: anyone who can connect can read\n"
    "                                and write every Realm. Only for tests and trusted networks.\n"
    "\n"
    "Storage:\n"
    "  --encryption-key-file FILE    Encrypt the server's Realm files. FILE holds the 64-byte key\n"
    "                                as 128 hex digits.\n"
    "  --max-open-files N            Realm files kept open per thread (default 256).\n"
    "\n"
    "History and state Realms:\n"
    "  --history-ttl DURATION        Trim each Realm's history, letting go of clients that have not\n"
    "                                connected for DURATION (for example 30d). Such a client must\n"
    "                                reset when it comes back: it discards its local Realm, or, if the\n"
    "                                app has it recover, replays its unsynced changes onto a fresh\n"
    "                                copy. Default: no trimming, so the history grows forever.\n"
    "                                Needs state Realms, so not with --encryption-key-file.\n"
    "  --history-trim-interval DURATION\n"
    "                                How often each Realm is considered for trimming, plus a random\n"
    "                                delay of up to half of it (default 1h).\n"
    "  --state-realm-interval DURATION\n"
    "                                A state Realm is a copy of a Realm without its history, which new\n"
    "                                clients start from. The server makes a new one at most once per\n"
    "                                DURATION (default 10s), and no sooner than 20 times as long as\n"
    "                                the previous one took. None are made with --encryption-key-file.\n"
    "\n"
    "  A DURATION is a number with an optional unit: s (seconds, the default), m, h or d.\n"
    "\n"
    "Other:\n"
    "  --log-level LEVEL             all, trace, debug, detail, info, warn, error, fatal, off\n"
    "                                (default info).\n"
    "  --help                        Show this text.\n";

struct UsageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

long parse_number(std::string_view option, std::string_view value, long min, long max)
{
    long result = 0;
    if (value.empty() || value.size() > 9)
        throw UsageError("--" + std::string(option) + " must be a number");
    for (char c : value) {
        if (c < '0' || c > '9')
            throw UsageError("--" + std::string(option) + " must be a number");
        result = result * 10 + (c - '0');
    }
    if (result < min || result > max)
        throw UsageError("--" + std::string(option) + " must be between " + std::to_string(min) + " and " +
                         std::to_string(max));
    return result;
}

// A number of seconds, minutes, hours or days, as in 90, 90s, 15m, 12h or 30d
std::chrono::seconds parse_duration(std::string_view option, std::string_view value, std::chrono::seconds min)
{
    std::int64_t unit = 1;
    if (!value.empty()) {
        switch (value.back()) {
            case 's':
                unit = 1;
                break;
            case 'm':
                unit = 60;
                break;
            case 'h':
                unit = 60 * 60;
                break;
            case 'd':
                unit = 24 * 60 * 60;
                break;
            default:
                unit = 0;
        }
        if (unit != 0)
            value.remove_suffix(1);
        else
            unit = 1;
    }
    std::int64_t number = 0;
    if (value.empty() || value.size() > 9)
        throw UsageError("--" + std::string(option) + " must be a number with an optional unit (s, m, h or d)");
    for (char c : value) {
        if (c < '0' || c > '9')
            throw UsageError("--" + std::string(option) + " must be a number with an optional unit (s, m, h or d)");
        number = number * 10 + (c - '0');
    }
    std::chrono::seconds result{number * unit};
    if (result < min)
        throw UsageError("--" + std::string(option) + " must be at least " + std::to_string(min.count()) + "s");
    return result;
}

std::array<char, 64> load_encryption_key(const std::string& path)
{
    std::ifstream in(path);
    if (!in)
        throw std::runtime_error("Cannot read encryption key file: " + path);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
        text.pop_back();
    if (text.size() != 128)
        throw std::runtime_error("Encryption key file must contain exactly 128 hex digits");
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    std::array<char, 64> key;
    for (std::size_t i = 0; i < 64; ++i) {
        int hi = hex(text[2 * i]), lo = hex(text[2 * i + 1]);
        if (hi < 0 || lo < 0)
            throw std::runtime_error("Encryption key file must contain exactly 128 hex digits");
        key[i] = char(hi * 16 + lo);
    }
    return key;
}

void warn_if_readable_by_others(Logger& logger, const std::string& file)
{
#ifndef _WIN32
    struct stat st;
    if (::stat(file.c_str(), &st) == 0 && (st.st_mode & (S_IRWXG | S_IRWXO)) != 0)
        logger.warn("%1 is accessible by other users. Run: chmod 600 %1", file);
#else
    static_cast<void>(logger);
    static_cast<void>(file);
#endif
}

bool is_loopback(const network::Endpoint& endpoint)
{
    std::ostringstream out;
    out << endpoint.address();
    std::string addr = out.str();
    return addr.rfind("127.", 0) == 0 || addr == "::1";
}

int run(int argc, const char** argv)
{
    // Note: CliArgumentParser matches option names by prefix, so no option
    // name may be a prefix of another.
    CliArgumentParser parser;
    CliFlag help(parser, "help", 'h');
    CliArgument root(parser, "root");
    CliArgument public_key(parser, "public-key");
    CliArgument address(parser, "address");
    CliArgument port(parser, "port");
    CliArgument tls_certificate(parser, "tls-certificate");
    CliArgument tls_private_key(parser, "tls-private-key");
    CliFlag allow_insecure_transport(parser, "allow-insecure-transport");
    CliFlag require_token_expiry(parser, "require-token-expiry");
    CliFlag allow_unauthenticated(parser, "allow-unauthenticated");
    CliArgument encryption_key_file(parser, "encryption-key-file");
    CliArgument max_open_files(parser, "max-open-files");
    CliArgument history_ttl(parser, "history-ttl");
    CliArgument history_trim_interval(parser, "history-trim-interval");
    CliArgument state_realm_interval(parser, "state-realm-interval");
    CliArgument log_level(parser, "log-level");

    auto result = parser.parse(argc, argv);
    if (help) {
        std::cout << g_usage;
        return 0;
    }
    if (!result.unmatched_arguments.empty())
        throw UsageError("Unknown argument: " + std::string(result.unmatched_arguments.front()));
    if (!root)
        throw UsageError("--root is required");
    if (!public_key && !allow_unauthenticated)
        throw UsageError("--public-key is required (or --allow-unauthenticated)");
    if (public_key && allow_unauthenticated)
        throw UsageError("Give either --public-key or --allow-unauthenticated, not both");
    if (bool(tls_certificate) != bool(tls_private_key))
        throw UsageError("Give both --tls-certificate and --tls-private-key, or neither");
    if (encryption_key_file && (history_ttl || history_trim_interval || state_realm_interval))
        throw UsageError("State Realms cannot be encrypted, so --encryption-key-file rules out --history-ttl, "
                         "--history-trim-interval and --state-realm-interval");
    if (history_trim_interval && !history_ttl)
        throw UsageError("--history-trim-interval needs --history-ttl");

    Logger::Level level = Logger::Level::info;
    if (log_level) {
        std::istringstream in{std::string(log_level.value())};
        in >> level;
        if (!in || in.peek() != std::char_traits<char>::eof())
            throw UsageError("Invalid --log-level");
    }
    auto logger = std::make_shared<StderrLogger>(level);

    Server::Config config;
    config.logger = logger;
    config.listen_address = address ? std::string(address.value()) : "127.0.0.1";
    config.listen_port = port ? std::to_string(parse_number("port", port.value(), 0, 65535)) : "7800";
    config.allow_unauthenticated = bool(allow_unauthenticated);
    config.require_token_expiry = bool(require_token_expiry);
    if (tls_certificate) {
        config.ssl = true;
        config.ssl_certificate_path = std::string(tls_certificate.value());
        config.ssl_certificate_key_path = std::string(tls_private_key.value());
        warn_if_readable_by_others(*logger, config.ssl_certificate_key_path);
    }
    if (max_open_files)
        config.max_open_files = parse_number("max-open-files", max_open_files.value(), 4, 100000);
    if (history_ttl)
        config.history_ttl = parse_duration("history-ttl", history_ttl.value(), std::chrono::seconds(1));
    if (history_trim_interval) {
        config.history_trim_interval =
            parse_duration("history-trim-interval", history_trim_interval.value(), std::chrono::seconds(1));
    }
    if (state_realm_interval) {
        config.state_realm_interval =
            parse_duration("state-realm-interval", state_realm_interval.value(), std::chrono::seconds(0));
    }
    if (encryption_key_file) {
        std::string path{encryption_key_file.value()};
        warn_if_readable_by_others(*logger, path);
        config.encryption_key = load_encryption_key(path);
    }

    std::optional<PKey> key;
    if (public_key)
        key = PKey::load_public(std::string(public_key.value())); // Throws

    std::string root_dir{root.value()};
    util::try_make_dir(root_dir); // Throws

    // Access tokens are sent in the WebSocket URL, so refuse to accept them
    // in clear text from the network unless explicitly allowed.
    if (!tls_certificate && !allow_insecure_transport) {
        network::Service service;
        network::Resolver resolver{service};
        network::Resolver::Query query(config.listen_address, config.listen_port,
                                       network::Resolver::Query::passive |
                                           network::Resolver::Query::address_configured);
        auto endpoints = resolver.resolve(query); // Throws
        for (auto& endpoint : endpoints) {
            if (!is_loopback(endpoint)) {
                throw UsageError("Refusing to serve plain ws:// on a non-loopback address. Configure TLS, "
                                 "listen on a loopback address behind a TLS proxy, or pass "
                                 "--allow-insecure-transport.");
            }
        }
    }

    if (allow_unauthenticated)
        logger->warn("Running WITHOUT authentication: every client can read and write every Realm.");
    if (!require_token_expiry && !allow_unauthenticated)
        logger->info("Tokens without expiry are accepted (consider --require-token-expiry).");

    Server server(root_dir, std::move(key), std::move(config));
    server.start(); // Throws
    logger->info("Sync server ready on %1:%2 (%3)", server.listen_endpoint().address(),
                 server.listen_endpoint().port(), tls_certificate ? "wss" : "ws");

#ifndef _WIN32
    // Stop cleanly on SIGINT/SIGTERM. The signals are handled by a dedicated
    // thread, because Server::stop() is not async-signal-safe.
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    std::thread signal_thread([&] {
        int sig = 0;
        sigwait(&signals, &sig);
        logger->info("Shutting down");
        server.stop();
    });
    try {
        server.run();
    }
    catch (...) {
        // Wake the signal thread so it can be joined.
        ::kill(::getpid(), SIGTERM);
        signal_thread.join();
        throw;
    }
    signal_thread.join();
#else
    server.run();
#endif
    return 0;
}

} // unnamed namespace


int main(int argc, const char** argv)
{
    try {
        return run(argc, argv);
    }
    catch (const UsageError& e) {
        std::cerr << "Error: " << e.what() << "\n\n" << g_usage;
        return 2;
    }
    catch (const CliParseException& e) {
        std::cerr << "Error: " << e.what() << "\n\n" << g_usage;
        return 2;
    }
    catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
