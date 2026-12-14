// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#include <realm/sync/noinst/server/state_realm.hpp>

#include <algorithm>
#include <cstring>
#include <ostream>
#include <streambuf>

#include <realm/db.hpp>
#include <realm/transaction.hpp>
#include <realm/util/compression.hpp>
#include <realm/util/random.hpp>
#include <realm/util/scope_exit.hpp>

using namespace realm;
using namespace realm::_impl;

namespace {

constexpr char g_magic[8] = {'R', 'L', 'M', 'S', 'T', 'A', 'T', 'E'};
constexpr std::size_t g_index_entry_size = 12;
constexpr int g_compression_level = 6;
constexpr std::string_view g_state_realm_suffix = ".state";
constexpr std::string_view g_temp_suffix = ".tmp";


void put_u32(char* p, std::uint_fast32_t value) noexcept
{
    for (int i = 0; i < 4; ++i)
        p[i] = char((value >> (8 * i)) & 0xFF);
}

void put_u64(char* p, std::uint_fast64_t value) noexcept
{
    for (int i = 0; i < 8; ++i)
        p[i] = char((value >> (8 * i)) & 0xFF);
}

std::uint_fast32_t get_u32(const char* p) noexcept
{
    std::uint_fast32_t value = 0;
    for (int i = 0; i < 4; ++i)
        value |= std::uint_fast32_t(static_cast<unsigned char>(p[i])) << (8 * i);
    return value;
}

std::uint_fast64_t get_u64(const char* p) noexcept
{
    std::uint_fast64_t value = 0;
    for (int i = 0; i < 8; ++i)
        value |= std::uint_fast64_t(static_cast<unsigned char>(p[i])) << (8 * i);
    return value;
}


// Header field offsets
constexpr std::size_t g_magic_offset = 0;
constexpr std::size_t g_format_version_offset = 8;
constexpr std::size_t g_realm_file_format_offset = 12;
constexpr std::size_t g_server_version_offset = 16;
constexpr std::size_t g_salt_offset = 24;
constexpr std::size_t g_realm_size_offset = 32;
constexpr std::size_t g_block_size_offset = 40;
constexpr std::size_t g_num_blocks_offset = 44;
constexpr std::size_t g_index_offset_offset = 48;
static_assert(g_index_offset_offset + 8 <= state_realm_header_size);


// Compresses what is written to it, block by block, into a state Realm file,
// after the space left for the header.
class BlockCompressor final : public std::streambuf {
public:
    BlockCompressor(util::File& file, std::size_t block_size, const std::atomic<bool>* stop)
        : m_file{file}
        , m_block_size{block_size}
        , m_stop{stop}
        , m_block(block_size)                                         // Throws
        , m_compressed(util::compression::compress_bound(block_size)) // Throws
    {
        REALM_ASSERT(block_size > 0);
        REALM_ASSERT(!m_compressed.empty());
        reset_put_area();
    }

    // Compress the last block, which may be shorter than the others.
    void finish()
    {
        if (pptr() > pbase())
            flush_block(); // Throws
    }

    std::uint_fast64_t get_realm_size() const noexcept
    {
        return m_realm_size;
    }

    std::uint_fast64_t get_end_offset() const noexcept
    {
        return m_offset;
    }

    // Offset and compressed size of each block
    const std::vector<std::pair<std::uint_fast64_t, std::size_t>>& get_index() const noexcept
    {
        return m_index;
    }

protected:
    int_type overflow(int_type ch) override
    {
        flush_block(); // Throws
        if (!traits_type::eq_int_type(ch, traits_type::eof())) {
            *pptr() = traits_type::to_char_type(ch);
            pbump(1);
        }
        return traits_type::not_eof(ch);
    }

    std::streamsize xsputn(const char* data, std::streamsize size) override
    {
        std::streamsize remaining = size;
        while (remaining > 0) {
            if (pptr() == epptr())
                flush_block(); // Throws
            std::size_t n = std::min(std::size_t(epptr() - pptr()), std::size_t(remaining));
            std::memcpy(pptr(), data, n);
            pbump(int(n));
            data += n;
            remaining -= std::streamsize(n);
        }
        return size;
    }

    // Only full blocks are compressed before finish(), so a sync does nothing.
    int sync() override
    {
        return 0;
    }

private:
    util::File& m_file;
    const std::size_t m_block_size;
    const std::atomic<bool>* const m_stop;
    std::vector<char> m_block;
    std::vector<char> m_compressed;
    std::uint_fast64_t m_offset = state_realm_header_size;
    std::uint_fast64_t m_realm_size = 0;
    std::vector<std::pair<std::uint_fast64_t, std::size_t>> m_index;

    void reset_put_area() noexcept
    {
        setp(m_block.data(), m_block.data() + m_block_size);
    }

    void flush_block()
    {
        if (m_stop && m_stop->load(std::memory_order_relaxed))
            throw StateRealmWriteStopped();
        std::size_t size = std::size_t(pptr() - pbase());
        std::size_t compressed_size = 0;
        std::error_code ec = util::compression::compress({m_block.data(), size}, m_compressed, compressed_size,
                                                         g_compression_level); // Throws
        if (ec)
            throw std::system_error(ec, "Failed to compress state Realm block");
        m_file.write(m_offset, m_compressed.data(), compressed_size); // Throws
        m_index.emplace_back(m_offset, compressed_size);              // Throws
        m_offset += compressed_size;
        m_realm_size += size;
        reset_put_area();
    }
};

} // unnamed namespace


std::string _impl::get_state_realm_dir(const std::string& realm_path)
{
    return realm_path + std::string(g_state_realm_suffix); // Throws
}


std::string _impl::get_state_realm_file_name(sync::SaltedVersion server_version)
{
    return util::format("%1-%2%3", server_version.version, server_version.salt, g_state_realm_suffix); // Throws
}


bool _impl::parse_state_realm_file_name(std::string_view name, sync::SaltedVersion& server_version)
{
    if (name.size() <= g_state_realm_suffix.size() ||
        name.substr(name.size() - g_state_realm_suffix.size()) != g_state_realm_suffix)
        return false;
    name.remove_suffix(g_state_realm_suffix.size());
    std::size_t dash = name.find('-');
    if (dash == std::string_view::npos)
        return false;
    auto parse = [](std::string_view digits, std::uint_fast64_t& value) {
        if (digits.empty() || digits.size() > 19)
            return false;
        value = 0;
        for (char ch : digits) {
            if (ch < '0' || ch > '9')
                return false;
            value = 10 * value + std::uint_fast64_t(ch - '0');
        }
        return true;
    };
    std::uint_fast64_t version, salt;
    if (!parse(name.substr(0, dash), version) || !parse(name.substr(dash + 1), salt))
        return false;
    // Names are only ever made by get_state_realm_file_name(), so anything
    // that does not come out the same way, like leading zeros, is foreign.
    sync::SaltedVersion parsed{sync::version_type(version), sync::salt_type(salt)};
    std::string name_2 = get_state_realm_file_name(parsed);
    name_2.resize(name_2.size() - g_state_realm_suffix.size());
    if (name_2 != name)
        return false;
    server_version = parsed;
    return true;
}


StateRealmInfo _impl::write_state_realm(const Transaction& transaction, sync::SaltedVersion server_version,
                                        const std::string& path, std::size_t block_size,
                                        const std::atomic<bool>* stop)
{
    REALM_ASSERT(block_size > 0 && block_size <= std::numeric_limits<std::uint32_t>::max());
    util::File file;
    file.open(path, util::File::access_ReadWrite, util::File::create_Must, 0); // Throws
    BlockCompressor compressor{file, block_size, stop};                        // Throws
    {
        std::ostream out{&compressor};
        out.exceptions(std::ios_base::failbit | std::ios_base::badbit);
        // A full fledged Realm file, so that it can be opened without being
        // converted, at version 1, the version of an empty Realm.
        std::uint64_t version_number = 1;
        bool write_history = false;
        transaction.write(out, version_number, write_history); // Throws
    }
    compressor.finish(); // Throws

    const auto& index = compressor.get_index();
    std::uint_fast64_t index_offset = compressor.get_end_offset();
    {
        std::vector<char> buffer(index.size() * g_index_entry_size); // Throws
        char* p = buffer.data();
        for (const auto& [offset, compressed_size] : index) {
            put_u64(p, offset);
            put_u32(p + 8, std::uint_fast32_t(compressed_size));
            p += g_index_entry_size;
        }
        file.write(index_offset, buffer.data(), buffer.size()); // Throws
    }

    StateRealmInfo info;
    info.server_version = server_version;
    // As chosen by Group::write()
    info.realm_file_format = GroupFriend::get_file_format_version(transaction);
    if (info.realm_file_format == 0)
        info.realm_file_format = GroupFriend::get_target_file_format_version_for_session(0, Replication::hist_None);
    info.realm_size = compressor.get_realm_size();
    info.file_size = index_offset + index.size() * g_index_entry_size;
    info.block_size = block_size;
    info.num_blocks = index.size();

    char header[state_realm_header_size] = {};
    std::memcpy(header + g_magic_offset, g_magic, sizeof g_magic);
    put_u32(header + g_format_version_offset, state_realm_format_version);
    put_u32(header + g_realm_file_format_offset, std::uint_fast32_t(info.realm_file_format));
    put_u64(header + g_server_version_offset, info.server_version.version);
    put_u64(header + g_salt_offset, std::uint_fast64_t(info.server_version.salt));
    put_u64(header + g_realm_size_offset, info.realm_size);
    put_u32(header + g_block_size_offset, std::uint_fast32_t(info.block_size));
    put_u32(header + g_num_blocks_offset, std::uint_fast32_t(info.num_blocks));
    put_u64(header + g_index_offset_offset, index_offset);
    file.write(0, header, sizeof header); // Throws

    file.sync(); // Throws
    return info;
}


StateRealmFile::StateRealmFile(const std::string& path)
    : m_file{path, util::File::mode_Read} // Throws
{
    auto bad = [&](const char* what) {
        return StateRealmFormatError(util::format("Not a valid state Realm (%1): %2", what, path));
    };

    std::uint_fast64_t file_size = m_file.get_size(); // Throws
    if (file_size < state_realm_header_size)
        throw bad("too small");
    char header[state_realm_header_size];
    if (m_file.read(0, header, sizeof header) != sizeof header) // Throws
        throw bad("short read");
    if (std::memcmp(header + g_magic_offset, g_magic, sizeof g_magic) != 0)
        throw bad("bad magic");
    if (get_u32(header + g_format_version_offset) != state_realm_format_version)
        throw bad("unsupported format version");

    m_info.realm_file_format = int(get_u32(header + g_realm_file_format_offset));
    m_info.server_version.version = sync::version_type(get_u64(header + g_server_version_offset));
    m_info.server_version.salt = sync::salt_type(get_u64(header + g_salt_offset));
    m_info.realm_size = get_u64(header + g_realm_size_offset);
    m_info.block_size = std::size_t(get_u32(header + g_block_size_offset));
    m_info.num_blocks = std::size_t(get_u32(header + g_num_blocks_offset));
    m_info.file_size = file_size;
    std::uint_fast64_t index_offset = get_u64(header + g_index_offset_offset);

    if (m_info.block_size == 0 || m_info.num_blocks == 0)
        throw bad("no blocks");
    std::uint_fast64_t max_realm_size = std::uint_fast64_t(m_info.num_blocks) * m_info.block_size;
    if (m_info.realm_size > max_realm_size || m_info.realm_size <= max_realm_size - m_info.block_size)
        throw bad("Realm size does not match the number of blocks");
    if (index_offset < state_realm_header_size || index_offset > file_size ||
        file_size - index_offset != std::uint_fast64_t(m_info.num_blocks) * g_index_entry_size)
        throw bad("bad index offset");

    std::vector<char> buffer(m_info.num_blocks * g_index_entry_size);             // Throws
    if (m_file.read(index_offset, buffer.data(), buffer.size()) != buffer.size()) // Throws
        throw bad("short read");
    m_blocks.reserve(m_info.num_blocks); // Throws
    std::uint_fast64_t expected_offset = state_realm_header_size;
    const char* p = buffer.data();
    for (std::size_t i = 0; i < m_info.num_blocks; ++i) {
        std::uint_fast64_t offset = get_u64(p);
        std::size_t compressed_size = std::size_t(get_u32(p + 8));
        if (offset != expected_offset || compressed_size == 0 || compressed_size > index_offset - offset)
            throw bad("bad index");
        m_blocks.push_back({offset, compressed_size});
        expected_offset = offset + compressed_size;
        p += g_index_entry_size;
    }
    if (expected_offset != index_offset)
        throw bad("bad index");
}


void StateRealmFile::read_compressed_block(std::size_t block_index, std::vector<char>& buffer)
{
    REALM_ASSERT(block_index < m_blocks.size());
    const Block& block = m_blocks[block_index];
    buffer.resize(block.compressed_size);                                         // Throws
    if (m_file.read(block.offset, buffer.data(), buffer.size()) != buffer.size()) // Throws
        throw StateRealmFormatError("Short read of state Realm block");
}


void StateRealmFile::decompress_block(util::Span<const char> compressed_block, std::size_t block_size,
                                      std::vector<char>& buffer)
{
    buffer.resize(block_size);                                                    // Throws
    std::error_code ec = util::compression::decompress(compressed_block, buffer); // Throws
    if (ec)
        throw StateRealmFormatError(util::format("Bad state Realm block: %1", ec.message()));
}


void _impl::extract_state_realm(const std::string& state_realm_path, const std::string& realm_path)
{
    StateRealmFile state_realm{state_realm_path}; // Throws
    util::File file;
    file.open(realm_path, util::File::access_ReadWrite, util::File::create_Must, 0); // Throws
    std::vector<char> compressed, block;
    for (std::size_t i = 0; i < state_realm.get_info().num_blocks; ++i) {
        state_realm.read_compressed_block(i, compressed);                                   // Throws
        StateRealmFile::decompress_block(compressed, state_realm.get_block_size(i), block); // Throws
        file.write(state_realm.get_block_offset(i), block.data(), block.size());            // Throws
    }
    file.sync(); // Throws
}


// ============================ StateRealmMaker ============================

StateRealmMaker::StateRealmMaker(std::shared_ptr<util::Logger> parent_logger, std::size_t block_size)
    : m_logger_ptr{std::make_shared<util::PrefixLogger>(util::LogCategory::server,
                                                        "StateRealmMaker: ", std::move(parent_logger))} // Throws
    , m_logger{*m_logger_ptr}
    , m_block_size{block_size}
{
    util::seed_prng_nondeterministically(m_random); // Throws
}


void StateRealmMaker::enqueue(Job job, Handler handler)
{
    util::LockGuard lock{m_mutex};
    m_queue.emplace_back(std::move(job), std::move(handler)); // Throws
    m_cond.notify_all();
}


void StateRealmMaker::run()
{
    for (;;) {
        std::pair<Job, Handler> entry;
        {
            util::LockGuard lock{m_mutex};
            for (;;) {
                if (REALM_UNLIKELY(m_stop))
                    return;
                if (!m_queue.empty()) {
                    entry = std::move(m_queue.front());
                    m_queue.pop_front();
                    break;
                }
                m_cond.wait(lock);
            }
        }
        Result result = run_job(entry.first);
        if (REALM_UNLIKELY(m_stop))
            return;
        entry.second(std::move(result)); // Throws
    }
}


void StateRealmMaker::stop() noexcept
{
    util::LockGuard lock{m_mutex};
    m_stop = true;
    m_cond.notify_all();
}


std::mt19937_64& StateRealmMaker::server_history_get_random() noexcept
{
    return m_random;
}


auto StateRealmMaker::run_job(const Job& job) -> Result
{
    Result result;
    try {
        std::string dir = get_state_realm_dir(job.realm_path); // Throws
        util::try_make_dir(dir);                               // Throws

        // Opened the same way as by the server, which would otherwise refuse
        // to open it with other options
        ServerHistory history{*this};
        DBOptions options;
        if (job.disable_sync_to_disk)
            options.durability = DBOptions::Durability::Unsafe;
        DBRef db = DB::create(history, job.realm_path, options); // Throws
        sync::SaltedVersion server_version;
        TransactionRef rt = history.start_read(server_version); // Throws

        std::optional<sync::SaltedVersion> latest = job.latest;
        std::string scanned_path; // Of the one kept by the scan
        if (job.scan) {
            std::vector<std::pair<sync::SaltedVersion, std::string>> found;
            {
                util::DirScanner scanner{dir}; // Throws
                std::string name;
                while (scanner.next(name)) { // Throws
                    std::string path = util::File::resolve(name, dir);
                    sync::SaltedVersion version;
                    if (parse_state_realm_file_name(name, version)) {
                        found.emplace_back(version, std::move(path)); // Throws
                        continue;
                    }
                    m_logger.debug("Removing '%1', which is not a state Realm", path); // Throws
                    util::File::try_remove(path);                                      // Throws
                }
            }
            // Newest first
            std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
                return a.first.version > b.first.version;
            });
            for (auto& [version, path] : found) {
                if (!latest && history.has_server_version(version)) {
                    try {
                        StateRealmFile file{path}; // Throws
                        if (file.get_info().server_version.version == version.version &&
                            file.get_info().server_version.salt == version.salt) {
                            latest = version;
                            scanned_path = path;
                            result.latest = file.get_info();
                            m_logger.debug("Found state Realm for '%1' at server version %2", job.virt_path,
                                           version.version); // Throws
                            continue;
                        }
                    }
                    catch (const StateRealmFormatError& e) {
                        m_logger.warn("%1", e.what()); // Throws
                    }
                }
                m_logger.debug("Removing state Realm '%1'", path); // Throws
                util::File::try_remove(path);                      // Throws
            }
            result.scanned = true;
        }

        bool up_to_date = (latest && latest->version == server_version.version);
        if (up_to_date || server_version.version == 0) {
            // Nothing to do. An empty Realm needs no state Realm.
            return result;
        }

        auto start_time = std::chrono::steady_clock::now();
        std::string name = get_state_realm_file_name(server_version); // Throws
        std::string path = util::File::resolve(name, dir);            // Throws
        std::string temp_path = path + std::string(g_temp_suffix);    // Throws
        util::File::try_remove(temp_path);                            // Throws
        auto remove_temp = util::make_scope_exit([&]() noexcept {
            try {
                util::File::try_remove(temp_path);
            }
            catch (...) {
            }
        });
        StateRealmInfo info = write_state_realm(*rt, server_version, temp_path, m_block_size, &m_stop); // Throws
        rt.reset();
        util::File::move(temp_path, path); // Throws
        remove_temp.cancel();
        result.duration =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_time);
        result.latest = info;
        result.made = true;
        // Nobody can be downloading the one found by the scan yet
        if (!scanned_path.empty())
            util::File::try_remove(scanned_path); // Throws
        m_logger.detail("Made state Realm for '%1' at server version %2 in %3 ms: %4 bytes, %5 compressed",
                        job.virt_path, server_version.version, result.duration.count(), info.realm_size,
                        info.file_size); // Throws
    }
    catch (const StateRealmWriteStopped&) {
        // The handler is not called
    }
    catch (...) {
        result.error = std::current_exception();
    }
    return result;
}
