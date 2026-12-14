// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

// realm-sync-client: log in at a token issuer, open a synchronized Realm and
// read or write a few objects in it.
//
//   realm-sync-client --issuer URL --app ID --user NAME
//                     --file LOCAL.realm [--partition NAME] [--add TEXT] [--watch]
//
// It logs in with App, which asks the issuer for the sync server's URL
// (GET /location) and keeps the access token fresh with the refresh token.
// The issuer lets the user in if they have been granted the app or some of
// its Realms, and the client syncs one of the app's Realms: the partition
// given, or "default". The user's private Realm is users/<username>.
//
// The Realm has a single class, Note. Every run downloads the server's
// state, optionally adds a note, uploads it, and prints all notes. With
// --watch it keeps the session open and prints new notes as they arrive.
// See --help.
//
// The client runs on a libuv event loop, with UvMainLoopScheduler as the
// Realm's scheduler, so that collection notifications are delivered.

#include <realm/object-store/collection_notifications.hpp>
#include <realm/object-store/object_schema.hpp>
#include <realm/object-store/property.hpp>
#include <realm/object-store/results.hpp>
#include <realm/object-store/schema.hpp>
#include <realm/object-store/shared_realm.hpp>
#include <realm/object-store/thread_safe_reference.hpp>
#include <realm/object-store/sync/app.hpp>
#include <realm/object-store/sync/app_credentials.hpp>
#include <realm/object-store/sync/app_user.hpp>
#include <realm/object-store/sync/async_open_task.hpp>
#include <realm/object-store/sync/default_network_transport.hpp>
#include <realm/object-store/sync/sync_manager.hpp>
#include <realm/object-store/sync/sync_session.hpp>
#include <realm/object-store/util/scheduler.hpp>
#include <realm/object-store/util/uv/scheduler.hpp>
#include <realm/sync/config.hpp>
#include <realm/table.hpp>
#include <realm/util/cli_args.hpp>
#include <realm/util/file.hpp>
#include <realm/util/scope_exit.hpp>

#include <chrono>
#include <csignal>
#include <future>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

#include <uv.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

using namespace realm;
using namespace realm::util;

namespace {

const char g_usage[] =
    "Usage: realm-sync-client --issuer URL --app ID --user NAME --file FILE [options]\n"
    "\n"
    "Required:\n"
    "  --issuer URL                  Token issuer, e.g. https://auth.example.com or http://127.0.0.1:8080.\n"
    "                                It tells the client where the sync server is.\n"
    "  --app ID                      App id. The client syncs one of the app's Realms (see\n"
    "                                --partition), if the user has been granted it.\n"
    "  --user NAME                   Username at the token issuer.\n"
    "  --file FILE                   Local Realm file (created if missing).\n"
    "\n"
    "Realm:\n"
    "  --partition NAME              Which of the app's Realms to sync, e.g. teams/red (default\n"
    "                                \"default\"). users/NAME is the user's private Realm, which\n"
    "                                the app's other users may not sync.\n"
    "\n"
    "Actions (default: sync and list the notes):\n"
    "  --add TEXT                    Add a note before listing.\n"
    "  --watch                       Keep running and print new notes until interrupted.\n"
    "\n"
    "Other:\n"
    "  --password-stdin              Read the password from the first line of standard input.\n"
    "                                Otherwise it is prompted for (without echo).\n"
    "  --trust-certificate FILE      Trust this CA certificate (PEM) for https:// and wss://\n"
    "                                instead of the system trust store.\n"
    "  --log-level LEVEL             Sync client log level: all, trace, debug, detail, info, warn,\n"
    "                                error, fatal, off (default warn).\n"
    "  --help                        Show this text.\n";

struct UsageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string read_password(bool from_stdin)
{
    std::string line;
    if (from_stdin) {
        std::getline(std::cin, line);
    }
    else {
        std::cerr << "Password: " << std::flush;
#ifdef _WIN32
        HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
        DWORD mode = 0;
        GetConsoleMode(h, &mode);
        SetConsoleMode(h, mode & ~DWORD(ENABLE_ECHO_INPUT));
        std::getline(std::cin, line);
        SetConsoleMode(h, mode);
#else
        termios old_attrs;
        bool tty = tcgetattr(STDIN_FILENO, &old_attrs) == 0;
        if (tty) {
            termios new_attrs = old_attrs;
            new_attrs.c_lflag &= ~tcflag_t(ECHO);
            tcsetattr(STDIN_FILENO, TCSAFLUSH, &new_attrs);
        }
        std::getline(std::cin, line);
        if (tty)
            tcsetattr(STDIN_FILENO, TCSAFLUSH, &old_attrs);
#endif
        std::cerr << "\n";
    }
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    if (line.empty())
        throw UsageError("No password given");
    return line;
}

// Removes App's working directory when the client exits. Nothing in it is
// kept between runs: the login is held in memory only.
struct TempDir {
    std::string path = make_temp_dir();
    ~TempDir()
    {
        try_remove_dir_recursive(path);
    }
};

// App calls its completion handlers on the transport's thread.
std::shared_ptr<app::User> log_in(app::App& app, const std::string& username, const std::string& password)
{
    std::promise<std::shared_ptr<app::User>> promise;
    auto future = promise.get_future();
    app.log_in_with_credentials(app::AppCredentials::username_password(username, password),
                                [&](const std::shared_ptr<app::User>& user, std::optional<app::AppError> error) {
                                    if (error)
                                        promise.set_exception(std::make_exception_ptr(*error));
                                    else
                                        promise.set_value(user);
                                });
    try {
        return future.get();
    }
    catch (const app::AppError& e) {
        if (e.code() == ErrorCodes::InvalidPassword)
            throw std::runtime_error("Login failed: wrong username or password");
        if (e.code() == ErrorCodes::UserAppDomainMismatch)
            throw std::runtime_error("Login failed: the user has not been granted the app");
        throw std::runtime_error(util::format("Login failed: %1", e.what()));
    }
}

// Destroys the App on this thread. App's completion handlers hold on to the App, and DefaultNetworkTransport
// runs them on its own thread. If the last of them let go of the App there, the App would be destroyed on that
// thread, and the transport would detach the thread instead of joining it. main() could then return while the
// thread is still tearing down the App, racing the destruction of static objects ("pure virtual method called"),
// or the process could exit without tearing it down at all. So wait for the handlers to let go of the App first;
// destroyed here, the transport joins its thread. Other references to the App, such as the User's, must be gone.
void release_app(std::shared_ptr<app::App>& app) noexcept
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (app.use_count() > 1 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    app.reset();
}

// Revokes the refresh token, which would otherwise stay valid until it
// expires although nobody can use it anymore.
void log_out(app::App& app, const std::shared_ptr<app::User>& user)
{
    std::promise<std::optional<app::AppError>> promise;
    auto future = promise.get_future();
    app.log_out(user, [&](std::optional<app::AppError> error) {
        promise.set_value(std::move(error));
    });
    if (auto error = future.get())
        std::cerr << "Logging out failed: " << error->what() << "\n";
}

Schema note_schema()
{
    return Schema{
        ObjectSchema("Note", {{"_id", PropertyType::ObjectId, Property::IsPrimary{true}},
                              {"text", PropertyType::String},
                              {"author", PropertyType::String},
                              {"created", PropertyType::Date}}),
    };
}

std::string format_time(Timestamp ts)
{
    std::time_t t = std::time_t(ts.get_seconds());
    std::tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

void print_note(const Obj& note)
{
    std::cout << format_time(note.get<Timestamp>("created")) << "  " << note.get<String>("author") << ": "
              << note.get<String>("text") << std::endl;
}

// One run of the client on the libuv default loop. Everything that touches
// the Realm happens on the loop thread. Completion callbacks arrive on the
// sync client's thread and are posted to the loop through the scheduler.
class Client {
public:
    Client(RealmConfig config, std::string author, std::optional<std::string> note, bool watch)
        : m_loop(uv_default_loop())
        , m_scheduler(std::make_shared<UvMainLoopScheduler>())
        , m_config(std::move(config))
        , m_author(std::move(author))
        , m_note(std::move(note))
        , m_watch(watch)
    {
        m_config.scheduler = m_scheduler;
        m_config.sync_config->error_handler = [this](std::shared_ptr<SyncSession>, SyncError error) {
            std::cerr << "Sync error: " << error.status << (error.is_fatal ? " (fatal)" : "") << "\n";
            if (error.is_fatal) {
                post([this] {
                    stop(1);
                });
            }
        };
    }

    int run()
    {
        for (auto* signal : {&m_sigint, &m_sigterm}) {
            uv_signal_init(m_loop, signal);
            signal->data = this;
        }
        auto on_signal = [](uv_signal_t* handle, int) {
            static_cast<Client*>(handle->data)->stop(m_exit_interrupted);
        };
        uv_signal_start(&m_sigint, on_signal, SIGINT);
        uv_signal_start(&m_sigterm, on_signal, SIGTERM);

        open();
        uv_run(m_loop, UV_RUN_DEFAULT);
        return m_exit_code;
    }

    // Call after run() has returned and the sessions have terminated, so no
    // more callbacks can arrive. Lets libuv close the scheduler's handle.
    void shut_down()
    {
        m_config.scheduler.reset();
        m_config.sync_config.reset();
        m_scheduler.reset();
        uv_run(m_loop, UV_RUN_NOWAIT);
    }

private:
    static constexpr int m_exit_interrupted = 0;

    template <class F>
    void post(F fn)
    {
        m_scheduler->invoke([this, fn = std::move(fn)]() mutable {
            if (!m_stopping)
                fn();
        });
    }

    void open()
    {
        // Downloads the server's current state before handing out the Realm.
        m_open_task = Realm::get_synchronized_realm(m_config);
        m_open_task->start([this](ThreadSafeReference ref, std::exception_ptr error) {
            post([this, ref = std::move(ref), error]() mutable {
                on_opened(std::move(ref), error);
            });
        });
    }

    void on_opened(ThreadSafeReference ref, std::exception_ptr error)
    {
        m_open_task.reset();
        try {
            if (error)
                std::rethrow_exception(error);
            m_realm = Realm::get_shared_realm(std::move(ref), m_scheduler);
        }
        catch (const std::exception& e) {
            std::cerr << "Opening the Realm failed: " << e.what() << "\n";
            return stop(1);
        }

        if (!m_note)
            return on_ready();

        m_realm->begin_transaction();
        auto obj = m_realm->read_group().get_table("class_Note")->create_object_with_primary_key(ObjectId::gen());
        obj.set("text", *m_note);
        obj.set("author", m_author);
        obj.set("created", Timestamp(std::chrono::system_clock::now()));
        m_realm->commit_transaction();
        m_realm->sync_session()->wait_for_upload_completion([this](Status status) {
            post([this, status] {
                if (!status.is_ok()) {
                    std::cerr << "Upload failed: " << status << "\n";
                    return stop(1);
                }
                on_ready();
            });
        });
    }

    void on_ready()
    {
        m_notes = Results(m_realm, m_realm->read_group().get_table("class_Note")).sort({{"created", true}});
        for (size_t i = 0, n = m_notes.size(); i < n; ++i)
            print_note(m_notes.get(i));
        if (!m_watch)
            return stop(0);

        std::cerr << "Watching for new notes; press Ctrl-C to stop.\n";
        m_token = m_notes.add_notification_callback([this](CollectionChangeSet const& changes) {
            for (auto i : changes.insertions.as_indexes())
                print_note(m_notes.get(i));
        });
    }

    void stop(int exit_code)
    {
        if (m_stopping)
            return;
        m_stopping = true;
        m_exit_code = exit_code;
        m_token = {};
        m_notes = {};
        if (m_open_task)
            m_open_task->cancel();
        m_open_task.reset();
        if (m_realm)
            m_realm->close();
        m_realm.reset();
        uv_close(reinterpret_cast<uv_handle_t*>(&m_sigint), nullptr);
        uv_close(reinterpret_cast<uv_handle_t*>(&m_sigterm), nullptr);
        // The scheduler's async handle keeps the loop alive.
        uv_stop(m_loop);
    }

    uv_loop_t* m_loop;
    uv_signal_t m_sigint;
    uv_signal_t m_sigterm;
    std::shared_ptr<UvMainLoopScheduler> m_scheduler;
    RealmConfig m_config;
    const std::string m_author;
    const std::optional<std::string> m_note;
    const bool m_watch;

    std::shared_ptr<AsyncOpenTask> m_open_task;
    SharedRealm m_realm;
    Results m_notes;
    NotificationToken m_token;
    bool m_stopping = false;
    int m_exit_code = 0;
};

int run(int argc, const char** argv)
{
    // CliArgumentParser matches option names by prefix, so no option name
    // may be a prefix of another.
    CliArgumentParser parser;
    CliFlag help(parser, "help", 'h');
    CliArgument issuer_url(parser, "issuer");
    CliArgument user(parser, "user");
    CliArgument app_id(parser, "app");
    CliArgument file(parser, "file");
    CliArgument partition(parser, "partition");
    CliArgument add(parser, "add");
    CliFlag watch(parser, "watch");
    CliFlag password_stdin(parser, "password-stdin");
    CliArgument trust_certificate(parser, "trust-certificate");
    CliArgument log_level(parser, "log-level");

    auto result = parser.parse(argc, argv);
    if (help) {
        std::cout << g_usage;
        return 0;
    }
    if (!result.unmatched_arguments.empty())
        throw UsageError("Unknown argument: " + std::string(result.unmatched_arguments.front()));
    for (auto* arg : {&issuer_url, &app_id, &user, &file}) {
        if (!*arg)
            throw UsageError("--" + std::string(arg->name()) + " is required");
    }

    Logger::Level level = Logger::Level::warn;
    if (log_level) {
        std::istringstream in{std::string(log_level.value())};
        in >> level;
        if (!in || in.peek() != std::char_traits<char>::eof())
            throw UsageError("Invalid --log-level");
    }

    std::optional<std::string> trust_path;
    if (trust_certificate)
        trust_path = std::string(trust_certificate.value());

    std::string password = read_password(bool(password_stdin));

    Logger::get_default_logger()->set_level_threshold(level);
    TempDir app_dir;
    app::AppConfig app_config;
    app_config.app_id = std::string(app_id.value());
    app_config.base_url = std::string(issuer_url.value());
    app_config.base_file_path = app_dir.path;
    app_config.metadata_mode = app::AppConfig::MetadataMode::InMemory;
    app_config.default_request_timeout_ms = 30'000;
    app_config.sync_client_config.log_level = level;
    app_config.sync_client_config.user_agent_application_info = "realm-sync-client";
    app::DefaultNetworkTransport::Config transport_config;
    transport_config.ssl_trust_certificate_path = trust_path;
    transport_config.user_agent = "realm-sync-client";
    app_config.transport = std::make_shared<app::DefaultNetworkTransport>(std::move(transport_config));
    auto app = app::App::get_app(app::App::CacheMode::Disabled, app_config);
    // Runs when the locals declared below, among them the User, which holds the App, are gone
    auto release = util::make_scope_exit([&]() noexcept {
        release_app(app);
    });

    auto sync_user = log_in(*app, std::string(user.value()), password);
    password.clear();
    std::cerr << "Logged in as '" << sync_user->user_id() << "', syncing with "
              << app->sync_manager()->sync_route().first << "\n";
    auto sync_manager = app->sync_manager();

    RealmConfig config;
    config.path = std::string(file.value());
    config.schema = note_schema();
    config.schema_version = 1;
    config.schema_mode = SchemaMode::AdditiveExplicit;
    config.sync_config = std::make_shared<SyncConfig>(sync_user);
    if (partition)
        config.sync_config->partition = std::string(partition.value());
    config.sync_config->stop_policy = SyncSessionStopPolicy::AfterChangesUploaded;
    config.sync_config->ssl_trust_certificate_path = trust_path;

    std::optional<std::string> note;
    if (add)
        note = std::string(add.value());
    Client client(std::move(config), sync_user->user_id(), std::move(note), bool(watch));
    int exit_code = client.run();
    sync_manager->wait_for_sessions_to_terminate();
    client.shut_down();
    log_out(*app, sync_user);
    return exit_code;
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
