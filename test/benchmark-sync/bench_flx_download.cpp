// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

// Benchmarks of flexible sync downloads, against partition-based sync of the
// same data as the baseline.
//
// Each scenario reports two measurements:
//  - ServerCpu: the CPU time of the server's event loop thread, which is
//    where downloads are filtered and sent. The integration of uploads runs
//    in another thread, and is not part of it.
//  - Wall: the time until all clients have what they wait for. It includes
//    the work of the clients.
//
// The clients that download (readers) are sessions of one sync client, so
// they integrate one at a time. The writer uses partition-based sync, and a
// sync client of its own.
//
// The data is items, each with an owner. A flexible sync reader subscribes to
// the items of its own owner (flx_own), or to all items (flx_all). Readers
// have different owners. The tests are named by the scenario, the number of
// readers, and the kind of reader.

#include "../util/benchmark_results.hpp"
#include "../util/timer.hpp"
#include "../util/test_path.hpp"
#include "../util/unit_test.hpp"
#include "../test_all.hpp"
#include "../sync_fixtures.hpp"

#include <realm/sync/subscriptions.hpp>

#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace realm;
using namespace realm::sync;
using namespace realm::test_util::unit_test;
using namespace realm::fixtures;

extern unsigned int unit_test_random_seed;

namespace bench {

static std::unique_ptr<BenchmarkResults> results;

constexpr int num_iterations = 3;

// The number of owners of the items. More than there are readers.
constexpr int num_owners = 100;

enum class Mode { partition, flx_all, flx_own };

// The CPU time of the threads of this process that have the name, in seconds
double thread_cpu_seconds(std::string_view name)
{
    double total = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task")) {
        std::ifstream comm(entry.path() / "comm");
        std::string thread_name;
        std::getline(comm, thread_name);
        if (thread_name != name)
            continue;
        // Nanoseconds on the CPU, then waiting, then time slices
        std::ifstream schedstat(entry.path() / "schedstat");
        std::uint64_t nanoseconds = 0;
        schedstat >> nanoseconds;
        total += double(nanoseconds) / 1e9;
    }
    return total;
}

// See MultiClientServerFixture::run_server()
double server_cpu_seconds()
{
    return thread_cpu_seconds("server");
}

// Turns the recording of `perf record` on and off, so that a profile has the
// measurements, but not the setup of the scenarios. That happens when the
// environment variables BENCH_PERF_CTL and BENCH_PERF_ACK name the FIFOs of
// --control, as in
//
//   mkfifo ctl ack
//   BENCH_PERF_CTL=ctl BENCH_PERF_ACK=ack \
//       perf record -D -1 --control fifo:ctl,ack -g realm-benchmark-flx
class PerfControl {
public:
    static void enable()
    {
        send("enable");
    }

    static void disable()
    {
        send("disable");
    }

private:
    static void send(const char* command)
    {
        const char* ctl = std::getenv("BENCH_PERF_CTL");
        const char* ack = std::getenv("BENCH_PERF_ACK");
        if (!ctl || !ack)
            return;
        std::ofstream{ctl} << command << '\n' << std::flush;
        // Waits until perf has done it
        std::string reply;
        std::ifstream{ack} >> reply;
    }
};

class Measurement {
public:
    explicit Measurement(std::string ident)
        : m_ident{std::move(ident)}
    {
        PerfControl::enable();
    }

    void submit()
    {
        PerfControl::disable();
        double wall = m_timer.get_elapsed_time();
        double cpu = server_cpu_seconds() - m_cpu;
        results->submit((m_ident + "_ServerCpu").c_str(), cpu);
        results->submit((m_ident + "_Wall").c_str(), wall);
    }

    static void finish(const std::string& ident)
    {
        results->finish(ident + "_ServerCpu", ident + " cpu", "server_cpu_secs");
        results->finish(ident + "_Wall", ident + " wall", "runtime_secs");
    }

private:
    std::string m_ident;
    double m_cpu = server_cpu_seconds();
    test_util::Timer m_timer{test_util::Timer::type_RealTime};
};

void add_schema(DBRef db)
{
    WriteTransaction wt{db};
    if (wt.has_table("class_Item"))
        return;
    TableRef item = wt.get_group().add_table_with_primary_key("class_Item", type_Int, "_id");
    item->add_column(type_Int, "owner");
    item->add_column(type_Int, "value");
    item->add_column(type_String, "name");
    wt.commit();
}

// Makes changes, through partition-based sync
class Writer {
public:
    Writer(DBRef db, Session& session, unsigned seed)
        : m_db{std::move(db)}
        , m_session{session}
        , m_random{seed}
    {
        WriteTransaction wt{m_db};
        TableRef item = wt.get_group().add_table_with_primary_key("class_Item", type_Int, "_id");
        m_owner = item->add_column(type_Int, "owner");
        m_value = item->add_column(type_Int, "value");
        m_name = item->add_column(type_String, "name");
        m_session.nonsync_transact_notify(wt.commit());
    }

    // Creates items, a thousand in each transaction
    void populate(int num_items)
    {
        for (int i = 0; i < num_items; i += 1000) {
            WriteTransaction wt{m_db};
            TableRef item = wt.get_table("class_Item");
            for (int j = i; j < std::min(num_items, i + 1000); ++j)
                create(*item);
            m_session.nonsync_transact_notify(wt.commit());
        }
        m_session.wait_for_upload_complete_or_client_stopped();
    }

    // Changes random items, also their owners now and then, and replaces
    // some. With `paced`, waits for the upload of each transaction before the
    // next.
    void churn(int num_transactions, int changes_per_transaction, bool paced)
    {
        for (int i = 0; i < num_transactions; ++i) {
            WriteTransaction wt{m_db};
            TableRef item = wt.get_table("class_Item");
            for (int j = 0; j < changes_per_transaction; ++j) {
                Obj obj = item->get_object(size_t(pick(int(item->size()))));
                int what = pick(100);
                if (what < 80) {
                    obj.set(m_value, int64_t(pick(1000)));
                }
                else if (what < 93) {
                    obj.set(m_name, name());
                }
                else if (what < 95) {
                    obj.set(m_owner, int64_t(pick(num_owners)));
                }
                else {
                    obj.remove();
                    create(*item);
                }
            }
            m_session.nonsync_transact_notify(wt.commit());
            if (paced)
                m_session.wait_for_upload_complete_or_client_stopped();
        }
        m_session.wait_for_upload_complete_or_client_stopped();
    }

private:
    DBRef m_db;
    Session& m_session;
    std::mt19937 m_random;
    ColKey m_owner, m_value, m_name;
    int m_next_key = 0;

    int pick(int n)
    {
        return std::uniform_int_distribution<int>(0, n - 1)(m_random);
    }

    std::string name()
    {
        return std::string(100, char('a' + pick(26)));
    }

    void create(Table& item)
    {
        int key = m_next_key++;
        Obj obj = item.create_object_with_primary_key(int64_t(key));
        obj.set(m_owner, int64_t(key % num_owners));
        obj.set(m_value, int64_t(pick(1000)));
        obj.set(m_name, name());
    }
};

MultiClientServerFixture::Config fixture_config()
{
    MultiClientServerFixture::Config config;
    // No access tokens
    config.server_public_key_path = "";
    return config;
}

// A server, a writer, and readers that download what the writer writes
class Harness {
public:
    Harness(TestContext& test_context, const std::string& dir, Mode mode, int num_readers)
        : m_test_context{test_context}
        , m_mode{mode}
        , m_fixture{2, 1, dir, test_context, fixture_config()}
        , m_writer_path{test_util::get_test_path(test_context.get_test_name(), ".writer.realm")}
        , m_writer_db{DB::create(make_client_replication(), m_writer_path)}
        , m_writer_session{m_fixture.make_bound_session(0, m_writer_db, 0, "/test")}
        , m_writer{m_writer_db, m_writer_session, unit_test_random_seed}
    {
        m_fixture.start();
        for (int k = 0; k < num_readers; ++k)
            m_readers.push_back(make_reader(k, "reader_" + std::to_string(k)));
    }

    Writer& writer() noexcept
    {
        return m_writer;
    }

    // Connects the readers, and waits until each has downloaded everything,
    // and, with flexible sync, has the objects of its queries
    void connect_readers()
    {
        for (Reader& reader : m_readers)
            start_session(reader);
        for (Reader& reader : m_readers)
            wait_for_reader(reader);
    }

    void disconnect_readers()
    {
        for (Reader& reader : m_readers)
            reader.session.reset();
    }

    void wait_for_readers()
    {
        for (Reader& reader : m_readers)
            wait_for_reader(reader);
    }

    // A new reader that downloads everything for owner `k`, from the start,
    // and then goes away
    void bootstrap_reader(int k, const std::string& name)
    {
        Reader reader = make_reader(k, name);
        start_session(reader);
        wait_for_reader(reader);
        check_reader(reader);
    }

    // Changes the query of the first reader to the items of owner `k`, and
    // waits until it has them
    void change_query(int k)
    {
        Reader& reader = m_readers.front();
        REALM_ASSERT(m_mode == Mode::flx_own);
        reader.owner = k;
        subscribe(reader, k);
        wait_for_reader(reader);
    }

    // Checks that the connected readers have the items that they are to
    // have, once they have caught up
    void check_readers()
    {
        for (const Reader& reader : m_readers)
            check_reader(reader);
    }

private:
    struct Reader {
        std::unique_ptr<test_util::DBTestPathGuard> path;
        DBRef db;
        std::shared_ptr<SubscriptionStore> store;
        std::optional<Session> session;
        int owner = 0;
    };

    TestContext& m_test_context;
    const Mode m_mode;
    MultiClientServerFixture m_fixture;
    test_util::DBTestPathGuard m_writer_path;
    DBRef m_writer_db;
    Session m_writer_session;
    Writer m_writer;
    std::vector<Reader> m_readers;

    // A reader with its subscriptions, if any, but no session. Like an
    // application, a flexible sync reader has the schema and its queries
    // before it connects.
    Reader make_reader(int k, const std::string& name)
    {
        Reader reader;
        reader.path = std::make_unique<test_util::DBTestPathGuard>(
            test_util::get_test_path(m_test_context.get_test_name(), "." + name + ".realm"));
        reader.db = DB::create(make_client_replication(), *reader.path);
        reader.owner = k;
        if (m_mode != Mode::partition) {
            add_schema(reader.db);
            reader.store = SubscriptionStore::create(reader.db);
            subscribe(reader, k);
        }
        return reader;
    }

    void subscribe(Reader& reader, int k)
    {
        auto rt = reader.db->start_read();
        ConstTableRef item = rt->get_table("class_Item");
        auto subs = reader.store->get_latest().make_mutable_copy();
        subs.clear();
        if (m_mode == Mode::flx_all)
            subs.insert_or_assign(item->where());
        else
            subs.insert_or_assign(item->where().equal(item->get_column_key("owner"), int64_t(k)));
        subs.commit();
    }

    void start_session(Reader& reader)
    {
        reader.session.emplace(m_fixture.make_session(1, 0, reader.db, "/test", {}, reader.store));
    }

    void wait_for_reader(Reader& reader)
    {
        if (reader.store) {
            auto state =
                reader.store->get_latest().get_state_change_notification(SubscriptionSet::State::Complete).get();
            REALM_ASSERT_RELEASE(state == SubscriptionSet::State::Complete);
        }
        reader.session->wait_for_download_complete_or_client_stopped();
    }

    void check_reader(const Reader& reader)
    {
        TestContext& test_context = m_test_context;
        auto count = [&](const DBRef& db) {
            ReadTransaction rt{db};
            ConstTableRef item = rt.get_table("class_Item");
            if (m_mode != Mode::flx_own)
                return item->size();
            return item->where().equal(item->get_column_key("owner"), int64_t(reader.owner)).count();
        };
        size_t expected = count(m_writer_db);
        CHECK_GREATER(expected, 0);
        CHECK_EQUAL(count(reader.db), expected);
        if (m_mode == Mode::flx_own)
            CHECK_EQUAL(ReadTransaction(reader.db).get_table("class_Item")->size(), expected);
    }
};

// Readers that were offline come back to 1000 transactions of 10 changes
// each, to 10000 items
void catch_up(TestContext& test_context, Mode mode, int num_readers)
{
    std::string id = test_context.test_details.test_name;
    TEST_DIR(dir);
    Harness harness{test_context, dir, mode, num_readers};
    harness.writer().populate(10000);
    harness.connect_readers();
    harness.disconnect_readers();
    for (int i = 0; i < num_iterations; ++i) {
        harness.writer().churn(1000, 10, false);
        Measurement measurement{id};
        harness.connect_readers();
        measurement.submit();
        harness.check_readers();
        harness.disconnect_readers();
    }
    Measurement::finish(id);
}

// Readers stay connected while the writer makes 200 transactions of 10
// changes each, to 10000 items, one at a time
void steady_state(TestContext& test_context, Mode mode, int num_readers)
{
    std::string id = test_context.test_details.test_name;
    TEST_DIR(dir);
    Harness harness{test_context, dir, mode, num_readers};
    harness.writer().populate(10000);
    harness.connect_readers();
    for (int i = 0; i < num_iterations; ++i) {
        Measurement measurement{id};
        harness.writer().churn(200, 10, true);
        harness.wait_for_readers();
        measurement.submit();
        harness.check_readers();
    }
    Measurement::finish(id);
}

// A new reader downloads 100000 items, created in 100 transactions, and
// changed by 1000 more of 10 changes each
void bootstrap(TestContext& test_context, Mode mode)
{
    std::string id = test_context.test_details.test_name;
    TEST_DIR(dir);
    Harness harness{test_context, dir, mode, 0};
    harness.writer().populate(100000);
    harness.writer().churn(1000, 10, false);
    for (int i = 0; i < num_iterations; ++i) {
        Measurement measurement{id};
        harness.bootstrap_reader(i, "new_reader_" + std::to_string(i));
        measurement.submit();
    }
    Measurement::finish(id);
}

// A reader changes its query from the items of one owner to those of
// another, of 100000 items. Nothing has changed since its last download.
void query_change(TestContext& test_context)
{
    std::string id = test_context.test_details.test_name;
    TEST_DIR(dir);
    Harness harness{test_context, dir, Mode::flx_own, 1};
    harness.writer().populate(100000);
    harness.connect_readers();
    for (int i = 0; i < num_iterations; ++i) {
        Measurement measurement{id};
        harness.change_query(i + 1);
        measurement.submit();
        harness.check_readers();
    }
    Measurement::finish(id);
}

} // namespace bench

#define BENCH_FLX(scenario, num_readers, mode)                                                                       \
    TEST(Flx_##scenario##_##num_readers##_##mode)                                                                    \
    {                                                                                                                \
        bench::scenario(test_context, bench::Mode::mode, num_readers);                                               \
    }

BENCH_FLX(catch_up, 1, partition)
BENCH_FLX(catch_up, 1, flx_all)
BENCH_FLX(catch_up, 1, flx_own)
BENCH_FLX(catch_up, 10, partition)
BENCH_FLX(catch_up, 10, flx_all)
BENCH_FLX(catch_up, 10, flx_own)

BENCH_FLX(steady_state, 1, partition)
BENCH_FLX(steady_state, 1, flx_all)
BENCH_FLX(steady_state, 1, flx_own)
BENCH_FLX(steady_state, 10, partition)
BENCH_FLX(steady_state, 10, flx_all)
BENCH_FLX(steady_state, 10, flx_own)
BENCH_FLX(steady_state, 50, partition)
BENCH_FLX(steady_state, 50, flx_own)

TEST(Flx_bootstrap_partition)
{
    bench::bootstrap(test_context, bench::Mode::partition);
}

TEST(Flx_bootstrap_flx_all)
{
    bench::bootstrap(test_context, bench::Mode::flx_all);
}

TEST(Flx_bootstrap_flx_own)
{
    bench::bootstrap(test_context, bench::Mode::flx_own);
}

TEST(Flx_query_change)
{
    bench::query_change(test_context);
}

int main()
{
    // One scenario at a time, and the same changes in each run, unless
    // asked otherwise
    setenv("UNITTEST_THREADS", "1", 0);
    setenv("UNITTEST_RANDOM_SEED", "1", 0);
    std::string results_file_stem = realm::test_util::get_test_path_prefix() + "results";
    bench::results = std::make_unique<BenchmarkResults>(60, "benchmark-flx", results_file_stem.c_str());
    auto exit_status = test_all();
    // Save to file when deallocated.
    bench::results.reset();
    return exit_status;
}
