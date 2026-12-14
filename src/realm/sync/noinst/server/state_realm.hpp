// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#ifndef REALM_NOINST_SERVER_STATE_REALM_HPP
#define REALM_NOINST_SERVER_STATE_REALM_HPP

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <realm/sync/noinst/server/server_history.hpp>
#include <realm/sync/protocol.hpp>
#include <realm/util/file.hpp>
#include <realm/util/functional.hpp>
#include <realm/util/logger.hpp>
#include <realm/util/span.hpp>
#include <realm/util/thread.hpp>

namespace realm {

class Transaction;

namespace _impl {

// A state Realm holds the contents of a server-side Realm at one server
// version, without its history. A client whose Realm is empty downloads one,
// and syncs on from that version, so new clients never need the history
// before it, and it can be trimmed (see ServerHistory::trim_history()).
//
// The state Realms of a server-side Realm live in a directory of their own
// next to it (see get_state_realm_dir()), named after the version and salt
// that they hold (see get_state_realm_file_name()).
//
// A state Realm is stored as a Realm file in streaming form (see
// Group::write()), cut into blocks of `block_size` bytes, of which only the
// last can be shorter. Each block is compressed with zlib on its own, so the
// server can send the blocks as they are, and a client can resume an
// interrupted download at any block. The layout is (all integers
// little-endian):
//
//     Header (`state_realm_header_size` bytes):
//         magic             8 bytes, "RLMSTATE"
//         format version    u32, `state_realm_format_version`
//         Realm format      u32, file format version of the Realm file
//         server version    u64
//         salt              u64, of the server version
//         Realm size        u64, total size of the Realm file
//         block size        u32
//         number of blocks  u32
//         index offset      u64, where the index begins
//     The compressed blocks, one after another
//     Index: for each block, its offset (u64) and compressed size (u32)
//
// A state Realm is written under a temporary name, and renamed when it is
// complete, so a file with a state Realm name is always complete.
//
// State Realms are never encrypted. The server does not make them when it is
// configured to encrypt its Realm files (see Server::Config::encryption_key).

constexpr std::size_t state_realm_header_size = 64;
constexpr std::uint_fast32_t state_realm_format_version = 1;
constexpr std::size_t state_realm_default_block_size = 256 * 1024;

struct StateRealmInfo {
    sync::SaltedVersion server_version;

    // File format version of the Realm file
    int realm_file_format = 0;

    // Size of the Realm file, in bytes, uncompressed
    std::uint_fast64_t realm_size = 0;

    // Size of the state Realm file, in bytes, header and index included
    std::uint_fast64_t file_size = 0;

    std::size_t block_size = 0;
    std::size_t num_blocks = 0;
};

// Thrown when a file is not a valid state Realm.
class StateRealmFormatError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Thrown by write_state_realm() when told to stop.
class StateRealmWriteStopped : public std::exception {
public:
    const char* what() const noexcept override
    {
        return "Writing of state Realm stopped";
    }
};

// The directory that holds the state Realms of the server-side Realm at
// `realm_path`. A virtual path can never map to it, nor to a file in it (see
// _impl::parse_virtual_path()).
std::string get_state_realm_dir(const std::string& realm_path);

// The name of the state Realm file for the specified server version, of the
// form `<version>-<salt>.state`.
std::string get_state_realm_file_name(sync::SaltedVersion);

// The reverse of get_state_realm_file_name(). Returns false if `name` is not
// the name of a state Realm file.
bool parse_state_realm_file_name(std::string_view name, sync::SaltedVersion&);

// Write the state of the Realm, as seen by the specified transaction, to a
// new state Realm file at `path`, which must not exist. `server_version` must
// be the server version that the transaction is at. The file is synced to
// disk before the function returns. If `stop` becomes true while it writes,
// it throws StateRealmWriteStopped, and leaves the file incomplete.
StateRealmInfo write_state_realm(const Transaction&, sync::SaltedVersion server_version, const std::string& path,
                                 std::size_t block_size = state_realm_default_block_size,
                                 const std::atomic<bool>* stop = nullptr);

// Read access to a state Realm file. Throws StateRealmFormatError if the file
// is not a valid state Realm, or a util::File error if it cannot be read.
class StateRealmFile {
public:
    explicit StateRealmFile(const std::string& path);

    const StateRealmInfo& get_info() const noexcept;

    // The size of the specified block, uncompressed.
    std::size_t get_block_size(std::size_t block_index) const noexcept;

    // The offset within the Realm file of the specified block.
    std::uint_fast64_t get_block_offset(std::size_t block_index) const noexcept;

    // Read the specified block, still compressed. `buffer` is resized to fit.
    void read_compressed_block(std::size_t block_index, std::vector<char>& buffer);

    // Decompress a block. `buffer` is resized to `block_size`, the size of the
    // block uncompressed. Throws StateRealmFormatError if the compressed
    // block is not valid, or not of that size.
    static void decompress_block(util::Span<const char> compressed_block, std::size_t block_size,
                                 std::vector<char>& buffer);

private:
    struct Block {
        std::uint_fast64_t offset;
        std::size_t compressed_size;
    };

    util::File m_file;
    StateRealmInfo m_info;
    std::vector<Block> m_blocks;
};

// Decompress the specified state Realm into a new Realm file at `realm_path`,
// which must not exist.
void extract_state_realm(const std::string& state_realm_path, const std::string& realm_path);


// Makes state Realms on a thread of its own, so as not to hold up the
// integration of changesets on the worker thread.
class StateRealmMaker : public ServerHistory::Context {
public:
    struct Job {
        // The path of the server-side Realm
        std::string realm_path;

        // For logging
        std::string virt_path;

        // As in Server::Config. Must match the server, or the Realm cannot be
        // opened.
        bool disable_sync_to_disk = false;

        // Look for state Realms left by an earlier run of the server: keep
        // the latest one that the history still holds, and remove the rest,
        // and any temporary files. Done in the first job for a Realm.
        bool scan = false;

        // The latest state Realm that the caller knows of. A new one is made
        // only if the server version has moved on from it.
        std::optional<sync::SaltedVersion> latest;
    };

    struct Result {
        // The state Realm made by the job, or else the one found by the scan,
        // if any. Unset if the job left the latest one as it was.
        std::optional<StateRealmInfo> latest;

        // True if the job made a new state Realm
        bool made = false;

        // True if the job looked for state Realms left by an earlier run of
        // the server (Job::scan), even if it failed after that. `latest` is
        // then the one it found, if any.
        bool scanned = false;

        // The time it took to make it
        std::chrono::milliseconds duration{0};

        // Set if the job failed
        std::exception_ptr error;
    };

    // Called on the thread of the StateRealmMaker
    using Handler = util::UniqueFunction<void(Result)>;

    StateRealmMaker(std::shared_ptr<util::Logger> parent_logger,
                    std::size_t block_size = state_realm_default_block_size);

    // Thread-safe. Jobs are run in the order they were added. Once stopped, no
    // jobs are run, and their handlers are not called.
    void enqueue(Job, Handler);

    void run();
    void stop() noexcept;

    // Overriding members of ServerHistory::Context
    std::mt19937_64& server_history_get_random() noexcept override final;

private:
    std::shared_ptr<util::Logger> m_logger_ptr;
    util::Logger& m_logger;
    const std::size_t m_block_size;
    std::mt19937_64 m_random;
    std::atomic<bool> m_stop = false;

    util::Mutex m_mutex;
    util::CondVar m_cond;                        // Protected by `m_mutex`
    std::deque<std::pair<Job, Handler>> m_queue; // Protected by `m_mutex`

    Result run_job(const Job&);
};


// Implementation

inline const StateRealmInfo& StateRealmFile::get_info() const noexcept
{
    return m_info;
}

inline std::size_t StateRealmFile::get_block_size(std::size_t block_index) const noexcept
{
    REALM_ASSERT(block_index < m_info.num_blocks);
    if (block_index + 1 < m_info.num_blocks)
        return m_info.block_size;
    return std::size_t(m_info.realm_size - get_block_offset(block_index));
}

inline std::uint_fast64_t StateRealmFile::get_block_offset(std::size_t block_index) const noexcept
{
    return std::uint_fast64_t(block_index) * m_info.block_size;
}

} // namespace _impl
} // namespace realm

#endif // REALM_NOINST_SERVER_STATE_REALM_HPP
