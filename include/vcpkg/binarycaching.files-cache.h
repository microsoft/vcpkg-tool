#pragma once

#include <vcpkg/base/fwd/diagnostics.h>
#include <vcpkg/base/fwd/json.h>
#include <vcpkg/base/fwd/optional.h>

#include <vcpkg/base/files.h>
#include <vcpkg/base/path.h>
#include <vcpkg/base/stringview.h>

#include <chrono>
#include <memory>
#include <queue>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace vcpkg
{
    // The layout of a "files" binary cache: "<root>/<first two characters of the abi>/<abi>.zip"
    Path files_archive_parent_path(const std::string& abi);
    Path files_archive_subpath(const std::string& abi);

    // Package ABIs are lowercase SHA256 hashes. Checking this also guarantees that an ABI read from a file cannot form
    // a path outside of the cache.
    bool is_valid_package_abi(StringView abi) noexcept;

    // The contents of "<root>/settings.json" of a "files" binary cache.
    struct FilesCacheSettings
    {
        enum class DeletePolicy
        {
            None,
            OldestAccessDate,
            OldestModificationDate,
        };

        // 0 means no limit
        int64_t max_size_in_bytes = 0;
        // 0 means no limit
        double keep_available_percentage = 4;
        // 0 means no limit
        std::chrono::nanoseconds max_age{};
        DeletePolicy delete_policy = DeletePolicy::None;

        bool deletion_enabled() const noexcept { return delete_policy != DeletePolicy::None; }

        // Returns the time that determines which archive is deleted first. Must only be called if deletion_enabled().
        int64_t last_time(const Filesystem& fs, const Path& path, std::error_code& ec) const;
    };

    // Returns nullopt and reports the problems to context if the settings are invalid; warnings are reported as well.
    Optional<FilesCacheSettings> parse_files_cache_settings(DiagnosticContext& context,
                                                            StringView text,
                                                            StringView origin);
    Json::Object serialize_files_cache_settings(const FilesCacheSettings& settings);

    enum class FilesCacheStoreResult
    {
        // The archive was stored
        Stored,
        // The archive was already in the cache, e.g. because another instance stored it first
        AlreadyPresent,
        // The archive does not fit into the configured limits, even if all other archives were deleted
        DoesNotFit,
        // Storing failed, see the error code
        Failed,
    };

    /**
     * Stores archives in a "files" binary cache while enforcing the limits configured in "<root>/settings.json". The
     * cache may be shared by several vcpkg instances, also on different machines. If the settings file doesn't exist,
     * it is created with default settings.
     *
     * All changes are made while holding the cache-wide lock "<root>/sync/lock":
     * 1. Read the journal of changes that other instances made since the last read.
     * 2. Delete the oldest archives until the new archive fits into the limits.
     * 3. Rename the new archive into place.
     * 4. Record the deleted and the new archives in the journal.
     *
     * The journal consists of immutable files "<root>/sync/<generation>/<sequence number>", one per change, with lines
     * "+<abi>;<size>;<unix time>" for stored and "-<abi>" for deleted archives. Network file systems like SMB don't
     * guarantee that a client sees the current content of a file that it has cached before, even under a lock, so
     * files are never modified after they were written. The next sequence number is reserved by creating the file
     * exclusively, which also proves that no newer file exists.
     * Journal files can be read without the lock: file n is complete once file n+1 exists, because the writer of file n
     * closes it before it releases the lock. So most of the journal is read before the lock is taken, which keeps the
     * time the lock is held short.
     * The first file of a generation lists all archives. When a generation becomes too long, a new generation is
     * started and the last file of the old generation points to it with a line "><generation>". The first generation is
     * created from a scan of the cache. Only completed archives in the cache layout are ever deleted.
     */
    struct FilesCacheManager
    {
        FilesCacheManager(DiagnosticContext& context, const Filesystem& fs, const Path& archives_root_dir);

        // Moves staged_path, a file on the same file system as the cache, to archive_path.
        // If the archive is not stored, staged_path is deleted.
        FilesCacheStoreResult store(DiagnosticContext& context,
                                    const Path& staged_path,
                                    const Path& archive_path,
                                    StringView package_abi,
                                    uint64_t file_size,
                                    std::error_code& ec);

        const FilesCacheSettings& settings() const noexcept { return m_settings; }
        // The size of all archives known to be in the cache, in bytes. Updated by store().
        int64_t current_size() const noexcept { return m_current_size; }

    private:
        struct QueueEntry
        {
            std::string abi;
            int64_t time;
            bool operator>(const QueueEntry& other) const noexcept
            {
                // the abi makes the order deterministic for archives with the same time
                return time != other.time ? time > other.time : abi > other.abi;
            }
        };

        std::unique_ptr<IExclusiveFileLock> take_lock(DiagnosticContext& context);
        void catch_up_without_lock();
        bool read_journal_file(const Path& path, std::error_code& ec);
        bool sync_with_journal();
        bool find_current_generation();
        void enter_generation(uint64_t generation);
        void apply_journal_line(StringView line);
        bool start_new_generation(bool scan_cache);
        void finish_transaction();
        bool make_space_for(uint64_t file_size);

        Path generation_path(uint64_t generation) const;
        Path journal_path(uint64_t generation, uint64_t sequence) const;
        Path archive_path(StringView abi) const;
        void add_archive(std::string abi, uint64_t size, int64_t time);
        void remove_archive(const std::string& abi);

        const Filesystem& m_fs;
        Path m_archives_root_dir;
        Path m_sync_root_dir;
        FilesCacheSettings m_settings;

        struct ArchiveInfo
        {
            uint64_t size;
            // the newest known time, see FilesCacheSettings::last_time()
            int64_t time;
        };
        // The archives known to be in the cache
        std::unordered_map<std::string, ArchiveInfo> m_archives;
        // Deletion candidates, oldest first. Entries of archives that are no longer in m_archives are skipped, and
        // entries of archives that were used in the meantime are re-queued with their new time.
        std::priority_queue<QueueEntry, std::vector<QueueEntry>, std::greater<QueueEntry>> m_deletion_queue;
        // Signed because the computations in make_space_for() can become negative.
        int64_t m_current_size = 0;

        // The journal generation and the last sequence number that was read; 0 if none.
        uint64_t m_generation = 0;
        uint64_t m_sequence = 0;
        // The journal file reserved for the current change, and the lines to write to it
        WriteFilePointer m_reserved_journal_file;
        std::string m_pending_journal_lines;
    };
}
