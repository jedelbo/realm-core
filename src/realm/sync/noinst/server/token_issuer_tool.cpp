// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

// realm-token-issuer: manage users and run the token service.
//
//   realm-token-issuer add-user    --users FILE --user NAME [--app ID | --all-apps]
//                                  [--access download,upload] [--password-stdin]
//   realm-token-issuer remove-user --users FILE --user NAME
//   realm-token-issuer grant       --users FILE --user NAME (--app ID | --all-apps) [--realm PARTITION]
//                                  [--access download,upload | --access none]
//   realm-token-issuer revoke      --users FILE --user NAME (--app ID | --all-apps) [--realm PARTITION]
//   realm-token-issuer map-app     --users FILE --app ID --path /NAME
//   realm-token-issuer unmap-app   --users FILE --app ID
//   realm-token-issuer list-users  --users FILE
//   realm-token-issuer list-apps   --users FILE
//   realm-token-issuer serve       --users FILE --key PRIVATE_KEY.pem [--sync-url URL]
//                                  [--address 127.0.0.1] [--port 8080] [--ttl SECONDS]
//                                  [--refresh-ttl SECONDS] [--revocations FILE]
//                                  [--tls-cert FILE --tls-key FILE] [--allow-insecure-http] [--verbose]
//
// A user may log in to the apps they have been granted. Each app's Realms
// are below "/<app id>" on the sync server, one per partition the clients
// choose (such as "/<app id>/default"), unless map-app put them below another
// path.
//
// Each user granted an app has a private Realm in it, the partition
// "users/<name>", with the access granted in the app. The app's other users
// may not use it, nor any other Realm below "users". `grant --realm` grants a
// Realm of the app, and the Realms below it, on its own: its access takes
// precedence over that of the app, and `--access none` refuses the Realm. A
// user granted only some Realms of an app may log in to it and use those.
//
// `serve` rereads the users file when it changes, so the other commands take
// effect while it runs.
//
// Passwords are read from the terminal (without echo), or from the first line
// of standard input with --password-stdin. They are never accepted as
// command-line arguments, which other users of the machine could see.

#include <realm/sync/noinst/server/token_issuer.hpp>

#include <algorithm>
#include <csignal>
#include <cstring>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#endif

using namespace realm;
using namespace realm::sync;
using namespace realm::sync::token_issuer;

namespace {

[[noreturn]] void usage(const char* error = nullptr)
{
    if (error)
        std::cerr << "Error: " << error << "\n\n";
    std::cerr << "Usage:\n"
                 "  realm-token-issuer add-user    --users FILE --user NAME [--app ID | --all-apps]\n"
                 "                                 [--access download,upload] [--password-stdin]\n"
                 "  realm-token-issuer remove-user --users FILE --user NAME\n"
                 "  realm-token-issuer grant       --users FILE --user NAME (--app ID | --all-apps)\n"
                 "                                 [--realm PARTITION] [--access download,upload | --access none]\n"
                 "  realm-token-issuer revoke      --users FILE --user NAME (--app ID | --all-apps)\n"
                 "                                 [--realm PARTITION]\n"
                 "  realm-token-issuer map-app     --users FILE --app ID --path /NAME\n"
                 "  realm-token-issuer unmap-app   --users FILE --app ID\n"
                 "  realm-token-issuer list-users  --users FILE\n"
                 "  realm-token-issuer list-apps   --users FILE\n"
                 "  realm-token-issuer serve       --users FILE --key PRIVATE_KEY.pem [--sync-url URL]\n"
                 "                                 [--address 127.0.0.1] [--port 8080] [--ttl SECONDS]\n"
                 "                                 [--refresh-ttl SECONDS] [--revocations FILE]\n"
                 "                                 [--tls-cert FILE --tls-key FILE] [--allow-insecure-http]\n"
                 "                                 [--verbose]\n"
                 "\n"
                 "A user may log in to the apps they have been granted (--all-apps: every app; such a\n"
                 "user is an admin). add-user sets the password of an existing user and keeps their\n"
                 "grants. Each app's Realms are below /<app id> on the sync server, one per partition\n"
                 "the clients choose (such as /<app id>/default), unless map-app put them below another\n"
                 "path.\n"
                 "\n"
                 "Each user granted an app has a private Realm in it, the partition users/<name>, with\n"
                 "the access granted in the app; the app's other users may not use it. grant --realm\n"
                 "grants a Realm of the app, and the Realms below it, on its own, taking precedence over\n"
                 "the grant of the app; --access none refuses it. A user granted only some Realms of an\n"
                 "app may log in to it and use those.\n"
                 "\n"
                 "serve options:\n"
                 "  --sync-url URL        Where clients reach the sync server (ws://... or wss://...),\n"
                 "                        returned by GET /location. \"/realm-sync\" is added if URL has no path.\n"
                 "  --ttl SECONDS         Access token lifetime (60-86400, default 1800).\n"
                 "  --refresh-ttl SECONDS Refresh token lifetime (at least 3600, default 2592000 = 30 days).\n"
                 "  --revocations FILE    Where revoked refresh tokens are kept (default: the users file\n"
                 "                        with \".revoked.json\" appended).\n";
    std::exit(2);
}

struct Args {
    std::string command;
    std::map<std::string, std::string> options; // --name value
    std::vector<std::string> flags;             // --name
};

Args parse_args(int argc, char* argv[], const std::vector<std::string>& valued, const std::vector<std::string>& flags)
{
    if (argc < 2)
        usage();
    Args args;
    args.command = argv[1];
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        auto is = [&](const std::vector<std::string>& v) {
            return std::find(v.begin(), v.end(), arg) != v.end();
        };
        if (is(valued)) {
            if (i + 1 >= argc)
                usage(("Missing value for " + arg).c_str());
            args.options[arg] = argv[++i];
        }
        else if (is(flags)) {
            args.flags.push_back(arg);
        }
        else {
            usage(("Unknown argument: " + arg).c_str());
        }
    }
    return args;
}

bool has_flag(const Args& args, const std::string& flag)
{
    return std::find(args.flags.begin(), args.flags.end(), flag) != args.flags.end();
}

std::string require(const Args& args, const std::string& name)
{
    auto i = args.options.find(name);
    if (i == args.options.end())
        usage(("Missing " + name).c_str());
    return i->second;
}

std::string option(const Args& args, const std::string& name, std::string default_value)
{
    auto i = args.options.find(name);
    return i == args.options.end() ? default_value : i->second;
}

bool stdin_is_terminal()
{
#ifdef _WIN32
    DWORD mode;
    return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
#else
    return ::isatty(STDIN_FILENO) != 0;
#endif
}

std::string read_line_without_echo(const char* prompt)
{
    std::cerr << prompt << std::flush;
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    GetConsoleMode(h, &mode);
    SetConsoleMode(h, mode & ~DWORD(ENABLE_ECHO_INPUT));
    std::string line;
    std::getline(std::cin, line);
    SetConsoleMode(h, mode);
#else
    termios old_attrs;
    tcgetattr(STDIN_FILENO, &old_attrs);
    termios new_attrs = old_attrs;
    new_attrs.c_lflag &= ~tcflag_t(ECHO);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &new_attrs);
    std::string line;
    std::getline(std::cin, line);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &old_attrs);
#endif
    std::cerr << "\n";
    return line;
}

std::string read_new_password(bool from_stdin)
{
    if (from_stdin || !stdin_is_terminal()) {
        std::string line;
        std::getline(std::cin, line);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        return line;
    }
    std::string first = read_line_without_echo("Password: ");
    std::string second = read_line_without_echo("Repeat password: ");
    if (first != second) {
        std::cerr << "Error: Passwords do not match\n";
        std::exit(1);
    }
    return first;
}

std::vector<std::string> parse_access(const std::string& s)
{
    std::vector<std::string> access;
    std::size_t start = 0;
    for (;;) {
        auto comma = s.find(',', start);
        access.push_back(s.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
        if (comma == std::string::npos)
            return access;
        start = comma + 1;
    }
}

void warn_if_readable_by_others(const std::string& file)
{
#ifndef _WIN32
    struct stat st;
    if (::stat(file.c_str(), &st) == 0 && (st.st_mode & (S_IRWXG | S_IRWXO)) != 0)
        std::cerr << "Warning: " << file << " is accessible by other users. Run: chmod 600 " << file << "\n";
#else
    static_cast<void>(file);
#endif
}

// The app of --app, or g_all_apps for --all-apps.
std::string app_option(const Args& args)
{
    bool all = has_flag(args, "--all-apps");
    if (args.options.count("--app") == all)
        usage("Give exactly one of --app and --all-apps");
    std::string app_id = all ? std::string(g_all_apps) : args.options.at("--app");
    if (!all && !is_valid_app_id(app_id))
        usage("Invalid app id (use 1-64 characters from A-Z a-z 0-9 . _ -, not starting with '.' and not "
              "ending with '.realm')");
    return app_id;
}

// The access of --access. "none" is only accepted for a Realm (`for_realm`).
std::vector<std::string> access_option(const Args& args, bool for_realm = false)
{
    std::string value = option(args, "--access", "download,upload");
    if (value == "none") {
        if (!for_realm)
            usage("--access none needs --realm: it refuses a Realm of an app (use revoke to take away an app)");
        return {};
    }
    auto access = parse_access(value);
    if (!is_valid_access(access))
        usage(for_realm ? "--access must be 'download', 'upload', 'download,upload' or 'none'"
                        : "--access must be 'download', 'upload', or 'download,upload'");
    return access;
}

void warn_if_all_apps(const std::string& app_id, bool realm = false)
{
    if (app_id == g_all_apps)
        std::cerr << (realm ? "Warning: this user may log in to every app, and use this Realm of it.\n"
                            : "Warning: this user may log in to every app, and use its Realms.\n");
}

int add_user(int argc, char* argv[])
{
    Args args =
        parse_args(argc, argv, {"--users", "--user", "--app", "--access"}, {"--all-apps", "--password-stdin"});
    std::string file = require(args, "--users");
    std::string name = require(args, "--user");
    std::optional<std::string> app_id;
    if (args.options.count("--app") || has_flag(args, "--all-apps"))
        app_id = app_option(args);
    else if (args.options.count("--access"))
        usage("--access needs --app or --all-apps");
    auto access = access_option(args);

    // Validate everything before asking for the password
    if (!is_valid_username(name))
        usage("Invalid username (use 1-64 characters from A-Z a-z 0-9 . _ -, not starting with '.' and not "
              "ending with '.realm')");

    UserStore store = UserStore::load(file);
    bool existed = store.find(name) != nullptr;
    // The name names the user's private Realm's file, which on a
    // case-insensitive filesystem is the same file for both names
    if (const std::string* twin = store.find_case_twin(name); twin && !existed)
        throw InvalidInput("Username differs only by case from the existing user '" + *twin + "'");
    std::string password = read_new_password(has_flag(args, "--password-stdin"));
    store.set_password(name, password);
    if (app_id) {
        store.grant(name, *app_id, std::move(access));
        warn_if_all_apps(*app_id);
    }
    store.save(file);
    std::cerr << (existed ? "Updated user " : "Added user ") << name << "\n";
    if (store.find(name)->apps.empty() && store.find(name)->realms.empty())
        std::cerr << "The user may not log in to any app yet. Grant one with: realm-token-issuer grant\n";
    return 0;
}

int remove_user(int argc, char* argv[])
{
    Args args = parse_args(argc, argv, {"--users", "--user"}, {});
    std::string file = require(args, "--users");
    UserStore store = UserStore::load(file);
    if (!store.remove_user(require(args, "--user"))) {
        std::cerr << "Error: No such user\n";
        return 1;
    }
    store.save(file);
    std::cerr << "Removed user\n";
    return 0;
}

int grant(int argc, char* argv[])
{
    Args args = parse_args(argc, argv, {"--users", "--user", "--app", "--realm", "--access"}, {"--all-apps"});
    std::string file = require(args, "--users");
    std::string name = require(args, "--user");
    std::string app_id = app_option(args);
    std::optional<std::string> realm;
    if (args.options.count("--realm"))
        realm = args.options.at("--realm");
    auto access = access_option(args, bool(realm));
    UserStore store = UserStore::load(file);
    bool refused = access.empty();
    if (realm)
        store.grant_realm(name, app_id, *realm, std::move(access));
    else
        store.grant(name, app_id, std::move(access));
    store.save(file);
    if (!refused)
        warn_if_all_apps(app_id, bool(realm));
    std::cerr << (refused ? "The Realm is refused to the user\n" : "Granted\n");
    return 0;
}

int revoke(int argc, char* argv[])
{
    Args args = parse_args(argc, argv, {"--users", "--user", "--app", "--realm"}, {"--all-apps"});
    std::string file = require(args, "--users");
    std::string name = require(args, "--user");
    std::string app_id = app_option(args);
    UserStore store = UserStore::load(file);
    bool revoked = args.options.count("--realm") ? store.revoke_realm(name, app_id, args.options.at("--realm"))
                                                 : store.revoke(name, app_id);
    if (!revoked) {
        std::cerr << "Error: The user has no such grant\n";
        return 1;
    }
    store.save(file);
    std::cerr << "Revoked. Tokens already issued stay valid until they expire.\n";
    return 0;
}

int map_app(int argc, char* argv[])
{
    Args args = parse_args(argc, argv, {"--users", "--app", "--path"}, {});
    std::string file = require(args, "--users");
    UserStore store = UserStore::load(file);
    store.map_app(require(args, "--app"), require(args, "--path"));
    store.save(file);
    std::cerr << "Mapped. Clients that already synced the app's previous Realms will need a client reset.\n";
    return 0;
}

int unmap_app(int argc, char* argv[])
{
    Args args = parse_args(argc, argv, {"--users", "--app"}, {});
    std::string file = require(args, "--users");
    UserStore store = UserStore::load(file);
    if (!store.unmap_app(require(args, "--app"))) {
        std::cerr << "Error: The app has no mapping\n";
        return 1;
    }
    store.save(file);
    std::cerr << "Unmapped\n";
    return 0;
}

void print_access(const std::vector<std::string>& access)
{
    if (access.empty())
        std::cout << "none";
    for (std::size_t i = 0; i < access.size(); ++i)
        std::cout << (i ? "," : "") << access[i];
}

// Lists the users with their grants: an app as "notes=download,upload", a Realm
// of it as "notes/teams/red=download".
int list_users(int argc, char* argv[])
{
    Args args = parse_args(argc, argv, {"--users"}, {});
    UserStore store = UserStore::load(require(args, "--users"));
    for (auto& [name, rec] : store.users()) {
        std::cout << name << "\t";
        if (rec.apps.empty() && rec.realms.empty())
            std::cout << "(no apps)";
        bool first = true;
        auto print_grant = [&](const std::string& app_id, const std::string* partition,
                               const std::vector<std::string>& access) {
            std::cout << (first ? "" : " ") << (app_id == g_all_apps ? "(all apps)" : app_id);
            if (partition)
                std::cout << "/" << *partition;
            std::cout << "=";
            print_access(access);
            first = false;
        };
        for (auto& [app_id, access] : rec.apps)
            print_grant(app_id, nullptr, access);
        for (auto& [app_id, grants] : rec.realms) {
            for (auto& [partition, access] : grants)
                print_grant(app_id, &partition, access);
        }
        std::cout << "\n";
    }
    return 0;
}

int list_apps(int argc, char* argv[])
{
    Args args = parse_args(argc, argv, {"--users"}, {});
    UserStore store = UserStore::load(require(args, "--users"));
    // Every app that is mentioned somewhere, with the path of its Realms
    std::set<std::string> apps;
    for (auto& [name, rec] : store.users()) {
        for (auto& [app_id, access] : rec.apps) {
            if (app_id != g_all_apps)
                apps.insert(app_id);
        }
        for (auto& [app_id, grants] : rec.realms) {
            if (app_id != g_all_apps)
                apps.insert(app_id);
        }
    }
    for (auto& [app_id, path] : store.app_paths())
        apps.insert(app_id);
    for (auto& app_id : apps)
        std::cout << app_id << "\t" << store.app_path(app_id) << "\n";
    return 0;
}

int serve(int argc, char* argv[])
{
    Args args = parse_args(argc, argv,
                           {"--users", "--key", "--address", "--port", "--ttl", "--refresh-ttl", "--revocations",
                            "--sync-url", "--tls-cert", "--tls-key"},
                           {"--allow-insecure-http", "--verbose"});
    std::string users_file = require(args, "--users");
    warn_if_readable_by_others(users_file);
    warn_if_readable_by_others(require(args, "--key"));

    TokenService::Config config;
    auto logger = std::make_shared<util::StderrLogger>(has_flag(args, "--verbose") ? util::Logger::Level::debug
                                                                                   : util::Logger::Level::info);
    config.logger = logger;
    config.listen_address = option(args, "--address", "127.0.0.1");
    config.listen_port = option(args, "--port", "8080");
    config.tls_certificate_path = option(args, "--tls-cert", "");
    config.tls_private_key_path = option(args, "--tls-key", "");
    if (config.tls_certificate_path.empty() != config.tls_private_key_path.empty())
        usage("Give both --tls-cert and --tls-key, or neither");
    config.allow_insecure_http = has_flag(args, "--allow-insecure-http");
    try {
        long ttl = std::stol(option(args, "--ttl", "1800"));
        if (ttl < 60 || ttl > 24 * 3600)
            throw std::out_of_range("ttl");
        config.token_ttl = std::chrono::seconds(ttl);
    }
    catch (const std::exception&) {
        usage("--ttl must be between 60 and 86400 seconds");
    }
    try {
        long long ttl = std::stoll(option(args, "--refresh-ttl", "2592000"));
        if (ttl < 3600 || ttl > 10LL * 365 * 24 * 3600)
            throw std::out_of_range("refresh-ttl");
        config.refresh_token_ttl = std::chrono::seconds(ttl);
    }
    catch (const std::exception&) {
        usage("--refresh-ttl must be between 3600 seconds and 10 years");
    }
    if (config.refresh_token_ttl <= config.token_ttl)
        usage("--refresh-ttl must be longer than --ttl");
    if (args.options.count("--sync-url")) {
        try {
            config.sync_route = sync_route_from_url(args.options["--sync-url"]);
        }
        catch (const InvalidInput& e) {
            usage(e.what());
        }
    }
    config.users_file = users_file;
    config.revocation_file = option(args, "--revocations", users_file + ".revoked.json");

    UserStore users = UserStore::load(users_file);
    if (users.users().empty())
        logger->warn("No users in %1. Add some with: realm-token-issuer add-user", users_file);
    TokenService service(std::move(users), PKey::load_private(require(args, "--key")), std::move(config));
    service.start();

#ifndef _WIN32
    // Stop cleanly on SIGINT/SIGTERM. The signals are handled by a dedicated
    // thread, because stop() is not async-signal-safe.
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    std::thread signal_thread([&] {
        int sig = 0;
        sigwait(&signals, &sig);
        logger->info("Shutting down");
        service.stop();
    });
    try {
        service.run();
    }
    catch (...) {
        // Wake the signal thread so it can be joined.
        ::kill(::getpid(), SIGTERM);
        signal_thread.join();
        throw;
    }
    // run() only returns after stop(), which the signal thread calls.
    signal_thread.join();
#else
    service.run();
#endif
    return 0;
}

} // unnamed namespace


int main(int argc, char* argv[])
{
    if (argc < 2)
        usage();
    std::string command = argv[1];
    try {
        if (command == "add-user")
            return add_user(argc, argv);
        if (command == "remove-user")
            return remove_user(argc, argv);
        if (command == "grant")
            return grant(argc, argv);
        if (command == "revoke")
            return revoke(argc, argv);
        if (command == "map-app")
            return map_app(argc, argv);
        if (command == "unmap-app")
            return unmap_app(argc, argv);
        if (command == "list-users")
            return list_users(argc, argv);
        if (command == "list-apps")
            return list_apps(argc, argv);
        if (command == "serve")
            return serve(argc, argv);
        usage(("Unknown command: " + command).c_str());
    }
    catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
