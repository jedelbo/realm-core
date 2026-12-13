#include "test.hpp"
#include "sync_fixtures.hpp"
#include "util/compare_groups.hpp"
#include "util/crypt_key.hpp"

#include <atomic>
#include <cstring>
#include <future>

#include <realm/db.hpp>
#include <realm/list.hpp>
#include <realm/sync/noinst/client_history_impl.hpp>
#include <realm/sync/noinst/server/server_history.hpp>
#include <realm/sync/noinst/server/state_realm.hpp>

// Tests of state Realms (_impl::StateRealmFile): the file format, and how the
// server makes and keeps them.

using namespace realm;
using namespace realm::sync;
using namespace realm::fixtures;
using namespace std::chrono_literals;
using _impl::StateRealmFile;
using _impl::StateRealmFormatError;

#define TEST_CLIENT_DB(name)                                                                                         \
    SHARED_GROUP_TEST_PATH(name##_path);                                                                             \
    auto name = DB::create(make_client_replication(), name##_path);

namespace {

class HistoryContext : public _impl::ServerHistory::Context {
public:
    std::mt19937_64& server_history_get_random() noexcept override
    {
        return m_random;
    }

private:
    std::mt19937_64 m_random;
};

void write_object(DBRef db, Session& session, std::int64_t pk)
{
    WriteTransaction wt{db};
    TableRef table = wt.get_group().get_or_add_table_with_primary_key("class_Foo", type_Int, "_id");
    ColKey col = table->get_column_key("text");
    if (!col)
        col = table->add_column(type_String, "text");
    table->create_object_with_primary_key(pk).set(col, std::string(100, char('a' + pk % 26)));
    version_type version = wt.commit();
    session.nonsync_transact_notify(version);
}

// The state Realms in the directory of the server-side Realm, oldest first.
std::vector<SaltedVersion> list_state_realms(const std::string& realm_path)
{
    std::vector<SaltedVersion> versions;
    std::string dir = _impl::get_state_realm_dir(realm_path);
    if (!util::File::exists(dir))
        return versions;
    util::DirScanner scanner{dir};
    std::string name;
    while (scanner.next(name)) {
        SaltedVersion version;
        if (_impl::parse_state_realm_file_name(name, version))
            versions.push_back(version);
    }
    std::sort(versions.begin(), versions.end(), [](const SaltedVersion& a, const SaltedVersion& b) {
        return a.version < b.version;
    });
    return versions;
}

std::vector<std::string> list_dir(const std::string& dir)
{
    std::vector<std::string> names;
    util::DirScanner scanner{dir};
    std::string name;
    while (scanner.next(name))
        names.push_back(name);
    std::sort(names.begin(), names.end());
    return names;
}

std::string get_state_realm_path(const std::string& realm_path, SaltedVersion version)
{
    return util::File::resolve(_impl::get_state_realm_file_name(version), _impl::get_state_realm_dir(realm_path));
}

SaltedVersion get_server_version(const std::string& realm_path)
{
    HistoryContext context;
    _impl::ServerHistory history{context};
    DBRef db = DB::create(history, realm_path);
    SaltedVersion version;
    history.start_read(version);
    return version;
}

void fill(DBRef db, int num_objects)
{
    WriteTransaction wt{db};
    TableRef persons = wt.get_group().add_table_with_primary_key("class_Person", type_String, "name");
    ColKey col_age = persons->add_column(type_Int, "age");
    ColKey col_notes = persons->add_column(type_String, "notes", true);
    ColKey col_tags = persons->add_column_list(type_String, "tags");
    TableRef pets = wt.get_group().add_table_with_primary_key("class_Pet", type_ObjectId, "_id");
    ColKey col_owner = pets->add_column(*persons, "owner");
    for (int i = 0; i < num_objects; ++i) {
        Obj person = persons->create_object_with_primary_key(util::format("person %1", i));
        person.set(col_age, i % 100);
        if (i % 3 != 0)
            person.set(col_notes, std::string(i % 200, char('a' + i % 26)));
        auto tags = person.get_list<String>(col_tags);
        for (int j = 0; j < i % 4; ++j)
            tags.add(util::format("tag %1", j));
        pets->create_object_with_primary_key(ObjectId::gen()).set(col_owner, person.get_key());
    }
    wt.commit();
}

} // unnamed namespace


TEST(Sync_StateRealm_FileNames)
{
    SaltedVersion version{123, 4567};
    std::string name = _impl::get_state_realm_file_name(version);
    CHECK_EQUAL(name, "123-4567.state");
    SaltedVersion parsed;
    CHECK(_impl::parse_state_realm_file_name(name, parsed));
    CHECK_EQUAL(parsed.version, 123);
    CHECK_EQUAL(parsed.salt, 4567);

    const char* bad_names[] = {
        "123-4567.state.tmp",
        "123-4567.realm",
        "123-4567",
        ".state",
        "-4567.state",
        "123-.state",
        "0123-4567.state",
        "123-04567.state",
        "1-2-3.state",
        "a-1.state",
        "1-b.state",
        "123_4567.state",
        "99999999999999999999-1.state",
    };
    for (const char* bad_name : bad_names) {
        CHECK_NOT(_impl::parse_state_realm_file_name(bad_name, parsed));
    }

    CHECK_EQUAL(_impl::get_state_realm_dir("/root/app.realm"), "/root/app.realm.state");
}


// A state Realm holds the same state as the Realm it was written from.
TEST(Sync_StateRealm_WriteAndRead)
{
    SHARED_GROUP_TEST_PATH(source_path);
    TEST_PATH(state_realm_path);
    SHARED_GROUP_TEST_PATH(extracted_path);

    DBRef source = DB::create(source_path);
    fill(source, 2000);

    // Small blocks, so that there are many
    constexpr std::size_t block_size = 4096;
    SaltedVersion server_version{7, 1234};
    _impl::StateRealmInfo info;
    {
        TransactionRef rt = source->start_read();
        info = _impl::write_state_realm(*rt, server_version, state_realm_path, block_size);
    }
    CHECK_EQUAL(info.server_version.version, 7);
    CHECK_EQUAL(info.server_version.salt, 1234);
    CHECK_EQUAL(info.block_size, block_size);
    CHECK_GREATER(info.num_blocks, 10);
    CHECK_EQUAL(info.num_blocks, (info.realm_size + block_size - 1) / block_size);
    CHECK_EQUAL(info.file_size, util::File::get_size_static(state_realm_path));
    CHECK_LESS(info.file_size, info.realm_size);
    CHECK_EQUAL(info.realm_file_format, Group::get_current_file_format_version());

    {
        StateRealmFile file{state_realm_path};
        const _impl::StateRealmInfo& info_2 = file.get_info();
        CHECK_EQUAL(info_2.server_version.version, info.server_version.version);
        CHECK_EQUAL(info_2.server_version.salt, info.server_version.salt);
        CHECK_EQUAL(info_2.realm_file_format, info.realm_file_format);
        CHECK_EQUAL(info_2.realm_size, info.realm_size);
        CHECK_EQUAL(info_2.file_size, info.file_size);
        CHECK_EQUAL(info_2.block_size, info.block_size);
        CHECK_EQUAL(info_2.num_blocks, info.num_blocks);

        // Blocks can be read in any order
        std::vector<char> compressed, block;
        std::size_t last = info.num_blocks - 1;
        file.read_compressed_block(last, compressed);
        StateRealmFile::decompress_block(compressed, file.get_block_size(last), block);
        CHECK_EQUAL(block.size(), info.realm_size - last * block_size);
        file.read_compressed_block(0, compressed);
        StateRealmFile::decompress_block(compressed, file.get_block_size(0), block);
        CHECK_EQUAL(block.size(), block_size);

        // Of the wrong size, a block is refused
        CHECK_THROW(StateRealmFile::decompress_block(compressed, block_size - 1, block), StateRealmFormatError);
    }

    _impl::extract_state_realm(state_realm_path, extracted_path);
    DBRef extracted = DB::create(extracted_path);
    {
        TransactionRef rt_1 = source->start_read();
        TransactionRef rt_2 = extracted->start_read();
        CHECK(compare_groups(*rt_1, *rt_2, *test_context.logger));
        CHECK_EQUAL(rt_2->get_table("class_Person")->size(), 2000);
    }

    // The extracted Realm is a full fledged Realm, which can be written to
    {
        WriteTransaction wt{extracted};
        wt.get_table("class_Person")->create_object_with_primary_key("one more");
        wt.commit();
        CHECK_EQUAL(extracted->start_read()->get_table("class_Person")->size(), 2001);
    }
}


// An empty Realm makes a state Realm of a single block.
TEST(Sync_StateRealm_EmptyRealm)
{
    SHARED_GROUP_TEST_PATH(source_path);
    TEST_PATH(state_realm_path);
    SHARED_GROUP_TEST_PATH(extracted_path);

    DBRef source = DB::create(source_path);
    _impl::StateRealmInfo info = _impl::write_state_realm(*source->start_read(), {1, 2}, state_realm_path);
    CHECK_EQUAL(info.num_blocks, 1);
    _impl::extract_state_realm(state_realm_path, extracted_path);
    DBRef extracted = DB::create(extracted_path);
    CHECK_EQUAL(extracted->start_read()->size(), 0);
}


// A file that is not a valid state Realm is refused.
TEST(Sync_StateRealm_Invalid)
{
    SHARED_GROUP_TEST_PATH(source_path);
    TEST_PATH(state_realm_path);
    TEST_PATH(bad_path);

    DBRef source = DB::create(source_path);
    fill(source, 200);
    _impl::StateRealmInfo info =
        _impl::write_state_realm(*source->start_read(), {3, 4}, state_realm_path, /* block_size = */ 1024);
    std::string contents;
    {
        util::File file{state_realm_path};
        contents.resize(std::size_t(file.get_size()));
        file.read(0, contents.data(), contents.size());
    }

    auto write_bad = [&](const std::string& bad_contents) {
        util::File::try_remove(bad_path);
        util::File file{bad_path, util::File::mode_Write};
        file.write(0, bad_contents.data(), bad_contents.size());
    };

    // Empty
    write_bad("");
    CHECK_THROW(StateRealmFile{bad_path}, StateRealmFormatError);

    // Truncated
    write_bad(contents.substr(0, contents.size() - 1));
    CHECK_THROW(StateRealmFile{bad_path}, StateRealmFormatError);

    // Bad magic
    {
        std::string bad = contents;
        bad[0] = 'X';
        write_bad(bad);
        CHECK_THROW(StateRealmFile{bad_path}, StateRealmFormatError);
    }

    // Unknown format version
    {
        std::string bad = contents;
        bad[8] = char(99);
        write_bad(bad);
        CHECK_THROW(StateRealmFile{bad_path}, StateRealmFormatError);
    }

    // Number of blocks does not match the Realm size
    {
        std::string bad = contents;
        bad[44] = char(bad[44] + 1);
        write_bad(bad);
        CHECK_THROW(StateRealmFile{bad_path}, StateRealmFormatError);
    }

    // A corrupt block is found when it is decompressed
    {
        std::string bad = contents;
        bad[_impl::state_realm_header_size + 10] ^= 0x55;
        write_bad(bad);
        StateRealmFile file{bad_path};
        std::vector<char> compressed, block;
        file.read_compressed_block(0, compressed);
        CHECK_THROW(StateRealmFile::decompress_block(compressed, file.get_block_size(0), block),
                    StateRealmFormatError);
    }

    CHECK_GREATER(info.num_blocks, 1);
}


// Once changes have been integrated, the server makes a state Realm of the
// latest server version, and keeps the newest one and the one before it.
TEST(Sync_StateRealm_MadeByServer)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db);
    StateRealmWatcher watcher;
    ClientServerFixture::Config config;
    config.server_state_realm_interval = 0s;
    config.server_state_realm_callback = watcher.callback();
    ClientServerFixture fixture{dir, test_context, std::move(config)};
    fixture.start();
    std::string realm_path = fixture.map_virtual_to_real_path("/test");

    Session session = fixture.make_bound_session(db);
    for (int i = 0; i < 5; ++i) {
        write_object(db, session, i);
        session.wait_for_upload_complete_or_client_stopped();
        CHECK(watcher.wait_for("/test", version_type(i + 1)));
        std::vector<SaltedVersion> versions = list_state_realms(realm_path);
        CHECK_LESS_EQUAL(versions.size(), 2);
        CHECK(!versions.empty() && versions.back().version == version_type(i + 1));
    }

    // The newest one holds what the client has
    session.wait_for_download_complete_or_client_stopped();
    SaltedVersion server_version = get_server_version(realm_path);
    CHECK_EQUAL(server_version.version, 5);
    std::string state_realm_path = get_state_realm_path(realm_path, server_version);
    CHECK(util::File::exists(state_realm_path));
    SHARED_GROUP_TEST_PATH(extracted_path);
    _impl::extract_state_realm(state_realm_path, extracted_path);
    DBRef extracted = DB::create(extracted_path);
    {
        TransactionRef rt_1 = db->start_read();
        TransactionRef rt_2 = extracted->start_read();
        CHECK(compare_groups(*rt_1, *rt_2, *test_context.logger));
        CHECK_EQUAL(rt_2->get_table("class_Foo")->size(), 5);
    }

    // The state Realm directory is not mistaken for a Realm
    std::string root_dir = realm_path.substr(0, realm_path.size() - std::strlen("/test.realm"));
    CHECK(_impl::find_realm_files(root_dir) == std::set<std::string>{"/test"});
}


// No new state Realm is made sooner than the interval after the last one.
TEST(Sync_StateRealm_Interval)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db);
    StateRealmWatcher watcher;
    ClientServerFixture::Config config;
    config.server_state_realm_interval = 1h;
    config.server_state_realm_callback = watcher.callback();
    ClientServerFixture fixture{dir, test_context, std::move(config)};
    fixture.start();
    std::string realm_path = fixture.map_virtual_to_real_path("/test");

    Session session = fixture.make_bound_session(db);
    write_object(db, session, 1);
    session.wait_for_upload_complete_or_client_stopped();
    CHECK(watcher.wait_for("/test", 1));

    for (int i = 2; i <= 3; ++i) {
        write_object(db, session, i);
        session.wait_for_upload_complete_or_client_stopped();
        session.wait_for_download_complete_or_client_stopped();
    }
    CHECK_NOT(watcher.wait_for("/test", 2, 200ms));
    std::vector<SaltedVersion> versions = list_state_realms(realm_path);
    CHECK_EQUAL(versions.size(), 1);
    CHECK(!versions.empty() && versions.front().version == 1);
}


// A restarted server keeps the newest state Realm that it made, as long as its
// server version is still there, and removes everything else in the
// directory.
TEST(Sync_StateRealm_Restart)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db);
    std::string realm_path;
    SaltedVersion version_1;
    {
        StateRealmWatcher watcher;
        ClientServerFixture::Config config;
        config.server_state_realm_interval = 0s;
        config.server_state_realm_callback = watcher.callback();
        ClientServerFixture fixture{dir, test_context, std::move(config)};
        fixture.start();
        realm_path = fixture.map_virtual_to_real_path("/test");
        Session session = fixture.make_bound_session(db);
        write_object(db, session, 1);
        write_object(db, session, 2);
        session.wait_for_upload_complete_or_client_stopped();
        version_type version = get_server_version(realm_path).version;
        CHECK(watcher.wait_for("/test", version));
        std::vector<SaltedVersion> versions = list_state_realms(realm_path);
        CHECK(!versions.empty());
        if (!versions.empty())
            version_1 = versions.back();
    }

    // Leftovers, and state Realms of server versions that the history does
    // not have
    std::string state_dir = _impl::get_state_realm_dir(realm_path);
    std::string valid_path = get_state_realm_path(realm_path, version_1);
    auto copy_as = [&](SaltedVersion version) {
        util::File::copy(valid_path, get_state_realm_path(realm_path, version));
    };
    copy_as({version_1.version, version_1.salt + 1}); // Wrong salt
    copy_as({version_1.version + 10, 1});             // Later than the server version
    util::File::copy(valid_path, valid_path + ".tmp");
    util::File{util::File::resolve("junk", state_dir), util::File::mode_Write};

    {
        StateRealmWatcher watcher;
        ClientServerFixture::Config config;
        config.server_state_realm_interval = 0s;
        config.server_state_realm_callback = watcher.callback();
        ClientServerFixture fixture{dir, test_context, std::move(config)};
        fixture.start();
        Session session = fixture.make_bound_session(db);
        session.wait_for_download_complete_or_client_stopped();
        CHECK(watcher.wait_for("/test", version_1.version));
        CHECK(list_dir(state_dir) == std::vector<std::string>{_impl::get_state_realm_file_name(version_1)});

        // And goes on making new ones
        write_object(db, session, 3);
        session.wait_for_upload_complete_or_client_stopped();
        CHECK(watcher.wait_for("/test", version_1.version + 1));
    }
}


// The history is not trimmed beyond the newest state Realm.
TEST(Sync_StateRealm_LimitsTrimming)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db);
    FakeClock clock{std::chrono::seconds(1'000'000'000)};
    StateRealmWatcher watcher;
    ClientServerFixture::Config config;
    config.history_ttl = 15s;
    config.history_trim_interval = 1s;
    config.history_clock = &clock;
    config.server_state_realm_interval = 1h; // Only the first one
    config.server_state_realm_callback = watcher.callback();
    ClientServerFixture fixture{dir, test_context, std::move(config)};
    fixture.start();
    std::string realm_path = fixture.map_virtual_to_real_path("/test");

    Session session = fixture.make_bound_session(db);
    write_object(db, session, 1);
    session.wait_for_upload_complete_or_client_stopped();
    CHECK(watcher.wait_for("/test", 1));
    for (int i = 2; i <= 4; ++i) {
        clock.add_time(2s);
        write_object(db, session, i);
        session.wait_for_upload_complete_or_client_stopped();
        session.wait_for_download_complete_or_client_stopped();
    }

    HistoryContext context;
    _impl::ServerHistory history{context};
    DBRef server_db = DB::create(history, realm_path);
    auto contents = history.get_history_contents();
    CHECK_EQUAL(contents.history_base_version, 1);
    CHECK_EQUAL(contents.sync_history.size(), 3);
}


#if REALM_ENABLE_ENCRYPTION
// State Realms cannot be encrypted, so a server that encrypts its Realms makes
// none.
TEST(Sync_StateRealm_NoneWithEncryption)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db);
    ClientServerFixture::Config config;
    config.server_state_realm_interval = 0s;
    std::array<char, 64> key;
    std::memcpy(key.data(), crypt_key(true), key.size());
    config.server_encryption_key = key;
    ClientServerFixture fixture{dir, test_context, std::move(config)};
    fixture.start();
    std::string realm_path = fixture.map_virtual_to_real_path("/test");

    Session session = fixture.make_bound_session(db);
    write_object(db, session, 1);
    session.wait_for_upload_complete_or_client_stopped();
    session.wait_for_download_complete_or_client_stopped();
    CHECK_NOT(util::File::exists(_impl::get_state_realm_dir(realm_path)));
}
#endif

namespace {

// Counts the messages that contain some text, and passes everything on.
class CountingLogger : public util::Logger {
public:
    CountingLogger(std::shared_ptr<util::Logger> base, std::string text)
        : m_base{std::move(base)}
        , m_text{std::move(text)}
    {
        set_level_threshold(std::min(m_base->get_level_threshold(), Level::error));
    }

    std::size_t count() const noexcept
    {
        return m_count;
    }

protected:
    void do_log(const util::LogCategory& category, Level level, const std::string& message) override
    {
        if (message.find(m_text) != std::string::npos)
            ++m_count;
        if (level >= m_base->get_level_threshold())
            Logger::do_log(*m_base, category, level, message);
    }

private:
    const std::shared_ptr<util::Logger> m_base;
    const std::string m_text;
    std::atomic<std::size_t> m_count = 0;
};

} // unnamed namespace


// When the server fails to make state Realms, it tries again later, rather than
// right away.
TEST(Sync_StateRealm_MakerFails)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    auto logger = std::make_shared<CountingLogger>(test_context.logger, "Failed to make state Realm");
    ClientServerFixture::Config config;
    config.server_state_realm_interval = 0s;
    config.logger = logger;
    ClientServerFixture fixture{dir, test_context, std::move(config)};

    // A file where the directory of state Realms would be
    std::string realm_path = fixture.map_virtual_to_real_path("/test");
    util::File{_impl::get_state_realm_dir(realm_path), util::File::mode_Write};
    fixture.start();

    // Waits for the download, but not forever
    auto wait_for_download = [&](Session& session) {
        auto future = std::async(std::launch::async, [&] {
            session.wait_for_download_complete_or_client_stopped();
        });
        bool done = (future.wait_for(30s) == std::future_status::ready);
        if (!done)
            fixture.stop();
        return done;
    };

    Session session_1 = fixture.make_bound_session(db_1);
    CHECK(wait_for_download(session_1));
    write_object(db_1, session_1, 1);
    session_1.wait_for_upload_complete_or_client_stopped();

    Session session_2 = fixture.make_bound_session(db_2);
    CHECK(wait_for_download(session_2));
    CHECK_EQUAL(db_2->start_read()->get_table("class_Foo")->size(), 1);
    CHECK_GREATER_EQUAL(logger->count(), 1);
    CHECK_LESS_EQUAL(logger->count(), 2);
}
