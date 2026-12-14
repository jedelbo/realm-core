// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include "test.hpp"
#include "sync_fixtures.hpp"
#include "util/compare_groups.hpp"
#include "util/crypt_key.hpp"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <future>

#include <realm/db.hpp>
#include <realm/list.hpp>
#include <realm/sync/noinst/client_history_impl.hpp>
#include <realm/sync/noinst/server/server_history.hpp>
#include <realm/sync/noinst/server/state_realm.hpp>

// Tests of state Realms (_impl::StateRealmFile): the file format, how the
// server makes and keeps them, and how new clients start from them.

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
// none, and new clients download the history from the start.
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

    // So a new client downloads the history from the start
    TEST_CLIENT_DB(db_2);
    Session session_2 = fixture.make_bound_session(db_2);
    session_2.wait_for_download_complete_or_client_stopped();
    ReadTransaction rt{db_2};
    CHECK(rt.get_table("class_Foo") && rt.get_table("class_Foo")->size() == 1);
}
#endif


namespace {

// Counts the STATE blocks that a client session receives, and the state Realms
// it starts from, and can make it reconnect after the first block.
class StateBlockCounter {
public:
    bool reconnect_after_first = false;
    // Called after the first block
    std::function<void()> on_first_block;

    std::function<SyncClientHookAction(const SyncClientHookData&)> hook()
    {
        return [this](const SyncClientHookData& data) {
            if (data.event == SyncClientHookEvent::StateRealmApplied)
                ++m_applied;
            if (data.event != SyncClientHookEvent::StateBlockReceived)
                return SyncClientHookAction::NoAction;
            std::size_t n = ++m_count;
            if (on_first_block && n == 1)
                on_first_block();
            if (reconnect_after_first && n == 1)
                return SyncClientHookAction::TriggerReconnect;
            return SyncClientHookAction::NoAction;
        };
    }

    std::size_t count() const noexcept
    {
        return m_count;
    }

    // Times a downloaded state Realm was started from
    std::size_t applied() const noexcept
    {
        return m_applied;
    }

private:
    std::atomic<std::size_t> m_count{0};
    std::atomic<std::size_t> m_applied{0};
};

std::size_t count_objects(DBRef db, StringData table_name)
{
    ReadTransaction rt{db};
    ConstTableRef table = rt.get_table(table_name);
    return table ? table->size() : 0;
}

bool same_contents(unit_test::TestContext& test_context, DBRef db_1, DBRef db_2)
{
    TransactionRef rt_1 = db_1->start_read();
    TransactionRef rt_2 = db_2->start_read();
    return compare_groups(*rt_1, *rt_2, *test_context.logger);
}

// Fill "/test" through a client with enough data for a state Realm of several
// blocks, and wait for the server to make it. Returns the number of blocks.
std::size_t make_big_state_realm(unit_test::TestContext& test_context, ClientServerFixture& fixture,
                                 StateRealmWatcher& watcher, DBRef db, Session& session)
{
    fill(db, 10000);
    session.nonsync_transact_notify(db->get_version_of_latest_snapshot());
    session.wait_for_upload_complete_or_client_stopped();
    CHECK(watcher.wait_for("/test", 1));
    std::vector<SaltedVersion> versions = list_state_realms(fixture.map_virtual_to_real_path("/test"));
    CHECK_EQUAL(versions.size(), 1);
    if (versions.empty())
        return 0;
    StateRealmFile file{get_state_realm_path(fixture.map_virtual_to_real_path("/test"), versions.back())};
    std::size_t num_blocks = file.get_info().num_blocks;
    CHECK_GREATER_EQUAL(num_blocks, 3);
    return num_blocks;
}

ClientServerFixture::Config make_bootstrap_fixture_config(StateRealmWatcher& watcher)
{
    ClientServerFixture::Config config;
    config.server_state_realm_interval = 1h; // Only the first one
    config.server_state_realm_callback = watcher.callback();
    return config;
}

} // unnamed namespace


// A new client starts from the newest state Realm, then downloads what came
// after it, and syncs as usual.
TEST(Sync_StateRealm_Bootstrap)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_bootstrap_fixture_config(watcher)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    std::size_t num_blocks = make_big_state_realm(test_context, fixture, watcher, db_1, session_1);
    write_object(db_1, session_1, 1); // After the state Realm
    session_1.wait_for_upload_complete_or_client_stopped();

    StateBlockCounter counter;
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    std::mutex progress_mutex;
    std::vector<std::pair<std::uint_fast64_t, std::uint_fast64_t>> progress; // Downloaded, downloadable
    std::vector<double> estimates;
    config.progress_handler = [&](std::uint_fast64_t downloaded, std::uint_fast64_t downloadable, std::uint_fast64_t,
                                  std::uint_fast64_t, std::uint_fast64_t, double download_estimate, double,
                                  std::int64_t) {
        std::lock_guard lock{progress_mutex};
        progress.emplace_back(downloaded, downloadable);
        estimates.push_back(download_estimate);
    };
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(counter.count(), num_blocks);
    CHECK_EQUAL(counter.applied(), 1);

    // Progress is reported as the blocks come in, in bytes of the Realm file
    {
        std::lock_guard lock{progress_mutex};
        std::size_t num_state_reports = 0;
        double last_estimate = 0;
        for (std::size_t i = 0; i < progress.size(); ++i) {
            auto [downloaded, downloadable] = progress[i];
            CHECK_LESS_EQUAL(downloaded, downloadable);
            if (downloadable < 256 * 1024)
                break; // The history after the state Realm
            ++num_state_reports;
            CHECK_GREATER_EQUAL(estimates[i], last_estimate);
            last_estimate = estimates[i];
        }
        CHECK_EQUAL(num_state_reports, num_blocks);
        CHECK_EQUAL(last_estimate, 1.0);
    }
    session_1.wait_for_download_complete_or_client_stopped();
    CHECK(same_contents(test_context, db_1, db_2));
    CHECK_EQUAL(count_objects(db_2, "class_Person"), 10000);
    CHECK_EQUAL(count_objects(db_2, "class_Foo"), 1);

    write_object(db_2, session_2, 2);
    session_2.wait_for_upload_complete_or_client_stopped();
    session_1.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(count_objects(db_1, "class_Foo"), 2);
    CHECK(same_contents(test_context, db_1, db_2));
}


// After a reconnect, a client goes on with the download of a state Realm where
// it left off.
TEST(Sync_StateRealm_BootstrapResume)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_bootstrap_fixture_config(watcher)};
    fixture.start();

    // Both sessions are on the connection that is closed
    auto ignore_disconnect = [](ConnectionState, std::optional<SessionErrorInfo>) {};
    Session::Config config_1;
    config_1.connection_state_change_listener = ignore_disconnect;
    Session session_1 = fixture.make_bound_session(db_1, "/test", std::move(config_1));
    std::size_t num_blocks = make_big_state_realm(test_context, fixture, watcher, db_1, session_1);

    StateBlockCounter counter;
    counter.reconnect_after_first = true;
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    config.connection_state_change_listener = ignore_disconnect;
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
    session_2.wait_for_download_complete_or_client_stopped();
    // No block twice
    CHECK_EQUAL(counter.count(), num_blocks);
    CHECK_EQUAL(counter.applied(), 1);
    CHECK(same_contents(test_context, db_1, db_2));
}


// When the application writes to the Realm during the download, the state
// Realm is not used, and the client downloads the history from the start.
TEST(Sync_StateRealm_AppWritesDuringDownload)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_bootstrap_fixture_config(watcher)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    std::size_t num_blocks = make_big_state_realm(test_context, fixture, watcher, db_1, session_1);

    StateBlockCounter counter;
    counter.on_first_block = [&] {
        WriteTransaction wt{db_2};
        wt.get_group().add_table_with_primary_key("class_Bar", type_Int, "_id")->create_object_with_primary_key(1);
        wt.commit();
    };
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(counter.count(), num_blocks);
    CHECK_EQUAL(counter.applied(), 0);
    CHECK_EQUAL(count_objects(db_2, "class_Person"), 10000);
    CHECK_EQUAL(count_objects(db_2, "class_Bar"), 1);
    CHECK_NOT(util::File::exists(std::string(db_2_path) + ".state"));

    session_2.nonsync_transact_notify(db_2->get_version_of_latest_snapshot());
    session_2.wait_for_upload_complete_or_client_stopped();
    session_1.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(count_objects(db_1, "class_Bar"), 1);
    CHECK(same_contents(test_context, db_1, db_2));
}


// A client that has made changes of its own does not start from a state Realm,
// which would replace them.
TEST(Sync_StateRealm_NoBootstrapWithLocalChanges)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_bootstrap_fixture_config(watcher)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    make_big_state_realm(test_context, fixture, watcher, db_1, session_1);

    {
        WriteTransaction wt{db_2};
        wt.get_group().add_table_with_primary_key("class_Bar", type_Int, "_id")->create_object_with_primary_key(1);
        wt.commit();
    }
    StateBlockCounter counter;
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
    session_2.wait_for_upload_complete_or_client_stopped();
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(counter.count(), 0);
    CHECK_EQUAL(counter.applied(), 0);
    CHECK_EQUAL(count_objects(db_2, "class_Person"), 10000);
    session_1.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(count_objects(db_1, "class_Bar"), 1);
}


// A client whose only changes of its own are to the schema, as when an
// application opens a Realm with its schema, starts from a state Realm, and
// keeps the tables and columns that the state Realm does not have.
TEST(Sync_StateRealm_BootstrapWithSchema)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_bootstrap_fixture_config(watcher)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    std::size_t num_blocks = make_big_state_realm(test_context, fixture, watcher, db_1, session_1);

    // Some of what the state Realm has, and some more
    {
        WriteTransaction wt{db_2};
        TableRef persons = wt.get_group().add_table_with_primary_key("class_Person", type_String, "name");
        persons->add_column(type_Int, "age");
        persons->add_column(type_String, "nickname", true);
        wt.get_group().add_table_with_primary_key("class_Extra", type_Int, "_id");
        wt.commit();
    }
    StateBlockCounter counter;
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(counter.count(), num_blocks);
    CHECK_EQUAL(counter.applied(), 1);
    CHECK_EQUAL(count_objects(db_2, "class_Person"), 10000);
    CHECK_EQUAL(count_objects(db_2, "class_Pet"), 10000);
    {
        ReadTransaction rt{db_2};
        CHECK(rt.get_table("class_Person")->get_column_key("nickname"));
        CHECK(rt.get_table("class_Person")->get_column_key("tags"));
        CHECK(rt.get_table("class_Extra"));
    }

    // The additions are uploaded
    {
        WriteTransaction wt{db_2};
        wt.get_table("class_Extra")->create_object_with_primary_key(1);
        TableRef persons = wt.get_table("class_Person");
        persons->get_object_with_primary_key("person 1").set("nickname", "one");
        session_2.nonsync_transact_notify(wt.commit());
    }
    session_2.wait_for_upload_complete_or_client_stopped();
    session_1.wait_for_download_complete_or_client_stopped();
    CHECK(same_contents(test_context, db_1, db_2));
    CHECK_EQUAL(count_objects(db_1, "class_Extra"), 1);
}


namespace {

// Catches the first error that a session reports
class ErrorCatcher {
public:
    std::function<void(ConnectionState, std::optional<SessionErrorInfo>)> listener()
    {
        return [this](ConnectionState, std::optional<SessionErrorInfo> error) {
            if (!error)
                return;
            std::lock_guard lock{m_mutex};
            if (!m_error)
                m_error = std::move(error);
            m_cond.notify_all();
        };
    }

    std::optional<SessionErrorInfo> wait(std::chrono::seconds timeout = 30s)
    {
        std::unique_lock lock{m_mutex};
        m_cond.wait_for(lock, timeout, [&] {
            return m_error.has_value();
        });
        return m_error;
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cond;
    std::optional<SessionErrorInfo> m_error;
};

} // unnamed namespace


// A client whose schema does not agree with that of the state Realm reports
// it, as it would when it synced the history, instead of syncing the history,
// which it may no longer be able to.
TEST(Sync_StateRealm_SchemaMismatch)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_bootstrap_fixture_config(watcher)};
    fixture.start();

    // Of the schema of fill()
    Session session_1 = fixture.make_bound_session(db_1);
    fill(db_1, 100);
    session_1.nonsync_transact_notify(db_1->get_version_of_latest_snapshot());
    session_1.wait_for_upload_complete_or_client_stopped();
    CHECK(watcher.wait_for("/test", 1));

    struct Case {
        const char* what;
        std::function<void(Group&)> make_schema;
        std::string expected;
    };
    auto add_person = [](Group& g, DataType pk_type) {
        return g.add_table_with_primary_key("class_Person", pk_type, "name");
    };
    Case cases[] = {
        {"column type",
         [&](Group& g) {
             add_person(g, type_String)->add_column(type_String, "age");
         },
         "Property 'age' in class 'Person' is of type string on one side and type int on the other."},
        {"nullability",
         [&](Group& g) {
             add_person(g, type_String)->add_column(type_String, "notes", false);
         },
         "Property 'notes' in class 'Person' is nullable on one side and not on the other."},
        {"collection",
         [&](Group& g) {
             add_person(g, type_String)->add_column(type_String, "tags");
         },
         "Property 'tags' in class 'Person' is a single value on one side, and a list on the other."},
        {"link target",
         [&](Group& g) {
             TableRef other = g.add_table_with_primary_key("class_Other", type_Int, "_id");
             g.add_table_with_primary_key("class_Pet", type_ObjectId, "_id")->add_column(*other, "owner");
         },
         "Link property 'owner' in class 'Pet' points to class 'Other' on one side and to 'Person' on the other."},
        {"primary key type",
         [&](Group& g) {
             add_person(g, type_Int);
         },
         "'Person' has primary key 'name', which is of type int on one side and type string on the other."},
        {"embedded",
         [&](Group& g) {
             g.add_table("class_Pet", Table::Type::Embedded);
         },
         "'Pet' is an embedded table on one side, but not the other."},
    };
    for (const Case& c : cases) {
        test_context.logger->info("Schema mismatch of %1", c.what);
        SHARED_GROUP_TEST_PATH(db_2_path);
        DBRef db_2 = DB::create(make_client_replication(), db_2_path);
        {
            WriteTransaction wt{db_2};
            c.make_schema(wt.get_group());
            wt.commit();
        }
        StateBlockCounter counter;
        ErrorCatcher catcher;
        Session::Config config;
        config.on_sync_client_event_hook = counter.hook();
        config.connection_state_change_listener = catcher.listener();
        Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
        std::optional<SessionErrorInfo> error = catcher.wait();
        CHECK(error);
        if (!error)
            continue;
        CHECK_EQUAL(error->status, ErrorCodes::BadChangeset);
        CHECK_EQUAL(error->status.reason(), "Failed to start from state Realm: Schema mismatch: " + c.expected);
        CHECK(error->is_fatal);
        CHECK(error->server_requests_action == ProtocolErrorInfo::Action::ApplicationBug);
        CHECK_GREATER(counter.count(), 0);
        CHECK_EQUAL(counter.applied(), 0);
        // Did not go on to download the history
        CHECK_EQUAL(count_objects(db_2, "class_Person"), 0);
        CHECK_NOT(util::File::exists(std::string(db_2_path) + ".state"));
    }
}


// After a failure on its side, a client tries again to start from a state
// Realm, rather than downloading the history.
TEST(Sync_StateRealm_RetryAfterLocalFailure)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_bootstrap_fixture_config(watcher)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    std::size_t num_blocks = make_big_state_realm(test_context, fixture, watcher, db_1, session_1);

    // Where the downloaded state Realm goes, something that cannot be removed
    std::string state_path = std::string(db_2_path) + ".state";
    util::make_dir(state_path);
    std::string blocker = util::File::resolve("blocker", state_path);
    util::File{blocker, util::File::mode_Write};

    StateBlockCounter counter;
    ErrorCatcher catcher;
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    config.connection_state_change_listener = catcher.listener();
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
    std::optional<SessionErrorInfo> error = catcher.wait();
    CHECK(error);
    if (error) {
        CHECK_NOT(error->is_fatal);
        CHECK(error->server_requests_action == ProtocolErrorInfo::Action::Transient);
        CHECK(StringData(error->status.reason()).begins_with("Failed to start from state Realm: "));
    }
    util::File::remove(blocker);
    util::remove_dir(state_path);

    session_2.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(counter.applied(), 1);
    CHECK_EQUAL(counter.count(), num_blocks); // Not the block that could not be written
    CHECK(same_contents(test_context, db_1, db_2));
}


// With an older protocol, a new client downloads the history from the start.
TEST(Sync_StateRealm_NoBootstrapWithOldProtocol)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    ClientServerFixture::Config fixture_config = make_bootstrap_fixture_config(watcher);
    fixture_config.server_max_protocol_version = get_state_realm_protocol_version() - 1;
    ClientServerFixture fixture{dir, test_context, std::move(fixture_config)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    make_big_state_realm(test_context, fixture, watcher, db_1, session_1);

    StateBlockCounter counter;
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(counter.count(), 0);
    CHECK_EQUAL(counter.applied(), 0);
    CHECK(same_contents(test_context, db_1, db_2));
}


// A client that cannot read the file format of the state Realm downloads the
// history from the start instead, which it can while the history is whole.
TEST(Sync_StateRealm_FileFormatMismatch)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    ClientServerFixture::Config fixture_config = make_bootstrap_fixture_config(watcher);
    fixture_config.client_state_realm_file_format_version = Group::get_current_file_format_version() + 1;
    ClientServerFixture fixture{dir, test_context, std::move(fixture_config)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    make_big_state_realm(test_context, fixture, watcher, db_1, session_1);

    StateBlockCounter counter;
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(counter.count(), 0);
    CHECK_EQUAL(counter.applied(), 0);
    CHECK(same_contents(test_context, db_1, db_2));
}


// A client that comes back to resume the download of a state Realm that the
// server has since replaced, gets the newest one from the start.
TEST(Sync_StateRealm_ResumeAfterReplaced)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    MultiClientServerFixture::Config fixture_config;
    fixture_config.server_state_realm_interval = 0s;
    fixture_config.server_state_realm_callback = watcher.callback();
    // Client 0 writes, while client 1, which downloads, is held up
    MultiClientServerFixture fixture{2, 1, dir, test_context, std::move(fixture_config)};
    fixture.start();
    std::string realm_path = fixture.map_virtual_to_real_path(0, "/test");

    Session session_1 = fixture.make_bound_session(0, db_1, 0, "/test");
    fill(db_1, 10000);
    session_1.nonsync_transact_notify(db_1->get_version_of_latest_snapshot());
    session_1.wait_for_upload_complete_or_client_stopped();
    CHECK(watcher.wait_for("/test", 1));

    // Client 1 stops after the first block of the state Realm at version 1,
    // until the server has made two newer ones, and then reconnects.
    std::promise<void> first_block_promise;
    std::future<void> first_block = first_block_promise.get_future();
    std::promise<void> go_on_promise;
    std::shared_future<void> go_on = go_on_promise.get_future().share();
    StateBlockCounter counter;
    counter.reconnect_after_first = true;
    counter.on_first_block = [&first_block_promise, go_on] {
        first_block_promise.set_value();
        go_on.wait();
    };
    auto ignore_disconnect = [](ConnectionState, std::optional<SessionErrorInfo>) {};
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    config.connection_state_change_listener = ignore_disconnect;
    Session session_2 = fixture.make_bound_session(1, db_2, 0, "/test", std::move(config));
    CHECK(first_block.wait_for(30s) == std::future_status::ready);

    for (int i = 0; i < 2; ++i) {
        write_object(db_1, session_1, i);
        session_1.wait_for_upload_complete_or_client_stopped();
        CHECK(watcher.wait_for("/test", version_type(2 + i)));
    }
    std::size_t num_blocks = 0;
    {
        // The first one may still be there, if the server has not yet sent all
        // of it.
        std::vector<SaltedVersion> versions = list_state_realms(realm_path);
        CHECK(versions.size() == 2 || versions.size() == 3);
        if (!versions.empty()) {
            CHECK_EQUAL(versions.back().version, 3);
            num_blocks = StateRealmFile{get_state_realm_path(realm_path, versions.back())}.get_info().num_blocks;
        }
    }

    go_on_promise.set_value();
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(counter.count(), 1 + num_blocks);
    CHECK_EQUAL(counter.applied(), 1);
    CHECK(same_contents(test_context, db_1, db_2));
    CHECK_NOT(util::File::exists(std::string(db_2_path) + ".state"));

    // The first one is gone, at the latest once no session sends it
    std::vector<SaltedVersion> versions;
    for (int i = 0; i < 300; ++i) {
        versions = list_state_realms(realm_path);
        if (versions.size() == 2)
            break;
        std::this_thread::sleep_for(100ms);
    }
    CHECK_EQUAL(versions.size(), 2);
}


#if REALM_ENABLE_ENCRYPTION
// An encrypted client Realm can start from a state Realm, and stays encrypted.
TEST(Sync_StateRealm_BootstrapEncryptedClient)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    SHARED_GROUP_TEST_PATH(db_2_path);
    DBOptions options{crypt_key(true)};
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_bootstrap_fixture_config(watcher)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    std::size_t num_blocks = make_big_state_realm(test_context, fixture, watcher, db_1, session_1);

    {
        DBRef db_2 = DB::create(make_client_replication(), db_2_path, options);
        StateBlockCounter counter;
        Session::Config config;
        config.on_sync_client_event_hook = counter.hook();
        Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
        session_2.wait_for_download_complete_or_client_stopped();
        CHECK_EQUAL(counter.count(), num_blocks);
        CHECK_EQUAL(counter.applied(), 1);
        CHECK(same_contents(test_context, db_1, db_2));
        CHECK_NOT(util::File::exists(std::string(db_2_path) + ".state"));
    }

    // Without the key, it cannot be opened
    CHECK_THROW_ANY(DB::create(make_client_replication(), db_2_path));
    DBRef db_2 = DB::create(make_client_replication(), db_2_path, options);
    db_2->start_read()->verify();
    CHECK_EQUAL(count_objects(db_2, "class_Person"), 10000);
}


// The streaming footer at the end of a state Realm (16 bytes) can span two
// blocks. An encrypted client, which moves the footer to the end of a page,
// copes with that.
TEST(Sync_StateRealm_EncryptedClientFooterAcrossBlocks)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    SHARED_GROUP_TEST_PATH(db_2_path);
    DBOptions options{crypt_key(true)};

    // How big the state Realm is
    std::string realm_path;
    std::uint_fast64_t realm_size = 0;
    {
        StateRealmWatcher watcher;
        ClientServerFixture fixture{dir, test_context, make_bootstrap_fixture_config(watcher)};
        fixture.start();
        realm_path = fixture.map_virtual_to_real_path("/test");
        Session session_1 = fixture.make_bound_session(db_1);
        fill(db_1, 100);
        session_1.nonsync_transact_notify(db_1->get_version_of_latest_snapshot());
        session_1.wait_for_upload_complete_or_client_stopped();
        CHECK(watcher.wait_for("/test", 1));
        std::vector<SaltedVersion> versions = list_state_realms(realm_path);
        CHECK_EQUAL(versions.size(), 1);
        if (versions.empty())
            return;
        realm_size = StateRealmFile{get_state_realm_path(realm_path, versions.back())}.get_info().realm_size;
    }

    // The same state Realm, in three blocks, of which the last one holds the
    // second half of the footer. The size is a multiple of 8.
    CHECK_EQUAL(realm_size % 8, 0);
    std::size_t block_size = std::size_t(realm_size - 8) / 2;
    util::try_remove_dir_recursive(_impl::get_state_realm_dir(realm_path));
    StateRealmWatcher watcher;
    ClientServerFixture::Config config = make_bootstrap_fixture_config(watcher);
    config.server_state_realm_block_size = block_size;
    ClientServerFixture fixture{dir, test_context, std::move(config)};
    fixture.start();

    {
        DBRef db_2 = DB::create(make_client_replication(), db_2_path, options);
        StateBlockCounter counter;
        Session::Config session_config;
        session_config.on_sync_client_event_hook = counter.hook();
        Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(session_config));
        session_2.wait_for_download_complete_or_client_stopped();
        CHECK_EQUAL(counter.count(), 3);
        CHECK_EQUAL(counter.applied(), 1);
        CHECK(same_contents(test_context, db_1, db_2));
    }
    {
        std::vector<SaltedVersion> versions = list_state_realms(realm_path);
        CHECK_EQUAL(versions.size(), 1);
        if (!versions.empty()) {
            StateRealmFile file{get_state_realm_path(realm_path, versions.back())};
            CHECK_EQUAL(file.get_info().realm_size, realm_size);
            CHECK_EQUAL(file.get_info().num_blocks, 3);
        }
    }
    DBRef db_2 = DB::create(make_client_replication(), db_2_path, options);
    db_2->start_read()->verify();
    CHECK_EQUAL(count_objects(db_2, "class_Person"), 100);
}
#endif // REALM_ENABLE_ENCRYPTION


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


// When the server fails to make state Realms, new clients download the history,
// as long as it is whole, rather than waiting for one. The server tries again
// later, rather than right away.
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
    CHECK_EQUAL(count_objects(db_2, "class_Foo"), 1);
    CHECK_GREATER_EQUAL(logger->count(), 1);
    CHECK_LESS_EQUAL(logger->count(), 2);
}


// A partly downloaded state Realm is removed when the session ends, as a later
// one cannot resume it, and so is one that an earlier process left.
TEST(Sync_StateRealm_PartialDownloadRemoved)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    TEST_CLIENT_DB(db_3);
    StateRealmWatcher watcher;
    ClientServerFixture fixture{dir, test_context, make_bootstrap_fixture_config(watcher)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    make_big_state_realm(test_context, fixture, watcher, db_1, session_1);

    auto wait_until_removed = [](const std::string& path) {
        for (int i = 0; i < 300; ++i) {
            if (!util::File::exists(path))
                return true;
            std::this_thread::sleep_for(10ms);
        }
        return false;
    };

    // The session ends during the download, which is never applied here
    std::string state_path_2 = std::string(db_2_path) + ".state";
    {
        std::promise<bool> first_block;
        std::atomic<int> num_blocks = 0;
        Session::Config config;
        config.on_sync_client_event_hook = [&](const SyncClientHookData& data) {
            if (data.event != SyncClientHookEvent::StateBlockReceived)
                return SyncClientHookAction::NoAction;
            if (++num_blocks == 1)
                first_block.set_value(util::File::exists(state_path_2));
            return SyncClientHookAction::EarlyReturn;
        };
        Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
        auto future = first_block.get_future();
        CHECK(future.wait_for(30s) == std::future_status::ready && future.get());
    }
    CHECK(wait_until_removed(state_path_2));
    CHECK_EQUAL(count_objects(db_2, "class_Person"), 0);

    // A Realm with changes of its own does not start from a state Realm. A
    // partly downloaded one is still removed.
    std::string state_path_3 = std::string(db_3_path) + ".state";
    util::File{state_path_3, util::File::mode_Write}.write(0, "partial", 7);
    {
        WriteTransaction wt{db_3};
        wt.get_group().add_table_with_primary_key("class_Bar", type_Int, "_id")->create_object_with_primary_key(1);
        wt.commit();
    }
    Session session_3 = fixture.make_bound_session(db_3);
    session_3.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(count_objects(db_3, "class_Person"), 10000);
    CHECK_NOT(util::File::exists(state_path_3));
}


namespace {

version_type get_history_base_version(const std::string& realm_path)
{
    HistoryContext context;
    _impl::ServerHistory history{context};
    DBRef db = DB::create(history, realm_path);
    return history.get_history_base_version();
}

ClientServerFixture::Config make_trimming_fixture_config(StateRealmWatcher& watcher, FakeClock& clock)
{
    ClientServerFixture::Config config = make_bootstrap_fixture_config(watcher);
    config.history_ttl = 15s;
    config.history_trim_interval = 1s;
    config.history_clock = &clock;
    return config;
}

// A state Realm of several blocks at server version 1, up to which the history
// is trimmed, so that new clients cannot do without it. Returns the number of
// blocks.
std::size_t make_trimmed_big_state_realm(unit_test::TestContext& test_context, ClientServerFixture& fixture,
                                         StateRealmWatcher& watcher, FakeClock& clock, DBRef db, Session& session)
{
    std::size_t num_blocks = make_big_state_realm(test_context, fixture, watcher, db, session);
    session.wait_for_download_complete_or_client_stopped();
    // The history is trimmed by a timer, as no one uploads
    clock.add_time(2s);
    std::string realm_path = fixture.map_virtual_to_real_path("/test");
    bool trimmed = false;
    for (int i = 0; i < 300 && !trimmed; ++i) {
        trimmed = (get_history_base_version(realm_path) == 1);
        if (!trimmed)
            std::this_thread::sleep_for(100ms);
    }
    CHECK(trimmed);
    return num_blocks;
}

} // unnamed namespace


// A state Realm that has gone missing is made again, and a new client, which
// cannot do without it, waits for it.
TEST(Sync_StateRealm_MissingIsMadeAgain)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    FakeClock clock{1'000'000'000s};
    ClientServerFixture fixture{dir, test_context, make_trimming_fixture_config(watcher, clock)};
    fixture.start();
    std::string realm_path = fixture.map_virtual_to_real_path("/test");

    Session session_1 = fixture.make_bound_session(db_1);
    std::size_t num_blocks = make_trimmed_big_state_realm(test_context, fixture, watcher, clock, db_1, session_1);
    std::vector<SaltedVersion> versions = list_state_realms(realm_path);
    CHECK_EQUAL(versions.size(), 1);
    if (versions.empty())
        return;
    util::File::remove(get_state_realm_path(realm_path, versions.back()));

    StateBlockCounter counter;
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(counter.count(), num_blocks);
    CHECK_EQUAL(counter.applied(), 1);
    CHECK(same_contents(test_context, db_1, db_2));
    std::vector<SaltedVersion> versions_2 = list_state_realms(realm_path);
    CHECK(versions_2.size() == 1 && versions_2.back().version == 1); // At the same version
}


// When the server fails to read a block of a state Realm, the client tries
// again later, and gets one made again at the same server version from the
// start, as its bytes may differ.
TEST(Sync_StateRealm_UnreadableBlockStartsOver)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    FakeClock clock{1'000'000'000s};
    ClientServerFixture::Config fixture_config = make_trimming_fixture_config(watcher, clock);
    std::atomic<bool> armed{false}, truncated{false};
    fixture_config.server_state_block_callback = [&](std::string_view, const std::string& path,
                                                     std::uint_fast64_t block_index) {
        if (block_index == 2 && armed && !truncated.exchange(true))
            util::File{path, util::File::mode_Update}.resize(0);
    };
    ClientServerFixture fixture{dir, test_context, std::move(fixture_config)};
    fixture.start();

    Session session_1 = fixture.make_bound_session(db_1);
    std::size_t num_blocks = make_trimmed_big_state_realm(test_context, fixture, watcher, clock, db_1, session_1);
    CHECK_GREATER(num_blocks, 2);

    armed = true;
    StateBlockCounter counter;
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    config.connection_state_change_listener = [](ConnectionState, std::optional<SessionErrorInfo>) {};
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK(truncated);
    CHECK_EQUAL(counter.count(), 2 + num_blocks); // Blocks 0 and 1 twice
    CHECK_EQUAL(counter.applied(), 1);
    CHECK(same_contents(test_context, db_1, db_2));
}


// The server makes state Realms of the latest version in the file, which may
// be one that it has not exposed to clients yet. Such a state Realm is not
// offered until it has, as a client that started from it would name a server
// version unknown to the server, which would take that for a client reset.
TEST(Sync_StateRealm_NotOfferedBeforeExposed)
{
    TEST_DIR(dir);
    TEST_CLIENT_DB(db_1);
    TEST_CLIENT_DB(db_2);
    StateRealmWatcher watcher;
    FakeClock clock{1'000'000'000s};
    ClientServerFixture fixture{dir, test_context, make_trimming_fixture_config(watcher, clock)};
    fixture.start();
    std::string realm_path = fixture.map_virtual_to_real_path("/test");

    Session session_1 = fixture.make_bound_session(db_1);
    make_trimmed_big_state_realm(test_context, fixture, watcher, clock, db_1, session_1);

    // Client 2 has a client file identifier, so that its session makes the
    // server do no work on the file, which would have it see the change below.
    // It is that of a client that has gone away, and never uploaded, as the
    // fresh copy of a client reset does not.
    {
        TEST_CLIENT_DB(db_3);
        {
            Session::Config config;
            config.fresh_realm_download = true;
            Session session_3 = fixture.make_bound_session(db_3, "/test", std::move(config));
            session_3.wait_for_download_complete_or_client_stopped();
        }
        auto get_history = [](DBRef db) -> ClientHistory& {
            return static_cast<ClientReplication&>(*db->get_replication()).get_history();
        };
        version_type current_client_version;
        SaltedFileIdent client_file_ident;
        SyncProgress progress;
        get_history(db_3).get_status(current_client_version, client_file_ident, progress);
        get_history(db_2).set_client_file_ident(client_file_ident);
    }

    // A change that the server does not know of, as if it was still being
    // integrated
    {
        HistoryContext context;
        _impl::ServerHistory history{context};
        DBRef db = DB::create(history, realm_path);
        WriteTransaction wt{db};
        wt.get_table("class_Person")->create_object_with_primary_key("external");
        wt.commit();
    }
    CHECK_EQUAL(get_server_version(realm_path).version, 2);

    // A new client, for which the server makes a state Realm, as the old one
    // is gone, and waits for it, as the history is trimmed
    std::vector<SaltedVersion> versions = list_state_realms(realm_path);
    CHECK_EQUAL(versions.size(), 1);
    if (versions.empty())
        return;
    util::File::remove(get_state_realm_path(realm_path, versions.back()));
    StateBlockCounter counter;
    std::promise<void> first_block;
    counter.on_first_block = [&] {
        first_block.set_value();
    };
    Session::Config config;
    config.on_sync_client_event_hook = counter.hook();
    Session session_2 = fixture.make_bound_session(db_2, "/test", std::move(config));
    // It is made, but not offered
    bool made = false;
    for (int i = 0; i < 300 && !made; ++i) {
        std::vector<SaltedVersion> versions_2 = list_state_realms(realm_path);
        made = (!versions_2.empty() && versions_2.back().version == 2);
        if (!made)
            std::this_thread::sleep_for(100ms);
    }
    CHECK(made);
    CHECK_NOT(watcher.wait_for("/test", 2, 500ms)); // Reported when offered
    auto future = first_block.get_future();
    CHECK(future.wait_for(0s) == std::future_status::timeout);

    // Now it is known
    fixture.inform_server_about_external_change("/test");
    session_2.wait_for_download_complete_or_client_stopped();
    CHECK_EQUAL(counter.applied(), 1);
    session_1.wait_for_download_complete_or_client_stopped();
    CHECK(same_contents(test_context, db_1, db_2));
    CHECK_EQUAL(count_objects(db_2, "class_Person"), 10001);
}
