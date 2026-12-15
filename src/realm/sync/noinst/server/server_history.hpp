
#ifndef REALM_NOINST_SERVER_HISTORY_HPP
#define REALM_NOINST_SERVER_HISTORY_HPP

#include <chrono>
#include <cstdint>
#include <ctime>
#include <random>
#include <string>
#include <unordered_map>

#include <realm/util/buffer.hpp>
#include <realm/util/logger.hpp>
#include <realm/util/backtrace.hpp>
#include <realm/chunked_binary.hpp>
#include <realm/impl/cont_transact_hist.hpp>
#include <realm/replication.hpp>
#include <realm/transaction.hpp>
#include <realm/sync/noinst/server/clock.hpp>
#include <realm/sync/history.hpp>
#include <realm/sync/object_id.hpp>
#include <realm/sync/transform.hpp>
#include <realm/sync/instruction_replication.hpp>
#include <realm/sync/noinst/server/permissions.hpp>
#include <realm/array_integer.hpp>
#include <realm/array_ref.hpp>

namespace realm {
namespace sync {
struct Changeset;
}

namespace _impl {

// As new schema versions come into existence, describe them here.
//
//  0  Initial version.
//
//  1  Added support for stable IDs.
//
//  2  Added support for partial sync (`s_psp_server_version_ndx_in_parent`,
//     `s_psp_master_version_ndx_in_parent`).
//
//  3  Added write capability to partial sync (introduction of optional subarray
//     `ServerHistory::Arrays::partial_sync`).
//
//  4  Added a new first entry to `client_files` table. This special entry
//     represents the "invalid" client file identifier with value zero. The
//     references to client file entries from history entries are now stored as
//     client file identifiers. Before, they were stored as the client file
//     identifier minus one. Added `proxy_file` column to `client_files`
//     table. Added upstream client functionality (introduction of optional
//     subarray `ServerHistory::Arrays::upstream_status`).
//
//  5  Added support for history log compaction. The top-level fields
//     `last_compacted_at` and `compacted_until_version` were added, and the
//     `client_files` table gained a `last_seen` timestamp entry.
//
//  6  Misplaced `ct_history_entries` was moved out of table `history_entries`
//     and into history's root array.
//
//     Changed the format for downloadable_bytes which is used in the download
//     progress system. The history entry array is enlarged with a new column
//     containing cumulative byte sizes of changesets.  upload_byte_size is made
//     obsolete.  history_byte_size is made obsolete.
//
//  7  Convert full-state partial views to reduced-state partial views.
//
//  8  Added new column `locked_server_versions` to the `client_files` table.
//
//     Added a `schema_versions` table for the purpose of recording the creation
//     of, and the migrations of the history compartment from one schema version
//     to the next.
//
//  9  When `last_seen_at` is zero for a particular entry in the "client files"
//     table, it now means that that entry has been expired.
//
// 10  Added new column `client_types` to the `client_files` table.
//
//     The entry in `client_files` table representing the file itself no longer
//     has a nonzero `ident_salt`. It was useless anyway.
//
//     In a reference file, new entries in `client_files` created to represent
//     clients of partial views will no longer have a nonzero
//     `ident_salt`. Additionally, they will now have a nonzero `proxy_file`
//     specifying the identifier of the partial view. Preexisting entries will
//     not be modified, but will be marked as "legacy" entries in the
//     `client_types` column.
//
//     Only entries corresponding to direct clients (including partial views and
//     legacy entries) have nonzero values in the `last_seen_timestamp`
//     column. Previously, indirect clients and the self entry also had nonzero
//     `last_seen_timestamp`.
//
//     The special entry an index zero no longer has a nonzero
//     `locked_server_version`. It was useless anyway.
//
// 11..19 Reserved
//
// 20  ObjectIDHistoryState enhanced with m_table_map
//
// 21  The continuous transactions history (`ct_history`) was removed from the
//     history's root array. The server never advances a transaction, so
//     nothing read it.
//
//     Support for star topology server clusters (upstream servers,
//     subservers and their indirect clients) and for partial views
//     (query-based sync) was removed. This removed the optional arrays
//     `upstream_status` and `partial_sync` from the root array, and the
//     columns `proxy_files` and `client_types` from the `client_files`
//     table.
//
//     The `schema_versions` table was removed from the root array. It was
//     only ever written, never read, and recorded migrations but not the
//     creation it was documented to record.
//
//     The unused slots `object_id_history_state`, `compacted_until_version`
//     and `last_compaction_at` were removed from the root array.
//
//     The slots after each removed one moved down.
//
//     The history can now be trimmed: `history_base_version` and
//     `base_version_salt` can be nonzero, and the cumulative byte sizes count
//     from the base version. `last_seen` holds real UNIX timestamps. Entries
//     written before that have 1 there, which means "unknown", and the first
//     trim replaces it with the time of the trim (see trim_history()).

constexpr int get_server_history_schema_version() noexcept
{
    return 21;
}

// The `last_seen` value of a client file entry that was written before the
// history could be trimmed: zero means "expired", and this, "unknown".
constexpr std::int_fast64_t g_unknown_last_seen_timestamp = 1;


class ServerHistory : public sync::SyncReplication,
                      public _impl::History,
                      public std::enable_shared_from_this<ServerHistory> {
public:
    // clang-format off
    using file_ident_type        = sync::file_ident_type;
    using version_type           = sync::version_type;
    using salt_type              = sync::salt_type;
    using timestamp_type         = sync::timestamp_type;
    using SaltedFileIdent        = sync::SaltedFileIdent;
    using SaltedVersion          = sync::SaltedVersion;
    using DownloadCursor         = sync::DownloadCursor;
    using UploadCursor           = sync::UploadCursor;
    using SyncProgress           = sync::SyncProgress;
    using HistoryEntry           = sync::HistoryEntry;
    using RemoteChangeset        = sync::RemoteChangeset;
    // clang-format on

    // Most of these errors mean that the client knows of state that the
    // server no longer has, typically because the server was restored from a
    // backup, or because the client's entry expired. The client can recover
    // from those by a client reset. `download_before_history_base` and
    // `server_version_before_download` are protocol violations, which a client
    // reset would not fix.
    enum class BootstrapError {
        no_error = 0,
        client_file_expired,
        bad_client_file_ident,
        bad_client_file_ident_salt,
        bad_download_server_version,
        bad_download_client_version,
        bad_server_version,
        bad_server_version_salt,
        download_before_history_base,
        server_version_before_download,
    };

    struct HistoryEntryHandler {
        virtual void handle(version_type server_version, const HistoryEntry&, std::size_t original_size) = 0;
        virtual ~HistoryEntryHandler() {}
    };

    struct FileIdentAllocSlot {
        SaltedFileIdent file_ident;
    };

    using FileIdentAllocSlots = std::vector<FileIdentAllocSlot>;

    enum class ExtendedIntegrationError { client_file_expired, bad_origin_file_ident, bad_changeset };

    struct IntegratableChangeset {
        file_ident_type client_file_ident; // Identifier of sending client's file
        timestamp_type origin_timestamp;
        file_ident_type origin_file_ident; // Zero if otherwise equal to client_file_ident
        UploadCursor upload_cursor;
        std::string changeset;

        IntegratableChangeset(file_ident_type client_file_ident, timestamp_type origin_timestamp,
                              file_ident_type origin_file_ident, UploadCursor upload_cursor,
                              BinaryData changeset) noexcept;

        operator RemoteChangeset() const noexcept
        {
            RemoteChangeset rc;
            rc.remote_version = upload_cursor.client_version;
            rc.last_integrated_local_version = upload_cursor.last_integrated_server_version;
            rc.data = BinaryData{changeset.data(), changeset.size()};
            rc.origin_timestamp = origin_timestamp;
            rc.origin_file_ident = (origin_file_ident != 0 ? origin_file_ident : client_file_ident);
            return rc;
        }
    };

    struct IntegratableChangesetList {
        UploadCursor upload_progress = {0, 0};
        version_type locked_server_version = 0;
        std::vector<IntegratableChangeset> changesets;

        bool has_changesets() const noexcept
        {
            return !changesets.empty();
        }
    };

    /// Key is identifier of client file from which the changes were
    /// received.
    using IntegratableChangesets = std::map<file_ident_type, IntegratableChangesetList>;

    struct IntegrationResult {
        std::map<file_ident_type, ExtendedIntegrationError> excluded_client_files;

        std::vector<const IntegratableChangeset*> integrated_changesets;

        void partial_clear() noexcept
        {
            integrated_changesets.clear();
        }
    };

    struct IntegratedBackup {
        bool success;
        sync::VersionInfo version_info;
    };

    /// An access by a client that was seen by the server, but not yet recorded
    /// in the client's entry in the "client files" table.
    struct ClientAccess {
        file_ident_type client_file_ident;
        std::time_t timestamp; // Seconds since the UNIX epoch
    };

    struct TrimResult {
        /// True if a new Realm version was produced. When false, the version
        /// info passed to trim_history() is left unmodified.
        bool changed = false;
        /// The base version of the history after the call.
        version_type base_version = 0;
        /// The number of history entries that were removed.
        std::size_t num_trimmed_entries = 0;
        /// The number of client file entries that were expired.
        std::size_t num_expired_client_files = 0;
        /// The client file that kept the history from being trimmed further,
        /// or zero if none did.
        file_ident_type limiting_client_file = 0;
    };

    class IntegrationReporter;
    class Context;

    ServerHistory(Context&);

    /// Get the current Realm version and server version.
    void get_status(sync::VersionInfo&) const;

    /// Start a read transaction, and get the server version that it is at. The
    /// history stays bound to the transaction, so the functions that read the
    /// history without starting one, such as has_server_version(), can be used
    /// while it lasts.
    TransactionRef start_read(SaltedVersion& server_version) const;

    /// Whether the history still holds the specified server version with that
    /// salt: it is no earlier than the base version of the history, no later
    /// than the current server version, and its salt matches. The history
    /// must be up to date, as after start_read().
    bool has_server_version(SaltedVersion) const noexcept;

    /// The base version of the history, which is nonzero once the history has
    /// been trimmed (see trim_history()).
    version_type get_history_base_version() const;

    /// The upload progress of the specified client file: the client version up
    /// to which its changes have been integrated, which may be past the last
    /// changeset, as a client also reports progress past versions without
    /// changes. Kept also when the entry has expired. Zero if nothing has been
    /// integrated, or if there is no such client file.
    version_type get_last_integrated_client_version(file_ident_type client_file_ident) const;

    /// Validate the specified client file identifier, download progress, and
    /// server version as received in an IDENT message. If they are valid, fetch
    /// the upload progress representing the last integrated changeset from the
    /// specified client file.
    ///
    /// The validation step in this function will fail if `server_version`
    /// refers to an earlier server version than `download_progress`. It fails
    /// with `client_file_expired` if the client file entry has expired, or if
    /// the history has been trimmed and `download_progress` refers to an
    /// earlier server version than the base version of the history.
    ///
    /// \param upload_progress Will be set to the position in the client-side
    /// history corresponding to the last client version that has been
    /// integrated on the server side.
    BootstrapError bootstrap_client_session(SaltedFileIdent client_file_ident, DownloadCursor download_progress,
                                            SaltedVersion server_version, UploadCursor& upload_progress,
                                            version_type& locked_server_version, util::Logger&) const;

    /// Allocate new client file identifiers.
    ///
    /// This function is guaranteed to never introduce a new synchronization
    /// version (sync::VersionInfo::sync_version).
    void allocate_file_identifiers(FileIdentAllocSlots&, sync::VersionInfo&);

    /// FIXME: Fully document this function.
    ///
    /// \param version_info Will be set when this function returns true. Will be
    /// left unmodified when this function returns false.
    ///
    /// \param backup_whole_realm Will be set to true when a change was made
    /// that necessitates a full Realm backup (nonincremental). Otherwise it is
    /// left unmodified.
    ///
    /// \param result Updatet to reflect the result of the integration
    /// process. This happens regardless of whether the function returns true or
    /// false.
    ///
    /// \return True when, and only when a new Realm version (snapshot) was
    /// created.
    bool integrate_client_changesets(const IntegratableChangesets&, sync::VersionInfo& version_info,
                                     bool& backup_whole_realm, IntegrationResult& result, util::Logger&);

    /// EXPLAIN BACKUP incremental
    auto integrate_backup_idents_and_changeset(version_type expected_realm_version, salt_type server_version_salt,
                                               const FileIdentAllocSlots&, const std::vector<IntegratableChangeset>&,
                                               util::Logger&) -> IntegratedBackup;

    /// \brief Scan through the history for changesets to be downloaded.
    ///
    /// This function scans the history for changesets to be downloaded, i.e.,
    /// for changesets that are not empty, and were not produced by integration
    /// of changesets recieved from the specified client file. The scan begins
    /// at the position specified by the initial value of \a
    /// download_progress.server_version, and ends no later than at the position
    /// specified by \a end_version.
    ///
    /// The implementation is allowed to end the scan before \a end_version,
    /// such as to limit the combined size of returned changesets. However, if
    /// the specified range contains any changesets that are supposed to be
    /// downloaded, this function must return at least one.
    ///
    /// Upon return, \a download_progress will have been updated to point to the
    /// position from which the next scan should resume. This must be a position
    /// after the last returned changeset, and before any remaining changesets
    /// that are supposed to be downloaded, although never a position that
    /// succeeds \a end_version.
    ///
    /// In each history entry passed to the specified handler,
    /// sync::HistoryEntry::remote_version will have been replaced with the last
    /// client version integrated prior to that entry, and for changesets of
    /// local origin, `sync::HistoryEntry::origin_file_ident` will have been
    /// replaced by the actual identifier for the local file.
    ///
    /// FIXME: Describe requirements on argument validity.
    ///
    /// \param upload_progress Set to refer to the last client version
    /// integrated into the history.
    ///
    /// \param cumulative_byte_size_current is the cumulative byte size of all
    /// changesets up to the end of the changesets fetched in this call.
    ///
    /// \param cumulative_byte_size_total is the cumulative byte size of
    /// the entire history.
    ///
    /// \param accum_byte_size_soft_limit denotes a soft limit on the total size
    /// of the uncompacted changesets. When the total size of the changesets
    /// exceeds this limit, no more changesets will be added.
    ///
    /// \return False if the client file entry of the specified client file has
    /// expired. Otherwise true.
    bool fetch_download_info(file_ident_type client_file_ident, DownloadCursor& download_progress,
                             version_type end_version, UploadCursor& upload_progress, HistoryEntryHandler&,
                             std::uint_fast64_t& cumulative_byte_size_current,
                             std::uint_fast64_t& cumulative_byte_size_total,
                             std::size_t accum_byte_size_soft_limit = 0x20000) const;

    /// Like the other overload, but reads the history in the specified read
    /// transaction, which must be one that start_download_transaction()
    /// started. A flexible sync download uses it, as it filters the changesets
    /// by the state that the same transaction sees.
    bool fetch_download_info(Transaction&, file_ident_type client_file_ident, DownloadCursor& download_progress,
                             version_type end_version, UploadCursor& upload_progress, HistoryEntryHandler&,
                             std::uint_fast64_t& cumulative_byte_size_current,
                             std::uint_fast64_t& cumulative_byte_size_total,
                             std::size_t accum_byte_size_soft_limit) const;

    /// Starts a read transaction for fetch_download_info(), and sets
    /// \a server_version to the server version that it sees. That may be later
    /// than the one that the server has made known to clients.
    TransactionRef start_download_transaction(SaltedVersion& server_version) const;

    /// Remove the history entries that no client file needs any longer, up to
    /// \a max_base_version (or the current server version, if that is lower),
    /// expiring the client files that hold the history back, but have not been
    /// seen for longer than \a time_to_live.
    ///
    /// First, the accesses in \a accesses are recorded as the time that each
    /// client was last seen. An expired client file is never brought back.
    ///
    /// A client file may still need the history from `min(rh_base_version,
    /// locked_server_version)`. One that needs it from before the target
    /// version, and was not seen for longer than the time-to-live, is expired.
    /// Others keep the history from being trimmed past what they need. So no
    /// client file is expired when nothing could be trimmed anyway, as when \a
    /// max_base_version is no later than the current base version.
    ///
    /// A client whose file was expired, or whose download progress precedes
    /// the new base version, can only continue by a client reset: it gets
    /// `client_file_expired` at its next IDENT, download or upload. A new
    /// client starts from a state Realm, which must therefore be at
    /// \a max_base_version or later.
    TrimResult trim_history(const std::vector<ClientAccess>& accesses, std::chrono::seconds time_to_live,
                            version_type max_base_version, sync::VersionInfo&, util::Logger&);

    /// Perform a transaction on the shared group associated with this
    /// history. If the handler returns true, the transaction will be comitted,
    /// and the version info will be set accordingly. If the handler returns
    /// false, the transaction will be rolled back, and the version info will be
    /// left unmodified.
    ///
    /// \return True if, and only if the handler retured true.
    template <class H>
    bool transact(H handler, sync::VersionInfo&);

    std::vector<sync::Changeset> get_parsed_changesets(version_type begin, version_type end) const;

    // History inspection for debugging purposes and for testing the
    // backup.
    struct HistoryContents {

        struct ClientFile {
            std::uint_fast64_t ident_salt;
            std::uint_fast64_t client_version;
            std::uint_fast64_t rh_base_version;
            std::uint_fast64_t locked_server_version;
            // Zero if the entry has expired. Not compared by operator==().
            std::int_fast64_t last_seen_timestamp;
            std::vector<util::Optional<std::string>> reciprocal_history;
        };

        std::vector<ClientFile> client_files;

        std::uint_fast64_t history_base_version;
        std::uint_fast64_t base_version_salt;

        struct HistoryEntry {
            std::uint_fast64_t version_salt;
            std::uint_fast64_t client_file_ident;
            std::uint_fast64_t client_version;
            std::uint_fast64_t timestamp;
            std::uint_fast64_t cumul_byte_size;
            std::string changeset;
        };

        std::vector<HistoryEntry> sync_history;

        std::uint_fast64_t servers_client_file_ident;
    };

    // The contents of the entire Realm is returned in a HistoryContents object.
    // This function is used for testing the backup and for debugging.
    HistoryContents get_history_contents() const;

    // For testing: set the `last_seen` value of a client file entry, such as
    // to what an older version of the server wrote.
    void set_last_seen_timestamp_for_testing(file_ident_type client_file_ident, std::int_fast64_t value);

    // FIXME: This function was not designed to be public. At least document the
    // special conditions under which it can be called!
    SaltedVersion get_salted_server_version() const noexcept;

    // Overriding member functions in Replication
    void initialize(DB&) override;
    HistoryType get_history_type() const noexcept override;
    int get_history_schema_version() const noexcept override;
    bool is_upgradable_history_schema(int) const noexcept override;
    void upgrade_history_schema(int) override;
    _impl::History* _get_history_write() override;
    std::unique_ptr<_impl::History> _create_history_read() override;

    // Overriding member functions in Replication
    version_type prepare_changeset(const char*, std::size_t, version_type) override;

    // Overriding member functions in _impl::History
    void update_from_ref_and_version(ref_type ref, version_type) override;
    void update_from_parent(version_type) override;

    void set_group(Group* group, bool updated = false) override
    {
        _impl::History::set_group(group, updated);
        if (REALM_LIKELY(m_acc)) {
            _impl::GroupFriend::set_history_parent(*m_group, m_acc->root);
        }
    }

    // Overriding member functions in _impl::History
    //
    // The server keeps no continuous transactions history: every transaction
    // on a server file is started fresh and never advanced, so no changesets
    // are ever asked for. get_changesets() terminates if called, and there is
    // nothing for set_oldest_bound_version() to trim.
    void get_changesets(version_type, version_type, BinaryIterator*) const noexcept override;
    void set_oldest_bound_version(version_type) override {}
    void verify() const override;

private:
    // FIXME: Avoid use of optional type `std::int64_t`
    using IntegerBpTree = BPlusTree<std::int64_t>;

    class ReciprocalHistory;
    class TransformHistoryImpl;
    class DiscardAccessorsGuard;

    // clang-format off

    // Sizes of fixed-size arrays
    static constexpr int s_root_size = 4;
    static constexpr int s_client_files_size = 6;
    static constexpr int s_sync_history_size = 6;

    // Slots in root array of history compartment
    static constexpr int s_client_files_iip = 0;              // table ref
    static constexpr int s_history_base_version_iip = 1;      // version
    static constexpr int s_base_version_salt_iip = 2;         // salt
    static constexpr int s_sync_history_iip = 3;              // table ref

    // Slots in root array of `client_files` table
    static constexpr int s_cf_ident_salts_iip = 0;            // column ref
    static constexpr int s_cf_client_versions_iip = 1;        // column ref
    static constexpr int s_cf_rh_base_versions_iip = 2;       // column ref
    static constexpr int s_cf_recip_hist_refs_iip = 3;        // column ref
    static constexpr int s_cf_last_seen_timestamps_iip = 4;   // column ref (UNIX timestamps in seconds)
    static constexpr int s_cf_locked_server_versions_iip = 5; // column ref

    // Slots in root array of `sync_history` table
    static constexpr int s_sh_version_salts_iip = 0;    // column ref
    static constexpr int s_sh_origin_files_iip = 1;     // column ref
    static constexpr int s_sh_client_versions_iip = 2;  // column ref
    static constexpr int s_sh_timestamps_iip = 3;       // column ref
    static constexpr int s_sh_changesets_iip = 4;       // column ref
    static constexpr int s_sh_cumul_byte_sizes_iip = 5; // column_ref

    // clang-format on

    struct Accessors {
        Array root;
        Array client_files;    // List of columns
        Array sync_history;    // List of columns

        // Columns of Accessors::client_files
        BPlusTree<int64_t> cf_ident_salts;
        BPlusTree<int64_t> cf_client_versions;
        BPlusTree<int64_t> cf_rh_base_versions;
        BPlusTree<ref_type> cf_recip_hist_refs;
        BPlusTree<int64_t> cf_last_seen_timestamps;
        BPlusTree<int64_t> cf_locked_server_versions;

        // Columns of Accessors::sync_history
        BPlusTree<int64_t> sh_version_salts;
        BPlusTree<int64_t> sh_origin_files;
        BPlusTree<int64_t> sh_client_versions;
        BPlusTree<int64_t> sh_timestamps;
        BinaryColumn sh_changesets;
        BPlusTree<int64_t> sh_cumul_byte_sizes;

        Accessors(Allocator&) noexcept;

        void set_parent(ArrayParent* parent, size_t ndx_in_parent) noexcept;
        void init_from_ref(ref_type ref);
        void create();

    private:
        void init_children();
    };

    Context& m_context;

    // Salt to attach to new server versions (history entries) produced on
    // behalf of this history object. The salt is allowed to differ between
    // every server version, but for the purpose of compressibility (on the
    // wire), it is best to use the same when we can. What matters, is that if
    // the server state regresses (restore of backup), and a new server version
    // is generated with the same numerical value as one that existed before the
    // regression, then the two will have different salts attached to them (with
    // a high probability).
    salt_type m_salt_for_new_server_versions;

    DB* m_db = nullptr;

    // Current number of client file entries (Array::client_files). A cache of
    // `m_cf_ident_salts.size()`.
    mutable std::size_t m_num_client_files;

    // Server version produced by the changeset associated with the last entry
    // in the discarded prefix of the history (Array::sync_history), or zero if
    // no entries were ever discarded.
    mutable version_type m_history_base_version;

    // Current number of entries in the history (Array::sync_history). A cache
    // of `m_sh_changesets->size()`.
    mutable std::size_t m_history_size;

    // Salt associated with current server version (get_server_version()).
    mutable salt_type m_server_version_salt;

    // The construction of the array accessors need to be delayed, because the
    // allocator (Allocator) is not known at the time of construction of the
    // ServerHistory object.
    mutable util::Optional<Accessors> m_acc;

    bool m_is_local_changeset = true;

    std::vector<file_ident_type> m_client_file_order_buffer;

    void discard_accessors() const noexcept;
    void prepare_for_write();
    void create_empty_history();
    version_type get_server_version() const noexcept;
    salt_type get_server_version_salt(version_type server_version) const noexcept;
    void add_sync_history_entry(const HistoryEntry&);
    ChunkedBinaryData get_changeset(version_type server_version) const noexcept;
    version_type find_history_entry(file_ident_type remote_file_ident, version_type begin_version,
                                    version_type end_version, HistoryEntry&) const noexcept;
    version_type find_history_entry(file_ident_type remote_file_ident, version_type begin_version,
                                    version_type end_version, HistoryEntry&,
                                    version_type& last_integrated_remote_version) const noexcept;
    HistoryEntry get_history_entry(version_type server_version) const noexcept;
    bool received_from(const HistoryEntry&, file_ident_type remote_file_ident) const noexcept;

    SaltedFileIdent allocate_file_ident();
    void add_client_file(salt_type file_ident_salt);
    void expire_client_file(std::size_t client_file_index);
    void trim_sync_history(version_type new_base_version);
    std::int_fast64_t get_last_seen_timestamp_now() const noexcept;
    static std::int_fast64_t to_last_seen_timestamp(std::time_t) noexcept;

    BootstrapError do_bootstrap_client_session(SaltedFileIdent client_file_ident, DownloadCursor download_progress,
                                               SaltedVersion server_version, UploadCursor& upload_progress,
                                               version_type& locked_server_version,
                                               util::Logger& logger) const noexcept;

    /// Behaviour is undefined if `last_integrated_local_version` of any
    /// changeset is less than the value passed during any previous successful
    /// invocation of this function. The application can use
    /// validate_client_identity() to obtain the minimum value (as
    /// upload_progress.last_integrated_local_version).
    ///
    /// Behaviour is undefined if `last_integrated_local_version` of any
    /// changeset is greater than the current server version (as returned by
    /// get_server_version()).
    ///
    /// \param remote_file_ident The identifier of the client file from which
    /// the changes were received. It is an error to specify a client file
    /// whose entry in the "client files" table is expired.
    ///
    /// \return True if, and only if changes were made to the Realm file (state
    /// or history compartment).
    ///
    /// \throw sync::BadChangesetError If parsing of a changeset fails, or if
    /// application of the parsed changeset fails due to a problem with the
    /// changeset.
    ///
    /// \throw sync::TransformError If operational transformation of the
    /// changeset fails due to a problem with the changeset.
    ///
    /// FIXME: Bad changesets should not cause exceptions to be thrown. Use
    /// std::error_code instead.
    bool integrate_remote_changesets(file_ident_type remote_file_ident, UploadCursor upload_progress,
                                     version_type locked_server_version, const RemoteChangeset* changesets,
                                     std::size_t num_changesets, util::Logger&);

    bool update_upload_progress(version_type orig_client_version, ReciprocalHistory& recip_hist,
                                UploadCursor upload_progress);
};


class ServerHistory::Context {
public:
    virtual std::mt19937_64& server_history_get_random() noexcept = 0;

    /// The time used for the "last seen" timestamps of client files. The
    /// default implementation returns the current time of the system clock.
    virtual sync::Clock::time_point server_history_get_now() const noexcept;

protected:
    Context() noexcept = default;
};


std::ostream& operator<<(std::ostream& os, const ServerHistory::HistoryContents& hc);
bool operator==(const ServerHistory::HistoryContents&, const ServerHistory::HistoryContents&);


// Implementation

inline ServerHistory::IntegratableChangeset::IntegratableChangeset(file_ident_type cfi, timestamp_type ot,
                                                                   file_ident_type ofi, UploadCursor uc,
                                                                   BinaryData c) noexcept
    : client_file_ident{cfi}
    , origin_timestamp{ot}
    , origin_file_ident{ofi}
    , upload_cursor(uc)
    , changeset(c.data(), c.size())
{
}

inline ServerHistory::ServerHistory(Context& context)
    : m_context{context}
{
    // The synchronization protocol specification requires that server version
    // salts are nonzero positive integers that fit in 63 bits.
    std::mt19937_64& random = context.server_history_get_random();
    m_salt_for_new_server_versions =
        std::uniform_int_distribution<std::int_fast64_t>(1, 0x0'7FFF'FFFF'FFFF'FFFF)(random);
}

template <class H>
bool ServerHistory::transact(H handler, sync::VersionInfo& version_info)
{
    auto wt = m_db->start_write();                 // Throws
    if (handler(*wt)) {                            // Throws
        version_info.realm_version = wt->commit(); // Throws
        version_info.sync_version = get_salted_server_version();
        return true;
    }
    return false;
}


inline ServerHistory::Accessors::Accessors(Allocator& alloc) noexcept
    : root{alloc}
    , client_files{alloc}
    , sync_history{alloc}
    , cf_ident_salts{alloc}
    , cf_client_versions{alloc}
    , cf_rh_base_versions{alloc}
    , cf_recip_hist_refs{alloc}
    , cf_last_seen_timestamps{alloc}
    , cf_locked_server_versions{alloc}
    , sh_version_salts{alloc}
    , sh_origin_files{alloc}
    , sh_client_versions{alloc}
    , sh_timestamps{alloc}
    , sh_changesets{alloc}
    , sh_cumul_byte_sizes{alloc}
{
    client_files.set_parent(&root, s_client_files_iip);
    sync_history.set_parent(&root, s_sync_history_iip);

    cf_ident_salts.set_parent(&client_files, s_cf_ident_salts_iip);
    cf_client_versions.set_parent(&client_files, s_cf_client_versions_iip);
    cf_rh_base_versions.set_parent(&client_files, s_cf_rh_base_versions_iip);
    cf_recip_hist_refs.set_parent(&client_files, s_cf_recip_hist_refs_iip);
    cf_last_seen_timestamps.set_parent(&client_files, s_cf_last_seen_timestamps_iip);
    cf_locked_server_versions.set_parent(&client_files, s_cf_locked_server_versions_iip);

    sh_version_salts.set_parent(&sync_history, s_sh_version_salts_iip);
    sh_origin_files.set_parent(&sync_history, s_sh_origin_files_iip);
    sh_client_versions.set_parent(&sync_history, s_sh_client_versions_iip);
    sh_timestamps.set_parent(&sync_history, s_sh_timestamps_iip);
    sh_changesets.set_parent(&sync_history, s_sh_changesets_iip);
    sh_cumul_byte_sizes.set_parent(&sync_history, s_sh_cumul_byte_sizes_iip);
}

inline void ServerHistory::Accessors::set_parent(ArrayParent* parent, size_t index) noexcept
{
    root.set_parent(parent, index);
}

inline void ServerHistory::prepare_for_write()
{
    if (!m_acc)
        create_empty_history(); // Throws

    REALM_ASSERT(m_acc->sh_changesets.is_attached());
    REALM_ASSERT(m_acc->root.size() == s_root_size);
}

// Note: This function can be safely called during or after a transaction.
inline auto ServerHistory::get_server_version() const noexcept -> version_type
{
    return m_history_base_version + m_history_size;
}

// Note: This function can be safely called during or after a transaction.
inline auto ServerHistory::get_salted_server_version() const noexcept -> SaltedVersion
{
    version_type version = get_server_version();
    return SaltedVersion{version, m_server_version_salt};
}

inline auto ServerHistory::find_history_entry(file_ident_type remote_file_ident, version_type begin_version,
                                              version_type end_version, HistoryEntry& entry) const noexcept
    -> version_type
{
    version_type last_integrated_remote_version; // Dummy
    return find_history_entry(remote_file_ident, begin_version, end_version, entry, last_integrated_remote_version);
}

} // namespace _impl
} // namespace realm

#endif // REALM_NOINST_SERVER_HISTORY_HPP
