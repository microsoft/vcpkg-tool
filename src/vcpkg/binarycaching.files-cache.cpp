#include <vcpkg/base/checks.h>
#include <vcpkg/base/chrono.h>
#include <vcpkg/base/contractual-constants.h>
#include <vcpkg/base/diagnostics.h>
#include <vcpkg/base/json.h>
#include <vcpkg/base/jsonreader.h>
#include <vcpkg/base/messages.h>
#include <vcpkg/base/parse.h>
#include <vcpkg/base/strings.h>
#include <vcpkg/base/system.debug.h>
#include <vcpkg/base/util.h>
#include <vcpkg/base/uuid.h>

#include <vcpkg/binarycaching.files-cache.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <limits>
#include <ratio>
#include <thread>

using namespace vcpkg;

namespace
{
    // The length of a package ABI (SHA256 as hex)
    constexpr size_t ABI_LENGTH = 64;

    // When a journal generation has this many files, a new generation is started
    constexpr uint64_t MAX_JOURNAL_FILES_PER_GENERATION = 1000;
    // Journal timestamps outside of [0, 2262-04-11] are invalid. File times are signed 64-bit nanoseconds on POSIX, so
    // later times can't be converted to file times.
    constexpr int64_t MAX_JOURNAL_UNIX_SECONDS = std::numeric_limits<int64_t>::max() / 1'000'000'000 - 1;
    // Archive sizes and the total size of the cache are at most this large (about 2.3e18 bytes, more than the maximum
    // size limit), so that adding a size to the total can't overflow.
    constexpr int64_t MAX_TRACKED_SIZE = int64_t{1} << 61;

    bool is_lower_hex(StringView text) noexcept
    {
        return std::all_of(text.begin(), text.end(), ParserBase::is_hex_digit_lower);
    }

    // Writes content to the file and closes it. Returns false if the content may not have been written completely.
    bool write_and_close(WriteFilePointer& file, StringView content)
    {
        const bool written = file.write(content.data(), 1, content.size()) == content.size();
        const bool closed = file.try_close();
        return written && closed;
    }

    StringView delete_policy_name(FilesCacheSettings::DeletePolicy policy)
    {
        switch (policy)
        {
            case FilesCacheSettings::DeletePolicy::None: return "None";
            case FilesCacheSettings::DeletePolicy::OldestAccessDate: return "OldestAccessDate";
            case FilesCacheSettings::DeletePolicy::OldestModificationDate: return "OldestModificationDate";
        }
        Checks::unreachable(VCPKG_LINE_INFO);
    }

    struct DeletePolicyDeserializer final : Json::IDeserializer<FilesCacheSettings::DeletePolicy>
    {
        LocalizedString type_name() const override { return LocalizedString::from_raw("DeletePolicy"); }
        Optional<FilesCacheSettings::DeletePolicy> visit_string(Json::Reader& r, StringView value) const override
        {
            if (value == "None")
            {
                return FilesCacheSettings::DeletePolicy::None;
            }
            else if (value == "OldestAccessDate")
            {
                return FilesCacheSettings::DeletePolicy::OldestAccessDate;
            }
            else if (value == "OldestModificationDate")
            {
                return FilesCacheSettings::DeletePolicy::OldestModificationDate;
            }
            r.add_generic_error(type_name(), msg::format(msgFileCacheSettingsUnknownDeletePolicy, msg::value = value));
            return nullopt;
        }
    };

    struct FilesCacheSettingsDeserializer final : Json::IDeserializer<FilesCacheSettings>
    {
        LocalizedString type_name() const override { return LocalizedString::from_raw("FilesCacheSettings"); }

        // The upper bounds keep the conversions below in range: 1e9 GB fit into an int64_t number of bytes and
        // 100000 days fit into std::chrono::nanoseconds, which can hold about 106751 days.
        constexpr static double MAX_SIZE_GB_LIMIT = 1'000'000'000;
        constexpr static double MAX_AGE_DAYS_LIMIT = 100'000;
        constexpr static double KEEP_AVAILABLE_PERCENTAGE_LIMIT = 100;

        Optional<FilesCacheSettings> visit_object(Json::Reader& reader, const Json::Object& obj) const override
        {
            FilesCacheSettings settings;
            DeletePolicyDeserializer delete_policy_deserializer;
            reader.required_object_field(LocalizedString::from_raw(JsonIdDeletePolicy),
                                         obj,
                                         JsonIdDeletePolicy,
                                         settings.delete_policy,
                                         delete_policy_deserializer);

            const auto read_bounded_number = [&](StringLiteral field, double& value, double limit) {
                reader.optional_object_field(obj, field, value, Json::NonNegativeNumberDeserializer::instance);
                if (value > limit)
                {
                    reader.add_field_name_error(
                        type_name(), field, msg::format(msgFileCacheSettingsValueTooLarge, msg::value = limit));
                    value = 0;
                }
            };

            double gb = 0;
            read_bounded_number(JsonIdMaxSizeInGb, gb, MAX_SIZE_GB_LIMIT);
            settings.max_size_in_bytes = static_cast<int64_t>(gb * std::giga::num);
            read_bounded_number(
                JsonIdKeepAvailableInPercentage, settings.keep_available_percentage, KEEP_AVAILABLE_PERCENTAGE_LIMIT);
            double days = 0;
            read_bounded_number(JsonIdMaxAgeInDays, days, MAX_AGE_DAYS_LIMIT);
            using namespace std::chrono;
            settings.max_age = duration_cast<nanoseconds>(days * duration<double, hours::period>(24));

            static constexpr std::array<StringView, 4> valid_fields = {
                JsonIdMaxSizeInGb, JsonIdMaxAgeInDays, JsonIdKeepAvailableInPercentage, JsonIdDeletePolicy};
            for (const auto& key_value : obj)
            {
                if (!Strings::starts_with(key_value.first, "$") &&
                    !Util::Vectors::contains(valid_fields, key_value.first))
                {
                    reader.add_warning(LocalizedString::from_raw(key_value.first), "unknown field");
                }
            }
            // Skip this check after errors; such settings are rejected anyway.
            if (!reader.messages().any_errors() && settings.deletion_enabled() && settings.max_age.count() == 0 &&
                settings.keep_available_percentage == 0 && settings.max_size_in_bytes == 0)
            {
                reader.add_warning(LocalizedString::from_raw(JsonIdDeletePolicy),
                                   msg::format(msgFileCacheSettingsNoLimit));
                settings.delete_policy = FilesCacheSettings::DeletePolicy::None;
            }

            return settings;
        }
    };

    bool write_settings_file(DiagnosticContext& context,
                             const Filesystem& fs,
                             const Path& path,
                             const FilesCacheSettings& settings)
    {
        auto obj = serialize_files_cache_settings(settings);
        obj.insert(JsonIdDollarSchema,
                   "https://raw.githubusercontent.com/microsoft/vcpkg-tool/main/docs/file-cache-settings.schema.json");
        obj.sort_keys();
        return fs.write_contents(context, path, Json::stringify(obj));
    }

    // Checks if the file system updates the "last access time" of a file when it is read.
    bool is_access_time_updated(const Filesystem& fs, const Path& path)
    {
        using namespace std::chrono;
        const auto old_access_time = fs.file_time_now() - to_file_time_duration(30 * 24h);
        std::error_code ec;
        fs.last_access_time(path, old_access_time, ec);
        if (ec)
        {
            return false;
        }

        (void)fs.read_contents(path, ec);
        if (ec)
        {
            return false;
        }

        const auto new_access_time = fs.last_access_time(path, ec);
        return !ec && new_access_time > old_access_time;
    }

    // Creates a settings file that doesn't limit the size of the cache, so that caches created by earlier versions of
    // vcpkg keep their behavior. The file shows the user which settings exist.
    FilesCacheSettings create_default_settings_file(DiagnosticContext& context,
                                                    const Filesystem& fs,
                                                    const Path& settings_path)
    {
        FilesCacheSettings settings;
        fs.create_directories(settings_path.parent_path(), IgnoreErrors{});

        // Write the settings to a temporary file first and rename it into place, so that concurrent instances never
        // read a partially written settings file.
        const Path temp_path = fmt::format("{}.{}.tmp", settings_path.native(), generate_random_UUID());
        if (!write_settings_file(context, fs, temp_path, settings))
        {
            fs.remove(temp_path, IgnoreErrors{});
            return settings;
        }

        // Recommend the policy that works on this file system
        const auto recommended_policy = is_access_time_updated(fs, temp_path)
                                            ? FilesCacheSettings::DeletePolicy::OldestAccessDate
                                            : FilesCacheSettings::DeletePolicy::OldestModificationDate;

        std::error_code ec;
        fs.rename(temp_path, settings_path, ec);
        if (ec)
        {
            // Probably another instance created the settings file concurrently, which is fine.
            Debug::println("Failed to rename ", temp_path, " to ", settings_path, ": ", ec.message());
            fs.remove(temp_path, IgnoreErrors{});
            return settings;
        }

        context.report(DiagnosticLine{DiagKind::None,
                                      msg::format(msgFileCacheSettingsCreated,
                                                  msg::path = settings_path,
                                                  msg::value = delete_policy_name(recommended_policy))});
        return settings;
    }

    Optional<FilesCacheSettings> get_files_cache_settings(DiagnosticContext& context,
                                                          const Filesystem& fs,
                                                          const Path& settings_path)
    {
        if (!fs.exists(settings_path, IgnoreErrors{}))
        {
            return create_default_settings_file(context, fs, settings_path);
        }

        auto maybe_contents = fs.try_read_contents(context, settings_path);
        if (auto contents = maybe_contents.get())
        {
            auto maybe_settings = parse_files_cache_settings(context, contents->content, settings_path);
            if (maybe_settings)
            {
                Debug::println("Read settings file ", settings_path);
            }
            return maybe_settings;
        }

        return nullopt;
    }
}

namespace vcpkg
{
    Path files_archive_parent_path(const std::string& abi) { return Path(abi.substr(0, 2)); }
    Path files_archive_subpath(const std::string& abi) { return files_archive_parent_path(abi) / (abi + ".zip"); }

    bool is_valid_package_abi(StringView abi) noexcept { return abi.size() == ABI_LENGTH && is_lower_hex(abi); }

    int64_t FilesCacheSettings::last_time(const Filesystem& fs, const Path& path, std::error_code& ec) const
    {
        switch (delete_policy)
        {
            case DeletePolicy::OldestAccessDate: return fs.last_access_time(path, ec);
            case DeletePolicy::OldestModificationDate: return fs.last_write_time(path, ec);
            case DeletePolicy::None:
            default: Checks::unreachable(VCPKG_LINE_INFO);
        }
    }

    Optional<FilesCacheSettings> parse_files_cache_settings(DiagnosticContext& context,
                                                            StringView text,
                                                            StringView origin)
    {
        auto maybe_obj = Json::parse_object(context, text, origin);
        if (!maybe_obj)
        {
            return nullopt;
        }

        FilesCacheSettingsDeserializer deserializer;
        Json::Reader reader(origin);
        auto maybe_settings = deserializer.visit(reader, *maybe_obj.get());
        reader.messages().report(context);
        if (reader.messages().any_errors() || !maybe_settings)
        {
            // Don't delete anything based on partially read settings.
            context.report(DiagnosticLine{DiagKind::Warning, origin, msg::format(msgFileCacheSettingsInvalid)});
            return nullopt;
        }

        return maybe_settings;
    }

    Json::Object serialize_files_cache_settings(const FilesCacheSettings& settings)
    {
        Json::Object obj;
        if (settings.max_size_in_bytes)
        {
            obj.insert(JsonIdMaxSizeInGb, Json::Value::number(settings.max_size_in_bytes / double(std::giga::num)));
        }
        obj.insert(JsonIdDeletePolicy, delete_policy_name(settings.delete_policy));
        if (settings.max_age.count())
        {
            using namespace std::chrono;
            double days = duration_cast<duration<double, std::ratio<24 * 60 * 60>>>(settings.max_age).count();
            obj.insert(JsonIdMaxAgeInDays, Json::Value::number(days));
        }
        // Always written: a missing field means the default, which is not 0
        obj.insert(JsonIdKeepAvailableInPercentage, Json::Value::number(settings.keep_available_percentage));
        return obj;
    }

    FilesCacheManager::FilesCacheManager(DiagnosticContext& context,
                                         const Filesystem& fs,
                                         const Path& archives_root_dir,
                                         std::chrono::seconds lock_timeout)
        : m_fs(fs)
        , m_archives_root_dir(archives_root_dir)
        , m_sync_root_dir(archives_root_dir / FileSync)
        , m_lock_timeout(lock_timeout)
        , m_settings(get_files_cache_settings(context, fs, archives_root_dir / FileSettingsDotJson)
                         .value_or(FilesCacheSettings{}))
    {
        if (!m_settings.deletion_enabled())
        {
            return;
        }

        std::error_code ec;
        fs.create_directories(m_sync_root_dir, ec);
        if (ec)
        {
            context.report(DiagnosticLine{DiagKind::Warning,
                                          msg::format(msgFileCacheSyncDirectoryCreationFailed,
                                                      msg::path = m_sync_root_dir,
                                                      msg::error_msg = ec.message())});
            m_settings.delete_policy = FilesCacheSettings::DeletePolicy::None;
        }
    }

    FilesCacheStoreResult FilesCacheManager::store(DiagnosticContext& context,
                                                   const Path& staged_path,
                                                   const Path& archive_path,
                                                   StringView package_abi,
                                                   uint64_t file_size,
                                                   std::error_code& ec)
    {
        std::unique_ptr<IExclusiveFileLock> lock;
        Optional<std::vector<Path>> listed_archives;
        if (m_settings.deletion_enabled())
        {
            if (!m_untracked_archives_checked)
            {
                // Listing the cache can take a while, so it is done without the lock
                listed_archives = list_archives();
            }

            catch_up_without_lock();
            lock = take_lock(context);
            if (lock && !sync_with_journal())
            {
                context.report(DiagnosticLine{DiagKind::Warning,
                                              msg::format(msgFileCacheJournalFailed, msg::path = m_sync_root_dir)});
                // The archives stored during this run are found as untracked archives by the next run
                m_settings.delete_policy = FilesCacheSettings::DeletePolicy::None;
                lock.reset();
            }
        }

        if (!lock)
        {
            // The size of the cache is not managed
            const bool stored = m_fs.rename_or_delete(staged_path, archive_path, ec);
            if (ec)
            {
                m_fs.remove(staged_path, IgnoreErrors{});
                return FilesCacheStoreResult::Failed;
            }
            return stored ? FilesCacheStoreResult::Stored : FilesCacheStoreResult::AlreadyPresent;
        }

        if (auto archives = listed_archives.get())
        {
            // Once per run, so that archives which were stored without the journal (by older versions of vcpkg, by
            // instances that couldn't take the lock or by hand) count towards the limits. If the cache couldn't be
            // listed completely, this is tried again with the next archive.
            m_untracked_archives_checked = true;
            for (const auto& path : *archives)
            {
                track_if_untracked(path.stem().to_string(), path);
            }
        }

        FilesCacheStoreResult result;
        if (m_fs.exists(archive_path, IgnoreErrors{}))
        {
            // Archives with the same abi are equivalent, so keep the existing one instead of deleting other archives
            // to make space for a replacement.
            m_fs.remove(staged_path, IgnoreErrors{});
            track_if_untracked(package_abi.to_string(), archive_path);
            result = FilesCacheStoreResult::AlreadyPresent;
        }
        else if (!make_space_for(file_size))
        {
            m_fs.remove(staged_path, IgnoreErrors{});
            result = FilesCacheStoreResult::DoesNotFit;
        }
        else
        {
            // rename_or_delete returns false without an error if the archive already exists
            const bool stored = m_fs.rename_or_delete(staged_path, archive_path, ec);
            if (ec)
            {
                m_fs.remove(staged_path, IgnoreErrors{});
                result = FilesCacheStoreResult::Failed;
            }
            else if (stored)
            {
                const auto now = m_fs.file_time_now();
                add_archive(package_abi.to_string(), file_size, now);
                m_pending_journal_lines +=
                    fmt::format("+{};{};{}\n", package_abi, file_size, file_time_to_unix_seconds(now));
                result = FilesCacheStoreResult::Stored;
            }
            else
            {
                result = FilesCacheStoreResult::AlreadyPresent;
            }
        }

        // Record the changes before the lock is released, so that the next holder sees them
        finish_transaction();
        return result;
    }

    std::unique_ptr<IExclusiveFileLock> FilesCacheManager::take_lock(DiagnosticContext& context)
    {
        const auto lock_path = m_sync_root_dir / FileLock;
        // try_take_exclusive_file_lock waits about 1.5 seconds. Other instances hold the lock only briefly, so keep
        // trying for a while, but not forever in case an instance hangs while holding it.
        const auto deadline = std::chrono::steady_clock::now() + m_lock_timeout;
        std::unique_ptr<IExclusiveFileLock> lock;
        SinkBufferedDiagnosticContext lock_context{null_sink};
        do
        {
            lock_context.lines.clear();
            const auto attempt_start = std::chrono::steady_clock::now();
            lock = m_fs.try_take_exclusive_file_lock(lock_context, lock_path);
            if (!lock && std::chrono::steady_clock::now() - attempt_start < std::chrono::seconds(1))
            {
                // The attempt failed without waiting, so the lock can't be used at all
                break;
            }
        } while (!lock && std::chrono::steady_clock::now() < deadline);

        if (!lock)
        {
            context.report(
                DiagnosticLine{DiagKind::Warning, msg::format(msgFileCacheLockFailed, msg::path = lock_path)});
            // The reason is not an error of this run: the archives are still stored
            for (const auto& line : lock_context.lines)
            {
                context.report(DiagnosticLine{DiagKind::Note, line.message_text()});
            }
            // Don't wait for the lock again during this run
            m_settings.delete_policy = FilesCacheSettings::DeletePolicy::None;
        }

        return lock;
    }

    // Reads the journal files that are complete, which doesn't need the lock; see FilesCacheManager.
    void FilesCacheManager::catch_up_without_lock()
    {
        if (m_generation == 0 && !find_current_generation())
        {
            return;
        }

        for (;;)
        {
            // File n is complete once file n+1 exists. The check doesn't read file n, so this client never caches the
            // content of a journal file that is still being written.
            if (!m_fs.exists(journal_path(m_generation, m_sequence + 2), IgnoreErrors{}))
            {
                return;
            }

            std::error_code ec;
            if (!read_journal_file(journal_path(m_generation, m_sequence + 1), ec))
            {
                // e.g. the generation was deleted; sync_with_journal() handles that while holding the lock
                return;
            }
        }
    }

    // Reads a journal file and applies its changes. Returns false if the file can't be read.
    bool FilesCacheManager::read_journal_file(const Path& path, std::error_code& ec)
    {
        auto file = m_fs.open_for_read(path, ec);
        if (ec)
        {
            return false;
        }

        const auto content = file.read_to_end(ec);
        if (ec)
        {
            return false;
        }

        if (m_sequence == 0)
        {
            // The first journal file of a generation lists all archives
            reset_state();
            m_followed_redirect = false;
        }

        ++m_sequence;
        // A journal file that a crashed instance didn't finish ends with an incomplete line, which is ignored.
        size_t line_start = 0;
        for (size_t line_end; (line_end = content.find('\n', line_start)) != std::string::npos;
             line_start = line_end + 1)
        {
            const StringView line{content.data() + line_start, line_end - line_start};
            if (Strings::starts_with(line, ">"))
            {
                // The generation was replaced by a new one
                auto next_generation = Strings::strto<uint64_t>(line.substr(1));
                if (next_generation && *next_generation.get() > m_generation)
                {
                    // The state is kept until the first file of the new generation is read, so that it can be
                    // written if the instance that started the generation didn't write it; see sync_with_journal()
                    enter_generation(*next_generation.get());
                    m_followed_redirect = true;
                }
                else
                {
                    Debug::println("Invalid journal file ", path);
                }
                break;
            }

            apply_journal_line(line);
        }

        return true;
    }

    // Reads all journal files that were written since the last call and reserves the next one in
    // m_reserved_journal_file. Must be called while holding the lock. Returns false if the journal can't be used.
    bool FilesCacheManager::sync_with_journal()
    {
        if (m_generation == 0 && !find_current_generation() && !start_new_generation())
        {
            // There is no journal and none could be created
            return false;
        }

        // How long to retry when the client's cache of the share is outdated, e.g. a journal file exists according to
        // the server but not according to the client. Windows caches "not found" results for 5 seconds and directory
        // listings for 10 seconds by default.
        const auto stale_cache_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        auto stale_cache_delay = std::chrono::milliseconds(50);
        const auto wait_for_stale_cache = [&] {
            if (std::chrono::steady_clock::now() >= stale_cache_deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(stale_cache_delay);
            stale_cache_delay = (std::min)(stale_cache_delay * 2, std::chrono::milliseconds(1000));
            return true;
        };
        bool rediscovered = false;

        for (;;)
        {
            const auto path = journal_path(m_generation, m_sequence + 1);
            std::error_code ec;
            if (read_journal_file(path, ec))
            {
                continue;
            }

            if (!is_not_found_errc(ec))
            {
                Debug::println("Failed to read ", path, ": ", ec.message());
                return false;
            }

            if (m_sequence == 0)
            {
                // The first file of a generation is always a full list of the archives, so it is never reserved like
                // the other journal files.
                if (m_followed_redirect)
                {
                    // The previous generation points to this one, but the instance that started it stopped before it
                    // wrote the first file. The current state is the state at the end of the previous generation,
                    // which is what the first file lists. If the first file exists after all and the client's cache
                    // is outdated, it is replaced by an equivalent one.
                    if (write_first_journal_file(m_generation, ec))
                    {
                        m_followed_redirect = false;
                        m_sequence = 1;
                        continue;
                    }

                    if (!is_not_found_errc(ec))
                    {
                        return false;
                    }
                    // The directory of the generation doesn't exist
                }

                ec = std::make_error_code(std::errc::no_such_file_or_directory);
            }
            else
            {
                // Reserve the next journal file. The exclusive creation is checked by the server, so if it succeeds,
                // all journal files were read.
                m_reserved_journal_file = WriteFilePointer(path, Append::NO, Overwrite::NO, ec);
            }

            if (ec)
            {
                if (ec == std::errc::file_exists && wait_for_stale_cache())
                {
                    continue;
                }

                if (ec == std::errc::no_such_file_or_directory)
                {
                    if (rediscovered && !wait_for_stale_cache())
                    {
                        // An outdated listing keeps showing a deleted generation
                        Debug::println("Failed to find the current journal generation in ", m_sync_root_dir);
                        return false;
                    }
                    rediscovered = true;

                    // The generation was deleted because this instance didn't read the journal for a long time, so a
                    // newer one exists. If a generation points to a generation whose directory doesn't exist (e.g. it
                    // was deleted by hand), finding the current generation would find the older one again, which
                    // points to the missing one again; a new generation is started after it instead.
                    const auto missing_generation = m_generation;
                    const bool followed_redirect = m_followed_redirect;
                    m_generation = 0;
                    const bool found = find_current_generation();
                    if ((!found || (followed_redirect && m_generation < missing_generation)) && !start_new_generation())
                    {
                        return false;
                    }
                    continue;
                }

                Debug::println("Failed to create ", path, ": ", ec.message());
                return false;
            }

            // Old generations are deleted when a new one is started, but files that another client has open, and so
            // the directory, can stay. Writing into such a generation would be lost, so check that no newer generation
            // exists; the first file of a newer generation is only written after this one points to it, or when it
            // was started without knowing this one.
            if (const auto newer_generation = find_newer_generation())
            {
                Debug::println(fmt::format("Journal generation {} was replaced by {}", m_generation, newer_generation));
                m_reserved_journal_file.try_close();
                m_fs.remove(path, IgnoreErrors{});
                enter_generation(newer_generation);
                continue;
            }

            if (m_sequence < MAX_JOURNAL_FILES_PER_GENERATION)
            {
                return true;
            }

            if (!point_to_new_generation())
            {
                return false;
            }
            // Continue in the new generation: write its first file and reserve its second one
        }
    }

    // Finds the newest journal generation by scanning the sync directory. If the listing of the directory is outdated,
    // the generation that is found points to the newer ones.
    bool FilesCacheManager::find_current_generation()
    {
        uint64_t newest = 0;
        for (const auto& dir : m_fs.get_directories_non_recursive(m_sync_root_dir, IgnoreErrors{}))
        {
            auto generation = Strings::strto<uint64_t>(dir.filename());
            if (generation && *generation.get() > newest &&
                m_fs.exists(journal_path(*generation.get(), 1), IgnoreErrors{}))
            {
                newest = *generation.get();
            }
        }

        if (newest == 0)
        {
            return false;
        }

        enter_generation(newest);
        return true;
    }

    // Returns the oldest generation after the current one that has a first journal file, or 0 if there is none.
    // Generation numbers can have gaps, because directories of generations that were never started are skipped. The
    // next number is checked directly, because opening a file asks the server, and the others are taken from the
    // listing of the sync directory. That listing may be outdated, but a newer generation that this instance missed
    // isn't new.
    uint64_t FilesCacheManager::find_newer_generation() const
    {
        std::vector<uint64_t> candidates{m_generation + 1};
        for (const auto& dir : m_fs.get_directories_non_recursive(m_sync_root_dir, IgnoreErrors{}))
        {
            auto generation = Strings::strto<uint64_t>(dir.filename());
            if (generation && *generation.get() > m_generation + 1)
            {
                candidates.push_back(*generation.get());
            }
        }

        std::sort(candidates.begin(), candidates.end());
        for (const auto generation : candidates)
        {
            std::error_code ec;
            if (m_fs.open_for_read(journal_path(generation, 1), ec) && !ec)
            {
                return generation;
            }
        }

        return 0;
    }

    // The state is replaced when the first journal file of the generation is read
    void FilesCacheManager::enter_generation(uint64_t generation)
    {
        m_generation = generation;
        m_sequence = 0;
        m_followed_redirect = false;
    }

    void FilesCacheManager::reset_state()
    {
        m_archives.clear();
        m_deletion_queue = {};
        m_current_size = 0;
    }

    void FilesCacheManager::apply_journal_line(StringView line)
    {
        if (line.empty())
        {
            return;
        }

        const auto fields = Strings::split(line.substr(1), ';');
        if (line[0] == '+' && fields.size() == 3 && is_valid_package_abi(fields[0]))
        {
            auto size = Strings::strto<uint64_t>(fields[1]);
            auto seconds = Strings::strto<int64_t>(fields[2]);
            // Out of range values can only come from a corrupt journal; they would overflow the computations below
            if (size && *size.get() <= static_cast<uint64_t>(MAX_TRACKED_SIZE) && seconds && *seconds.get() >= 0 &&
                *seconds.get() <= MAX_JOURNAL_UNIX_SECONDS)
            {
                add_archive(fields[0], *size.get(), unix_seconds_to_file_time(*seconds.get()));
            }
        }
        else if (line[0] == '-' && fields.size() == 1 && is_valid_package_abi(fields[0]))
        {
            remove_archive(fields[0]);
        }
    }

    // Creates the directory of a new generation after the current one and returns its number, or 0 if that fails.
    // Directories that exist because an instance stopped while starting a generation are skipped. If a directory
    // exists whose first journal file can be opened, the generation is in use, e.g. because the listing of the sync
    // directory that was used to find the current generation was outdated. Its number is returned and in_use is set,
    // so that the caller joins it instead of starting a second journal that other instances don't read.
    uint64_t FilesCacheManager::create_generation_directory(bool& in_use)
    {
        in_use = false;
        uint64_t generation = m_generation;
        std::error_code ec;
        do
        {
            ++generation;
            if (m_fs.create_directory(generation_path(generation), ec))
            {
                return generation;
            }

            // false without an error means the directory exists. Opening the file asks the server, unlike the
            // directory listing, which the client may have cached.
            std::error_code open_ec;
            if (!ec && m_fs.open_for_read(journal_path(generation, 1), open_ec) && !open_ec)
            {
                in_use = true;
                return generation;
            }
        } while (!ec);

        Debug::println("Failed to create ", generation_path(generation), ": ", ec.message());
        return 0;
    }

    // Starts a new generation whose first file lists the archives found by scanning the cache
    bool FilesCacheManager::start_new_generation()
    {
        bool in_use;
        const auto generation = create_generation_directory(in_use);
        if (generation == 0)
        {
            return false;
        }

        if (in_use)
        {
            // The caller reads its journal
            enter_generation(generation);
            return true;
        }

        const auto archives = list_archives();
        if (!archives)
        {
            // An incomplete list would not count the missing archives until they are found as untracked archives
            m_fs.remove_all(generation_path(generation), IgnoreErrors{});
            enter_generation(0);
            return false;
        }

        reset_state();
        for (const auto& path : *archives.get())
        {
            uint64_t size;
            int64_t time;
            if (stat_archive(path, size, time))
            {
                add_archive(path.stem().to_string(), size, time);
            }
        }

        std::error_code ec;
        if (!write_first_journal_file(generation, ec))
        {
            // No instance can find the generation without its first file, so it can be deleted
            m_fs.remove_all(generation_path(generation), IgnoreErrors{});
            reset_state();
            enter_generation(0);
            return false;
        }

        enter_generation(generation);
        m_sequence = 1;
        return true;
    }

    // Starts a new generation and points the current one to it with the reserved journal file. The first file of the
    // new generation is written afterwards by sync_with_journal(). That way, no instance can find the new generation
    // before the previous one points to it, which would leave the instances that are in the previous generation behind.
    bool FilesCacheManager::point_to_new_generation()
    {
        const auto old_generation = m_generation;
        // If the new generation is already in use, the current one points to it as well, and its first file is read
        bool in_use;
        const auto new_generation = create_generation_directory(in_use);
        auto reserved = std::move(m_reserved_journal_file);
        const Path reserved_path = reserved.path();
        if (new_generation != 0 && write_and_close(reserved, fmt::format(">{}\n", new_generation)))
        {
            // Instances that are behind follow the journal from the previous generation; older ones are deleted
            for (const auto& dir : m_fs.get_directories_non_recursive(m_sync_root_dir, IgnoreErrors{}))
            {
                auto generation = Strings::strto<uint64_t>(dir.filename());
                if (generation && *generation.get() < old_generation)
                {
                    m_fs.remove_all(dir, IgnoreErrors{});
                }
            }

            enter_generation(new_generation);
            m_followed_redirect = true;
            return true;
        }

        Debug::println("Failed to write ", reserved_path);
        reserved.try_close();
        std::error_code ec;
        m_fs.remove(reserved_path, ec);
        if (!ec && new_generation != 0 && !in_use)
        {
            // Nothing points to the new generation anymore
            m_fs.remove_all(generation_path(new_generation), IgnoreErrors{});
        }
        // Otherwise the pointer may have been written; instances that follow it write the first file of the new
        // generation
        return false;
    }

    // Writes the first journal file of a generation, which lists all archives. It is written under another name and
    // renamed into place, so that an instance that stops while writing it doesn't leave an incomplete list behind.
    bool FilesCacheManager::write_first_journal_file(uint64_t generation, std::error_code& ec)
    {
        std::string content;
        for (const auto& archive : m_archives)
        {
            fmt::format_to(std::back_inserter(content),
                           "+{};{};{}\n",
                           archive.first,
                           archive.second.size,
                           file_time_to_unix_seconds(archive.second.time));
        }

        const auto path = journal_path(generation, 1);
        const Path temp_path = fmt::format("{}.{}.tmp", path.native(), generate_random_UUID());
        WriteFilePointer file(temp_path, Append::NO, Overwrite::NO, ec);
        if (!ec)
        {
            if (write_and_close(file, content))
            {
                m_fs.rename(temp_path, path, ec);
            }
            else
            {
                ec = std::make_error_code(std::errc::io_error);
            }
        }

        if (ec)
        {
            Debug::println("Failed to write ", path, ": ", ec.message());
            m_fs.remove(temp_path, IgnoreErrors{});
            return false;
        }

        return true;
    }

    void FilesCacheManager::finish_transaction()
    {
        if (!m_reserved_journal_file)
        {
            return;
        }

        const Path path = m_reserved_journal_file.path();
        bool written = false;
        if (!m_pending_journal_lines.empty())
        {
            written = write_and_close(m_reserved_journal_file, m_pending_journal_lines);
            if (!written)
            {
                // e.g. the disk is full. Other instances learn about deleted archives when they try to delete them,
                // and about the stored archive when they look for untracked archives.
                Debug::println("Failed to write ", path);
            }
            m_pending_journal_lines.clear();
        }

        m_reserved_journal_file.try_close();
        if (written)
        {
            ++m_sequence;
            return;
        }

        // Nobody has read the reserved file, so its sequence number can be used again
        std::error_code ec;
        m_fs.remove(path, ec);
        if (ec)
        {
            // The file stays, so it is part of the journal. Its complete lines are correct and an incomplete last line
            // is ignored.
            ++m_sequence;
        }
    }

    // Lists the completed archives in the "<root>/<abi prefix>/<abi>.zip" layout. Only these archives are managed;
    // other files, such as in-progress uploads ("<abi>.zip.<uuid>"), the sync directory or files of the user, are never
    // deleted.
    // Returns nullopt if the cache can't be listed completely, e.g. because of a network error.
    Optional<std::vector<Path>> FilesCacheManager::list_archives() const
    {
        std::vector<Path> archives;
        std::error_code ec;
        const auto parent_dirs = m_fs.get_directories_non_recursive(m_archives_root_dir, ec);
        if (ec)
        {
            Debug::println("Failed to list ", m_archives_root_dir, ": ", ec.message());
            return nullopt;
        }

        for (const auto& parent_dir : parent_dirs)
        {
            const auto prefix = parent_dir.filename();
            if (prefix.size() != 2 || !is_lower_hex(prefix))
            {
                continue;
            }

            auto files = m_fs.get_regular_files_non_recursive(parent_dir, ec);
            if (ec && !is_not_found_errc(ec))
            {
                Debug::println("Failed to list ", parent_dir, ": ", ec.message());
                return nullopt;
            }

            for (auto&& path : files)
            {
                const auto abi = path.stem();
                if (path.extension() == ".zip" && is_valid_package_abi(abi) && Strings::starts_with(abi, prefix))
                {
                    archives.push_back(std::move(path));
                }
            }
        }

        return archives;
    }

    // Gets the size and the time of an archive. Returns false if that fails, e.g. because the archive doesn't exist.
    bool FilesCacheManager::stat_archive(const Path& path, uint64_t& size, int64_t& time) const
    {
        std::error_code ec;
        size = m_fs.file_size(path, ec);
        if (ec)
        {
            return false;
        }

        time = m_settings.last_time(m_fs, path, ec);
        if (ec)
        {
            return false;
        }

        // Some file systems report times like 0 (1601 on Windows) or far in the future. Keep them in the range that
        // the journal accepts; otherwise other instances would ignore the entry and journal the archive again.
        time = (std::max)(time, unix_seconds_to_file_time(0));
        time = (std::min)(time, unix_seconds_to_file_time(MAX_JOURNAL_UNIX_SECONDS));
        return true;
    }

    // Records an archive that is in the cache but not in the journal. Must be called while holding the lock.
    void FilesCacheManager::track_if_untracked(std::string abi, const Path& path)
    {
        if (m_archives.find(abi) != m_archives.end())
        {
            return;
        }

        uint64_t size;
        int64_t time;
        if (!stat_archive(path, size, time))
        {
            return;
        }

        Debug::println("Found untracked archive ", path);
        m_pending_journal_lines += fmt::format("+{};{};{}\n", abi, size, file_time_to_unix_seconds(time));
        add_archive(std::move(abi), size, time);
    }

    bool FilesCacheManager::make_space_for(uint64_t file_size)
    {
        const auto size = static_cast<int64_t>(file_size);
        const int64_t oldest_date =
            (m_settings.max_age.count() ? m_fs.file_time_now() - to_file_time_duration(m_settings.max_age) : 0);

        // The archive must fit even into an empty cache; deleting archives can't help otherwise.
        bool can_fit = true;

        // Bytes the cache must shrink by, so that it stays below the maximum size after adding the archive
        int64_t size_to_free = 0;
        if (m_settings.max_size_in_bytes)
        {
            size_to_free = m_current_size + size - m_settings.max_size_in_bytes;
            can_fit = size <= m_settings.max_size_in_bytes;
        }

        // Bytes that must be freed on disk to keep the configured share of the disk available. The archive itself is
        // already on the disk at this point.
        int64_t disk_to_free = 0;
        if (m_settings.keep_available_percentage)
        {
            std::error_code ec;
            const auto space_info = m_fs.space(m_archives_root_dir, ec);
            if (ec)
            {
                Debug::println("Failed to get information about the used space: ", ec.message());
            }
            else
            {
                const auto min_available =
                    static_cast<int64_t>(space_info.capacity * m_settings.keep_available_percentage / 100);
                disk_to_free = min_available - static_cast<int64_t>(space_info.available);
                can_fit = can_fit && disk_to_free <= m_current_size;
            }
        }

        Debug::print(fmt::format("{:<25}{:>20}\n", "file_size", file_size));
        Debug::print(fmt::format("{:<25}{:>20}\n", "cache.current_size", m_current_size));
        Debug::print(fmt::format("{:<25}{:>20}\n", "size_to_free", size_to_free));
        Debug::print(fmt::format("{:<25}{:>20}\n", "disk_to_free", disk_to_free));

        // Archives that couldn't be deleted; they are queued again afterwards, so that each is tried only once
        std::vector<QueueEntry> not_deleted;
        while (!m_deletion_queue.empty() &&
               ((can_fit && (size_to_free > 0 || disk_to_free > 0)) || m_deletion_queue.top().time < oldest_date))
        {
            auto entry = m_deletion_queue.top();
            m_deletion_queue.pop();
            const auto it = m_archives.find(entry.abi);
            if (it == m_archives.end())
            {
                // outdated entry of an archive that is no longer in the cache
                continue;
            }

            const auto path = archive_path(entry.abi);
            std::error_code ec;
            const auto last_time = m_settings.last_time(m_fs, path, ec);
            if (!ec && last_time > entry.time)
            {
                // the archive was used in the meantime
                entry.time = last_time;
                it->second.time = last_time;
                m_deletion_queue.push(std::move(entry));
                continue;
            }

            const auto archive_size = static_cast<int64_t>(it->second.size);
            if (ec && is_not_found_errc(ec))
            {
                // The archive is already gone, e.g. it was deleted by hand. This doesn't free disk space.
                m_pending_journal_lines += fmt::format("-{}\n", entry.abi);
            }
            else
            {
                if (!ec)
                {
                    m_fs.remove(path, ec);
                }

                if (ec)
                {
                    // e.g. another instance is reading the archive on Windows, or the archive can't be accessed right
                    // now. It still takes up space, so keep counting it, delete the next oldest archive instead and try
                    // this one again next time.
                    Debug::println("Failed to delete ", path, " from the binary cache: ", ec.message());
                    not_deleted.push_back(std::move(entry));
                    continue;
                }

                disk_to_free -= archive_size;
                m_pending_journal_lines += fmt::format("-{}\n", entry.abi);
            }

            size_to_free -= archive_size;
            m_current_size -= archive_size;
            m_archives.erase(it);
        }

        for (auto& entry : not_deleted)
        {
            m_deletion_queue.push(std::move(entry));
        }

        return can_fit && size_to_free <= 0 && disk_to_free <= 0;
    }

    Path FilesCacheManager::generation_path(uint64_t generation) const
    {
        return m_sync_root_dir / fmt::format("{}", generation);
    }

    Path FilesCacheManager::journal_path(uint64_t generation, uint64_t sequence) const
    {
        return generation_path(generation) / fmt::format("{}", sequence);
    }

    Path FilesCacheManager::archive_path(StringView abi) const
    {
        return m_archives_root_dir / files_archive_subpath(abi.to_string());
    }

    void FilesCacheManager::add_archive(std::string abi, uint64_t size, int64_t time)
    {
        // An archive can be added more than once, e.g. if it was replaced; account for it only once.
        const auto it = m_archives.find(abi);
        const int64_t old_size = it == m_archives.end() ? 0 : static_cast<int64_t>(it->second.size);
        // Both summands are at most MAX_TRACKED_SIZE, so the sum doesn't overflow
        if (size > static_cast<uint64_t>(MAX_TRACKED_SIZE) ||
            m_current_size - old_size + static_cast<int64_t>(size) > MAX_TRACKED_SIZE)
        {
            // Only a corrupt journal can list that many bytes
            Debug::println(fmt::format("Ignoring archive {} of size {}", abi, size));
            return;
        }

        auto& info = m_archives.emplace(abi, ArchiveInfo{0, time}).first->second;
        m_current_size += static_cast<int64_t>(size) - old_size;
        info.size = size;
        info.time = std::max(info.time, time);
        m_deletion_queue.push(QueueEntry{std::move(abi), time});
    }

    void FilesCacheManager::remove_archive(const std::string& abi)
    {
        const auto it = m_archives.find(abi);
        if (it != m_archives.end())
        {
            m_current_size -= static_cast<int64_t>(it->second.size);
            m_archives.erase(it);
        }
    }
}
