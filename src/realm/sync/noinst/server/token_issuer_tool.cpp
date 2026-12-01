// realm-token-issuer: manage users and run the token service.
//
//   realm-token-issuer add-user    --users FILE --user NAME (--path /realm | --all-paths)
//                                  [--access download,upload] [--password-stdin]
//   realm-token-issuer remove-user --users FILE --user NAME
//   realm-token-issuer list-users  --users FILE
//   realm-token-issuer serve       --users FILE --key PRIVATE_KEY.pem
//                                  [--address 127.0.0.1] [--port 8080] [--ttl SECONDS]
//                                  [--tls-cert FILE --tls-key FILE] [--allow-insecure-http] [--verbose]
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
    std::cerr
        << "Usage:\n"
           "  realm-token-issuer add-user    --users FILE --user NAME (--path /realm | --all-paths)\n"
           "                                 [--access download,upload] [--password-stdin]\n"
           "  realm-token-issuer remove-user --users FILE --user NAME\n"
           "  realm-token-issuer list-users  --users FILE\n"
           "  realm-token-issuer serve       --users FILE --key PRIVATE_KEY.pem\n"
           "                                 [--address 127.0.0.1] [--port 8080] [--ttl SECONDS]\n"
           "                                 [--tls-cert FILE --tls-key FILE] [--allow-insecure-http]\n"
           "                                 [--verbose]\n";
    std::exit(2);
}

struct Args {
    std::string command;
    std::map<std::string, std::string> options; // --name value
    std::vector<std::string> flags;             // --name
};

Args parse_args(int argc, char* argv[], const std::vector<std::string>& valued,
                const std::vector<std::string>& flags)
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

int add_user(int argc, char* argv[])
{
    Args args = parse_args(argc, argv, {"--users", "--user", "--path", "--access"},
                           {"--all-paths", "--password-stdin"});
    std::string file = require(args, "--users");
    std::string name = require(args, "--user");
    std::optional<std::string> path;
    if (args.options.count("--path"))
        path = args.options["--path"];
    if (path.has_value() == has_flag(args, "--all-paths"))
        usage("Give exactly one of --path and --all-paths");
    if (!path)
        std::cerr << "Warning: tokens for this user will be valid for ALL Realms, and the sync server "
                     "treats them as admin.\n";
    auto access = parse_access(option(args, "--access", "download,upload"));

    // Validate everything before asking for the password
    if (!is_valid_username(name))
        usage("Invalid username (use 1-64 characters from A-Z a-z 0-9 . _ -)");
    if (path && !is_valid_realm_path(*path))
        usage("Invalid Realm path (e.g. /users/alice)");
    if (!is_valid_access(access))
        usage("--access must be 'download', 'upload', or 'download,upload'");

    UserStore store = UserStore::load(file);
    bool existed = store.find(name) != nullptr;
    std::string password = read_new_password(has_flag(args, "--password-stdin"));
    store.set_user(name, password, std::move(access), std::move(path));
    store.save(file);
    std::cerr << (existed ? "Updated user " : "Added user ") << name << "\n";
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

int list_users(int argc, char* argv[])
{
    Args args = parse_args(argc, argv, {"--users"}, {});
    UserStore store = UserStore::load(require(args, "--users"));
    for (auto& [name, rec] : store.users()) {
        std::cout << name << "\t";
        for (std::size_t i = 0; i < rec.access.size(); ++i)
            std::cout << (i ? "," : "") << rec.access[i];
        std::cout << "\t" << (rec.path ? *rec.path : "(all paths)") << "\n";
    }
    return 0;
}

int serve(int argc, char* argv[])
{
    Args args =
        parse_args(argc, argv, {"--users", "--key", "--address", "--port", "--ttl", "--tls-cert", "--tls-key"},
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
        if (command == "list-users")
            return list_users(argc, argv);
        if (command == "serve")
            return serve(argc, argv);
        usage(("Unknown command: " + command).c_str());
    }
    catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
