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
    // How long to wait for the cache-wide lock
    constexpr std::chrono::seconds LOCK_TIMEOUT{60};

    bool is_lower_hex(StringView text) noexcept
    {
        return std::all_of(text.begin(), text.end(), ParserBase::is_hex_digit_lower);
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

    FilesCacheSettings create_default_settings_file(DiagnosticContext& context,
                                                    const Filesystem& fs,
                                                    const Path& settings_path)
    {
        FilesCacheSettings settings;
        settings.delete_policy = FilesCacheSettings::DeletePolicy::OldestModificationDate;
        fs.create_directories(settings_path.parent_path(), IgnoreErrors{});

        // Write the settings to a temporary file first and rename it into place, so that concurrent instances never
        // read a partially written settings file.
        const Path temp_path = fmt::format("{}.{}.tmp", settings_path.native(), generate_random_UUID());
        if (!write_settings_file(context, fs, temp_path, settings))
        {
            return settings;
        }

        if (is_access_time_updated(fs, temp_path))
        {
            settings.delete_policy = FilesCacheSettings::DeletePolicy::OldestAccessDate;
            if (!write_settings_file(context, fs, temp_path, settings))
            {
                fs.remove(temp_path, IgnoreErrors{});
                return settings;
            }
        }

        std::error_code ec;
        fs.rename(temp_path, settings_path, ec);
        if (ec)
        {
            // Probably another instance created the settings file concurrently, which is fine.
            Debug::println("Failed to rename ", temp_path, " to ", settings_path, ": ", ec.message());
            fs.remove(temp_path, IgnoreErrors{});
        }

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
        if (settings.keep_available_percentage)
        {
            obj.insert(JsonIdKeepAvailableInPercentage, Json::Value::number(settings.keep_available_percentage));
        }
        return obj;
    }

    FilesCacheManager::FilesCacheManager(DiagnosticContext& context,
                                         const Filesystem& fs,
                                         const Path& archives_root_dir)
        : m_fs(fs)
        , m_archives_root_dir(archives_root_dir)
        , m_sync_root_dir(archives_root_dir / FileSync)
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
        if (m_settings.deletion_enabled())
        {
            catch_up_without_lock();
            lock = take_lock(context);
        }

        if (!lock || !sync_with_journal())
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

        FilesCacheStoreResult result;
        if (m_fs.exists(archive_path, IgnoreErrors{}))
        {
            // Archives with the same abi are equivalent, so keep the existing one instead of deleting other archives
            // to make space for a replacement.
            m_fs.remove(staged_path, IgnoreErrors{});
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
        const auto deadline = std::chrono::steady_clock::now() + LOCK_TIMEOUT;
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
            auto message = msg::format(msgFileCacheLockFailed, msg::path = lock_path);
            if (!lock_context.lines.empty())
            {
                message.append_raw('\n').append_raw(lock_context.to_string());
            }
            context.report(DiagnosticLine{DiagKind::Warning, std::move(message)});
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
                    enter_generation(*next_generation.get());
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
        if (m_generation == 0 && !find_current_generation())
        {
            // There is no journal yet
            return start_new_generation(true);
        }

        // How often to retry reading a journal file that exists according to the server but not according to the
        // client's cache; such cache entries expire after about a second.
        int stale_cache_retries = 40;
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

            // Reserve the next journal file. The exclusive creation is checked by the server, so if it succeeds, all
            // journal files were read.
            m_reserved_journal_file = WriteFilePointer(path, Append::NO, Overwrite::NO, ec);
            if (!ec)
            {
                break;
            }

            if (ec == std::errc::file_exists && stale_cache_retries-- > 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }

            if (ec == std::errc::no_such_file_or_directory)
            {
                // The generation was deleted because this instance didn't read the journal for a long time
                m_generation = 0;
                if (!find_current_generation())
                {
                    return start_new_generation(true);
                }
                continue;
            }

            Debug::println("Failed to create ", path, ": ", ec.message());
            return false;
        }

        if (m_sequence >= MAX_JOURNAL_FILES_PER_GENERATION)
        {
            // Point the old generation to the new one with the reserved journal file
            const auto old_generation = m_generation;
            auto reserved = std::move(m_reserved_journal_file);
            if (!start_new_generation(false))
            {
                reserved.close();
                m_fs.remove(reserved.path(), IgnoreErrors{});
                return false;
            }

            const auto line = fmt::format(">{}\n", m_generation);
            reserved.write(line.data(), 1, line.size());
            reserved.close();

            // Instances that are behind follow the journal from the previous generation; older ones are deleted
            for (const auto& dir : m_fs.get_directories_non_recursive(m_sync_root_dir, IgnoreErrors{}))
            {
                auto generation = Strings::strto<uint64_t>(dir.filename());
                if (generation && *generation.get() < old_generation)
                {
                    m_fs.remove_all(dir, IgnoreErrors{});
                }
            }
        }

        return true;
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

    void FilesCacheManager::enter_generation(uint64_t generation)
    {
        // The first journal file of a generation lists all archives
        m_archives.clear();
        m_deletion_queue = {};
        m_current_size = 0;
        m_generation = generation;
        m_sequence = 0;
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
            if (size && seconds)
            {
                add_archive(fields[0], *size.get(), unix_seconds_to_file_time(*seconds.get()));
            }
        }
        else if (line[0] == '-' && fields.size() == 1 && is_valid_package_abi(fields[0]))
        {
            remove_archive(fields[0]);
        }
    }

    // Starts a new journal generation whose first file lists all archives, either found by scanning the cache or from
    // the current state, and reserves its second journal file.
    bool FilesCacheManager::start_new_generation(bool scan_cache)
    {
        uint64_t generation = m_generation;
        std::error_code ec;
        do
        {
            ++generation;
            if (m_fs.create_directory(generation_path(generation), ec))
            {
                break;
            }
            // false without an error means the directory exists, e.g. because an instance crashed while starting it
        } while (!ec);

        if (ec)
        {
            Debug::println("Failed to create ", generation_path(generation), ": ", ec.message());
            return false;
        }

        std::string content;
        if (!scan_cache)
        {
            m_generation = generation;
            for (const auto& archive : m_archives)
            {
                fmt::format_to(std::back_inserter(content),
                               "+{};{};{}\n",
                               archive.first,
                               archive.second.size,
                               file_time_to_unix_seconds(archive.second.time));
            }
        }
        else
        {
            enter_generation(generation);
            // Only completed archives in the "<root>/<abi prefix>/<abi>.zip" layout are managed. Other files, such as
            // in-progress uploads ("<abi>.zip.<pid>"), the sync directory or files of the user, are never deleted.
            for (const auto& parent_dir : m_fs.get_directories_non_recursive(m_archives_root_dir, IgnoreErrors{}))
            {
                const auto prefix = parent_dir.filename();
                if (prefix.size() != 2 || !is_lower_hex(prefix))
                {
                    continue;
                }

                for (const auto& path : m_fs.get_regular_files_non_recursive(parent_dir, IgnoreErrors{}))
                {
                    const auto abi = path.stem();
                    if (path.extension() != ".zip" || !is_valid_package_abi(abi) || !Strings::starts_with(abi, prefix))
                    {
                        continue;
                    }

                    const auto size = m_fs.file_size(path, ec);
                    if (ec)
                    {
                        continue;
                    }
                    const auto time = m_settings.last_time(m_fs, path, ec);
                    if (ec)
                    {
                        continue;
                    }

                    add_archive(abi.to_string(), size, time);
                    fmt::format_to(
                        std::back_inserter(content), "+{};{};{}\n", abi, size, file_time_to_unix_seconds(time));
                }
            }
        }

        WriteFilePointer first_file(journal_path(generation, 1), Append::NO, Overwrite::NO, ec);
        if (ec)
        {
            Debug::println("Failed to create ", journal_path(generation, 1), ": ", ec.message());
            return false;
        }
        first_file.write(content.data(), 1, content.size());
        first_file.close();
        m_sequence = 1;

        m_reserved_journal_file = WriteFilePointer(journal_path(generation, 2), Append::NO, Overwrite::NO, ec);
        if (ec)
        {
            Debug::println("Failed to create ", journal_path(generation, 2), ": ", ec.message());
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

        if (m_pending_journal_lines.empty())
        {
            // Nobody has seen the reserved file, so its sequence number can be used again
            const auto path = m_reserved_journal_file.path();
            m_reserved_journal_file.close();
            m_fs.remove(path, IgnoreErrors{});
            return;
        }

        m_reserved_journal_file.write(m_pending_journal_lines.data(), 1, m_pending_journal_lines.size());
        m_reserved_journal_file.close();
        m_pending_journal_lines.clear();
        ++m_sequence;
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
            if (ec)
            {
                // The archive is already gone, e.g. it was deleted by hand. This doesn't free disk space.
                m_pending_journal_lines += fmt::format("-{}\n", entry.abi);
            }
            else
            {
                m_fs.remove(path, ec);
                if (ec)
                {
                    // Stop tracking the archive anyway, so that an archive which can't be deleted doesn't cause all
                    // other archives to be deleted.
                    Debug::println("Failed to delete ", path, " from the binary cache: ", ec.message());
                }
                else
                {
                    disk_to_free -= archive_size;
                    m_pending_journal_lines += fmt::format("-{}\n", entry.abi);
                }
            }

            size_to_free -= archive_size;
            m_current_size -= archive_size;
            m_archives.erase(it);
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
        auto& info = m_archives.emplace(abi, ArchiveInfo{0, time}).first->second;
        m_current_size += static_cast<int64_t>(size) - static_cast<int64_t>(info.size);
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
