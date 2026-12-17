#include <vcpkg/base/api-stable-format.h>
#include <vcpkg/base/checks.h>
#include <vcpkg/base/chrono.h>
#include <vcpkg/base/contractual-constants.h>
#include <vcpkg/base/diagnostics.h>
#include <vcpkg/base/downloads.h>
#include <vcpkg/base/files.h>
#include <vcpkg/base/json.h>
#include <vcpkg/base/jsonreader.h>
#include <vcpkg/base/lazy.h>
#include <vcpkg/base/message_sinks.h>
#include <vcpkg/base/messages.h>
#include <vcpkg/base/parallel-algorithms.h>
#include <vcpkg/base/parse.h>
#include <vcpkg/base/strings.h>
#include <vcpkg/base/system.debug.h>
#include <vcpkg/base/system.h>
#include <vcpkg/base/system.process.h>
#include <vcpkg/base/util.h>
#include <vcpkg/base/uuid.h>
#include <vcpkg/base/xmlserializer.h>

#include <vcpkg/archives.h>
#include <vcpkg/binarycaching.h>
#include <vcpkg/binarycaching.private.h>
#include <vcpkg/dependencies.h>
#include <vcpkg/documentation.h>
#include <vcpkg/metrics.h>
#include <vcpkg/tools.h>
#include <vcpkg/vcpkgcmdarguments.h>
#include <vcpkg/vcpkgpaths.h>

#include <iterator>
#include <memory>
#include <numeric>
#include <queue>
#include <utility>

using namespace vcpkg;

namespace
{
    // The length of an ABI in the binary cache
    static constexpr size_t ABI_LENGTH = 64;
    static constexpr size_t OBJECT_STORAGE_DOWNLOAD_CONCURRENCY = 8;

    struct ConfigSegmentsParser : ParserBase
    {
        using ParserBase::ParserBase;

        void parse_segments(std::vector<std::pair<SourceLoc, std::string>>& out_segments);
        std::vector<std::vector<std::pair<SourceLoc, std::string>>> parse_all_segments();

        template<class T>
        void handle_readwrite(std::vector<T>& read,
                              std::vector<T>& write,
                              T&& t,
                              const std::vector<std::pair<SourceLoc, std::string>>& segments,
                              size_t segment_idx)
        {
            if (segment_idx >= segments.size())
            {
                read.push_back(std::move(t));
                return;
            }

            auto& mode = segments[segment_idx].second;

            if (mode == "read")
            {
                read.push_back(std::move(t));
            }
            else if (mode == "write")
            {
                write.push_back(std::move(t));
            }
            else if (mode == "readwrite")
            {
                read.push_back(t);
                write.push_back(std::move(t));
            }
            else
            {
                return add_error(msg::format(msgExpectedReadWriteReadWrite), segments[segment_idx].first);
            }
        }

        void handle_readwrite(bool& read,
                              bool& write,
                              const std::vector<std::pair<SourceLoc, std::string>>& segments,
                              size_t segment_idx)
        {
            if (segment_idx >= segments.size())
            {
                read = true;
                return;
            }

            auto& mode = segments[segment_idx].second;

            if (mode == "read")
            {
                read = true;
            }
            else if (mode == "write")
            {
                write = true;
            }
            else if (mode == "readwrite")
            {
                read = true;
                write = true;
            }
            else
            {
                return add_error(msg::format(msgExpectedReadWriteReadWrite), segments[segment_idx].first);
            }
        }
    };

    void ConfigSegmentsParser::parse_segments(std::vector<std::pair<SourceLoc, std::string>>& segments)
    {
        for (;;)
        {
            SourceLoc loc = cur_loc();
            std::string segment;
            for (;;)
            {
                auto n = match_until([](char32_t ch) { return ch == ',' || ch == '`' || ch == ';'; });
                Strings::append(segment, n);
                auto ch = cur();
                if (ch == Unicode::end_of_file || ch == ',' || ch == ';')
                {
                    break;
                }

                if (ch == '`')
                {
                    ch = next();
                    if (ch == Unicode::end_of_file)
                    {
                        return add_error(msg::format(msgUnexpectedEOFAfterBacktick));
                    }
                    else if (!Unicode::utf8_append_code_point(segment, ch))
                    {
                        return add_error(msg::format(msgInvalidCodePoint)
                                             .append_raw(fmt::format("({:x})", static_cast<uint32_t>(ch))));
                    }

                    next();
                }
                else
                {
                    Checks::unreachable(VCPKG_LINE_INFO);
                }
            }
            segments.emplace_back(loc, std::move(segment));

            auto ch = cur();
            if (ch == Unicode::end_of_file || ch == ';')
            {
                break;
            }

            if (ch == ',')
            {
                next();
                continue;
            }

            Checks::unreachable(VCPKG_LINE_INFO);
        }
    }

    std::vector<std::vector<std::pair<SourceLoc, std::string>>> ConfigSegmentsParser::parse_all_segments()
    {
        std::vector<std::vector<std::pair<SourceLoc, std::string>>> ret;
        while (!at_eof())
        {
            std::vector<std::pair<SourceLoc, std::string>> segments;
            parse_segments(segments);

            if (messages().any_errors())
            {
                return {};
            }

            // Skip empty sources like ';;'
            if (segments.size() > 1 || (segments.size() == 1 && !segments[0].second.empty()))
            {
                ret.push_back(std::move(segments));
            }

            if (cur() == ';')
            {
                next();
            }
        }
        return ret;
    }

    FeedReference make_feedref(const PackageSpec& spec, const Version& version, StringView abi_tag, StringView prefix)
    {
        return {Strings::concat(prefix, spec.dir()), format_version_for_feedref(version.text, abi_tag)};
    }
    FeedReference make_feedref(const BinaryPackageReadInfo& info, StringView prefix)
    {
        return make_feedref(info.spec, info.version, info.package_abi, prefix);
    }

    bool clean_prepare_dir(DiagnosticContext& context, const Filesystem& fs, const Path& dir)
    {
        if (fs.remove_all(context, dir) && fs.create_directories(context, dir))
        {
            return true;
        }

        context.report(DiagnosticLine{DiagKind::Note, dir, msg::format(msgWhileClearingThis)});
        return false;
    }

    struct BinaryCacheUploadDiagnosticContext final : DiagnosticContext
    {
        explicit BinaryCacheUploadDiagnosticContext(DiagnosticContext& inner_context) : inner_context(inner_context) { }

        void report(const DiagnosticLine& line) override
        {
            switch (line.kind())
            {
                case DiagKind::Error:
                case DiagKind::Warning: inner_context.report(line.with_pre_note(msgBinaryCacheSubmissionFailed)); break;
                case DiagKind::None:
                case DiagKind::Message:
                case DiagKind::Note: inner_context.report(line); break;
                default: Checks::unreachable(VCPKG_LINE_INFO);
            }
        }
        void report(DiagnosticLine&& line) override
        {
            switch (line.kind())
            {
                case DiagKind::Error:
                case DiagKind::Warning:
                    inner_context.report(std::move(line).with_pre_note(msgBinaryCacheSubmissionFailed));
                    break;
                case DiagKind::None:
                case DiagKind::Message:
                case DiagKind::Note: inner_context.report(std::move(line)); break;
                default: Checks::unreachable(VCPKG_LINE_INFO);
            }
        }

        void statusln(const LocalizedString& message) override { inner_context.statusln(message); }
        void statusln(LocalizedString&& message) override { inner_context.statusln(std::move(message)); }
        void statusln(const MessageLine& message) override { inner_context.statusln(message); }
        void statusln(MessageLine&& message) override { inner_context.statusln(std::move(message)); }

        DiagnosticContext& inner_context;
    };

#ifdef _WIN32
    bool directory_last_write_time(DiagnosticContext& context, const Filesystem& fs, const Path& dir)
    {
        auto now = fs.file_time_now();
        auto maybe_paths = fs.try_get_files_recursive(context, dir);
        if (auto paths = maybe_paths.get())
        {
            bool all_success = true;
            for (auto&& path : *paths)
            {
                if (!fs.last_write_time(context, path, now))
                {
                    all_success = false;
                }
            }

            if (all_success)
            {
                return true;
            }
        }

        return false;
    }
#endif // ^^^ _WIN32

    Path make_temp_archive_path(const Path& buildtrees, const PackageSpec& spec, const std::string& abi)
    {
        return buildtrees / fmt::format("{}_{}.zip", spec.name(), abi);
    }

    Path files_archive_parent_path(const std::string& abi) { return Path(abi.substr(0, 2)); }
    Path files_archive_subpath(const std::string& abi) { return files_archive_parent_path(abi) / (abi + ".zip"); }

    struct FolderSettings
    {
        int64_t max_size_in_bytes = 0;
        double keep_available_percentage = 4;
        std::chrono::nanoseconds max_age{};
        enum class DeletePolicy
        {
            None,
            OldestAccessDate,
            OldestModificationDate,
        };
        DeletePolicy delete_policy = DeletePolicy::None;

        bool deletion_enabled() const noexcept { return delete_policy != DeletePolicy::None; }

        // Must only be called if deletion_enabled()
        int64_t last_time(const Filesystem& fs, const Path& path, std::error_code& ec) const
        {
            switch (delete_policy)
            {
                case DeletePolicy::OldestAccessDate: return fs.last_access_time(path, ec);
                case DeletePolicy::OldestModificationDate: return fs.last_write_time(path, ec);
                case DeletePolicy::None:
                default: Checks::unreachable(VCPKG_LINE_INFO);
            }
        }
    };

    static StringView to_string(FolderSettings::DeletePolicy policy)
    {
        switch (policy)
        {
            case FolderSettings::DeletePolicy::None: return "None";
            case FolderSettings::DeletePolicy::OldestAccessDate: return "OldestAccessDate";
            case FolderSettings::DeletePolicy::OldestModificationDate: return "OldestModificationDate";
        }
        Checks::unreachable(VCPKG_LINE_INFO);
    }

    struct DeletePolicyDeserializer final : Json::IDeserializer<FolderSettings::DeletePolicy>
    {
        LocalizedString type_name() const override { return LocalizedString::from_raw("DeletePolicy"); }
        Optional<FolderSettings::DeletePolicy> visit_string(Json::Reader& r, StringView value) const override
        {
            if (value == "None")
            {
                return FolderSettings::DeletePolicy::None;
            }
            else if (value == "OldestAccessDate")
            {
                return FolderSettings::DeletePolicy::OldestAccessDate;
            }
            else if (value == "OldestModificationDate")
            {
                return FolderSettings::DeletePolicy::OldestModificationDate;
            }
            r.add_generic_error(type_name(), msg::format(msgFileCacheSettingsUnknownDeletePolicy, msg::value = value));
            return nullopt;
        }
    };

    struct FolderSettingsDeserializer : Json::IDeserializer<FolderSettings>
    {
        LocalizedString type_name() const override { return LocalizedString::from_raw("FolderSettings"); }

        constexpr static StringLiteral MAX_SIZE_GB = "max-size-in-gb";
        constexpr static StringLiteral MAX_AGE_DAYS = "max-age-in-days";
        constexpr static StringLiteral KEEP_AVAILABLE_PERCENTAGE = "keep-available-in-percentage";
        constexpr static StringLiteral DELETE_POLICY = "delete-policy";

        Optional<FolderSettings> visit_object(Json::Reader& reader, const Json::Object& obj) const override
        {
            FolderSettings folder_settings;
            double gb = 0;
            reader.optional_object_field(obj, MAX_SIZE_GB, gb, Json::NonNegativeNumberDeserializer::instance);
            folder_settings.max_size_in_bytes = static_cast<int64_t>(gb * std::giga::num);
            DeletePolicyDeserializer instance;
            reader.required_object_field(
                LocalizedString::from_raw(DELETE_POLICY), obj, DELETE_POLICY, folder_settings.delete_policy, instance);
            reader.optional_object_field(obj,
                                         KEEP_AVAILABLE_PERCENTAGE,
                                         folder_settings.keep_available_percentage,
                                         Json::NonNegativeNumberDeserializer::instance);
            double days = 0;
            reader.optional_object_field(obj, MAX_AGE_DAYS, days, Json::NonNegativeNumberDeserializer::instance);
            using namespace std::chrono;
            folder_settings.max_age = duration_cast<nanoseconds>(days * duration<double, hours::period>(24));
            static constexpr std::array<StringView, 4> valid_fields = {
                MAX_SIZE_GB, MAX_AGE_DAYS, KEEP_AVAILABLE_PERCENTAGE, DELETE_POLICY};
            for (const auto& key_value : obj)
            {
                if (!Strings::starts_with(key_value.first, "$") &&
                    !Util::Vectors::contains(valid_fields, key_value.first))
                {
                    reader.add_warning(LocalizedString::from_raw(key_value.first), "unknown field");
                }
            }
            if (folder_settings.deletion_enabled() && folder_settings.max_age.count() == 0 &&
                folder_settings.keep_available_percentage == 0 && folder_settings.max_size_in_bytes == 0)
            {
                reader.add_warning(LocalizedString::from_raw(DELETE_POLICY), msg::format(msgFileCacheSettingsNoLimit));
                folder_settings.delete_policy = FolderSettings::DeletePolicy::None;
            }

            return folder_settings;
        }

        static Json::Object serialize(const FolderSettings& folder_settings)
        {
            Json::Object obj;
            if (folder_settings.max_size_in_bytes)
            {
                obj.insert(MAX_SIZE_GB,
                           Json::Value::number(folder_settings.max_size_in_bytes / double(std::giga::num)));
            }
            obj.insert(DELETE_POLICY, to_string(folder_settings.delete_policy));
            if (folder_settings.max_age.count())
            {
                using namespace std::chrono;
                double days = duration_cast<duration<double, hours::period>>(folder_settings.max_age).count();
                obj.insert(MAX_AGE_DAYS, Json::Value::number(days));
            }
            if (folder_settings.keep_available_percentage)
            {
                obj.insert(KEEP_AVAILABLE_PERCENTAGE, Json::Value::number(folder_settings.keep_available_percentage));
            }
            return obj;
        }
    };

    /**
     * 0. Every instance has a unique "sync" file in "<root>/sync/<random_uuid>".
     * 1. Append a line to sync file of the format "<name_of_new_object>;<file_size>\n"
     * 2. Read the new entries from other sync files
     * 3. Check if files must be deleted to respect the limits
     */
    struct FilesCacheManager
    {
    private:
        struct FileData
        {
            Path path;
            uint64_t file_size;
            int64_t time;
            bool operator>(const FileData& other) const noexcept { return time > other.time; }
        };

        const Filesystem& fs;
        Path archives_root_dir;
        Path settings_path;
        FolderSettings folder_settings;
        std::priority_queue<FileData, std::vector<FileData>, std::greater<FileData>> file_data;
        int64_t current_size = 0;
        Path sync_root_dir;
        WriteFilePointer own_sync_file;
        std::map<std::string, uint64_t> other_sync_files; // Mapping from id to bytes read

    public:
        FilesCacheManager(const Filesystem& fs, const Path& archives_root_dir, MessageSink& msg_sink)
            : fs(fs)
            , archives_root_dir(archives_root_dir)
            , settings_path(archives_root_dir / "settings.json")
            , folder_settings(get_folder_settings(fs, settings_path, msg_sink).value_or({}))
            , sync_root_dir(archives_root_dir / "sync")
        {
            if (!folder_settings.deletion_enabled())
            {
                return;
            }

            std::error_code ec;
            fs.create_directories(sync_root_dir, ec);
            if (!ec)
            {
                own_sync_file = create_own_sync_file(ec);
            }

            if (ec)
            {
                msg_sink.println(Color::warning,
                                 msg::format(msgFileCacheSyncFileCreationFailed,
                                             msg::path = sync_root_dir,
                                             msg::error_msg = ec.message()));
                folder_settings.delete_policy = FolderSettings::DeletePolicy::None;
                return;
            }

            // Read the file sizes from the sync files so that we don't have to ask the file system.
            // The sync files contain the package abi, which is the stem of the archive file name.
            std::unordered_map<std::string, uint64_t> file_sizes;
            get_sync_updates([&](StringView id, uint64_t size) { file_sizes.emplace(id.to_string(), size); }, true);
            // Check which files are already in the cache:
            for (auto& path : fs.get_regular_files_recursive(archives_root_dir, IgnoreErrors{}))
            {
                if (path.filename() == ".DS_Store" || path == settings_path)
                {
                    continue;
                }
                if (path.parent_path() == sync_root_dir)
                {
                    continue;
                }
                auto time = folder_settings.last_time(fs, path, IgnoreErrors{});
                const auto size = ([&]() {
                    if (auto iter = file_sizes.find(path.stem().to_string()); iter != file_sizes.end())
                    {
                        return iter->second;
                    }
                    return fs.file_size(path, IgnoreErrors{});
                })();
                file_data.push(FileData{path, size, time});
                current_size += static_cast<int64_t>(size);
            }
        }

        void make_space_for(StringView package_abi, uint64_t file_size)
        {
            if (!folder_settings.deletion_enabled())
            {
                return;
            }

            // 1. Append intend to own sync file
            auto line = fmt::format("{};{}\n", package_abi, file_size);
            own_sync_file.write(line.data(), 1, line.size());
            own_sync_file.flush();

            // 2. Read changes from other instances
            get_sync_updates([&](StringView id, uint64_t size) {
                const auto archive_path = archives_root_dir / files_archive_subpath(id.to_string());
                auto last_time = folder_settings.last_time(fs, archive_path, IgnoreErrors{});
                file_data.push(FileData{archive_path, size, last_time});
                current_size += static_cast<int64_t>(size);
            });

            // 3. Determine the maximum size of the cache
            // Sizes are signed because max_size_in_bytes becomes negative if more space must be freed than the cache
            // currently occupies.
            const int64_t oldest_date =
                (folder_settings.max_age.count() ? fs.file_time_now() - to_file_time_duration(folder_settings.max_age)
                                                 : 0);
            int64_t max_size_in_bytes = (folder_settings.max_size_in_bytes ? folder_settings.max_size_in_bytes
                                                                           : std::numeric_limits<int64_t>::max());

            Debug::print(fmt::format("{:<25}{:>20}\n", "max_size_in_bytes", max_size_in_bytes));
            Debug::print(fmt::format("{:<25}{:>20}\n", "file_size", file_size));
            Debug::print(fmt::format("{:<25}{:>20}\n", "cache.current_size", current_size));

            if (folder_settings.keep_available_percentage)
            {
                std::error_code ec;
                auto space_info = fs.space(archives_root_dir, ec);
                if (ec)
                {
                    Debug::println("Failed to get information about the used space:", ec.message());
                }
                else
                {
                    const auto min_avai =
                        static_cast<uint64_t>(space_info.capacity * folder_settings.keep_available_percentage / 100);
                    const auto must_free =
                        (space_info.available > min_avai ? -static_cast<int64_t>(space_info.available - min_avai)
                                                         : static_cast<int64_t>(min_avai - space_info.available));
                    Debug::print(fmt::format("{:<25}{:>20}\n", "space_info.available", space_info.available));
                    Debug::print(fmt::format("{:<25}{:>20}\n", "min_avai", min_avai));
                    Debug::print(fmt::format("{:<25}{:>20}\n", "must_free", must_free));
                    const auto max_size = current_size - must_free;
                    max_size_in_bytes = std::min(max_size, max_size_in_bytes);
                }
            }
            max_size_in_bytes -= static_cast<int64_t>(file_size);
            Debug::print(fmt::format("{:<25}{:>20}\n", "max_cache_size", max_size_in_bytes));

            // 4. Delete files until the constraints are fulfilled
            while (!file_data.empty() && (current_size > max_size_in_bytes || file_data.top().time < oldest_date))
            {
                auto entry = file_data.top();
                file_data.pop();
                // check if the file was not used in the meantime
                auto last_time = folder_settings.last_time(fs, entry.path, IgnoreErrors{});
                if (last_time > entry.time)
                {
                    // add file back to the queue with new time
                    entry.time = last_time;
                    file_data.push(std::move(entry));
                    continue;
                }
                std::error_code ec;
                fs.remove(entry.path, ec);
                if (!ec)
                {
                    current_size -= static_cast<int64_t>(entry.file_size);
                }
            }
        }

        void file_added_to_cache(const Path& file_path, uint64_t file_size)
        {
            if (!folder_settings.deletion_enabled())
            {
                return;
            }

            auto last_time = folder_settings.last_time(fs, file_path, IgnoreErrors{});
            file_data.push(FileData{file_path, file_size, last_time});
            current_size += static_cast<int64_t>(file_size);
        }

    private:
        static Optional<FolderSettings> get_folder_settings(const Filesystem& fs,
                                                            const Path& settings_path,
                                                            MessageSink& msg_sink)
        {
            Optional<FolderSettings> maybe_settings;
            if (fs.exists(settings_path, IgnoreErrors{}))
            {
                std::error_code ec;
                auto obj = Json::parse_file(fs, settings_path, ec);
                if (ec)
                {
                    msg_sink.println(
                        Color::error, msgFailedToReadFile, msg::path = settings_path, msg::error_msg = ec.message());
                }
                else if (!obj.has_value())
                {
                    msg_sink.println(Color::error,
                                     msg::format(msgFailedToParseJson, msg::path = settings_path)
                                         .append_raw('\n')
                                         .append_raw(obj.error().to_string()));
                }
                else
                {
                    FolderSettingsDeserializer instance;
                    Json::Reader reader(settings_path);
                    maybe_settings = instance.visit(reader, obj.get()->value);
                    if (!reader.messages().good() && !reader.messages().lines().empty())
                    {
                        auto warning_message = msg::format(msgParserWarnings, msg::path = settings_path);
                        warning_message.append_raw('\n').append(reader.messages().join());
                        msg_sink.println(Color::warning, warning_message);
                    }
                    if (maybe_settings.has_value())
                    {
                        Debug::println("Read settings file ", settings_path);
                    }
                    else
                    {
                        auto error_msg = msg::format(msgFailedToParseFileCacheSettings, msg::path = settings_path);
                        msg_sink.println(Color::error, error_msg.append_raw('\n').append_raw(reader.messages().join()));
                    }
                }
            }
            else
            {
                maybe_settings.emplace();
                maybe_settings.get()->delete_policy = FolderSettings::DeletePolicy::OldestModificationDate;
                const auto write_settings_file = [&]() {
                    auto obj = FolderSettingsDeserializer::serialize(*maybe_settings.get());
                    obj.insert("$schema",
                               "https://raw.githubusercontent.com/microsoft/vcpkg-tool/main/docs/"
                               "file-cache-settings.schema.json");
                    obj.sort_keys();
                    std::error_code ec;
                    fs.create_directories(settings_path.parent_path(), IgnoreErrors{});
                    fs.write_contents(settings_path, Json::stringify(obj), ec);
                    if (ec)
                    {
                        msg_sink.println(Color::error,
                                         msg::format(msgFailedToWriteFile,
                                                     msg::path = settings_path,
                                                     msg::error_msg = ec.message()));
                    }
                    return ec;
                };
                if (!write_settings_file())
                {
                    // Check if the filesystem updates the "last access time" field.
                    using namespace std::chrono;
                    const auto old_access_time = fs.file_time_now() - to_file_time_duration(30 * 24h);
                    std::error_code ec;
                    fs.last_access_time(settings_path, old_access_time, ec);
                    if (!ec)
                    {
                        (void)fs.read_contents(settings_path, ec);
                    }
                    if (!ec)
                    {
                        const auto new_access_time = fs.last_access_time(settings_path, ec);
                        if (!ec && new_access_time > old_access_time)
                        {
                            maybe_settings.get()->delete_policy = FolderSettings::DeletePolicy::OldestAccessDate;
                            write_settings_file();
                        }
                    }
                }
            }
            return maybe_settings;
        }

        WriteFilePointer create_own_sync_file(std::error_code& ec) const
        {
            // A collision of random UUIDs is practically impossible, but retry a few times to be safe.
            for (int attempt = 0; attempt < 5; ++attempt)
            {
                WriteFilePointer wp(sync_root_dir / generate_random_UUID(), Append::NO, Overwrite::NO, ec);
                if (!ec)
                {
                    return wp;
                }
                if (ec != std::errc::file_exists)
                {
                    break;
                }
            }
            return {};
        }

        // Calls func(StringView package_abi, uint64_t file_size) for every entry that was added to the sync files of
        // other instances since the last call.
        template<typename F>
        void get_sync_updates(F&& func, bool delete_old = false)
        {
            // read all the sync files from the other instances
            for (const auto& file : fs.get_files_non_recursive(sync_root_dir, IgnoreErrors{}))
            {
                if (file == own_sync_file.path() || file.filename() == ".DS_Store") continue;
                // Other instances may remove sync files at any time, so all errors here are treated as
                // "file is gone" and the file is skipped.
                std::error_code ec;
                if (delete_old)
                {
                    using namespace std::chrono;
                    const auto last_write_time = fs.last_write_time(file, ec);
                    if (ec)
                    {
                        continue;
                    }
                    if (fs.file_time_now() - last_write_time > to_file_time_duration(24h))
                    {
                        fs.remove(file, IgnoreErrors{});
                        continue;
                    }
                }
                const auto new_size = fs.file_size(file, ec);
                if (ec)
                {
                    continue;
                }
                auto& cur_size = other_sync_files[file.filename().to_string()];
                if (new_size <= cur_size)
                {
                    continue;
                }

                // Read the new file content since the last read
                auto file_handle = fs.open_for_read(file, ec);
                if (ec || !file_handle.try_seek_to(static_cast<long long>(cur_size)).has_value())
                {
                    continue;
                }
                auto file_content = file_handle.read_to_end(ec);
                if (ec)
                {
                    continue;
                }
                ParserBase parser(file_content, file, {0, 0});
                while (!parser.at_eof())
                {
                    auto start = parser.it().pointer_to_current();
                    // lines have the format "<package_abi>;file_size\n"
                    auto id = parser.match_until([](auto c) { return c == ';'; });
                    if (parser.require_character(';'))
                    {
                        break;
                    }
                    auto size = parser.match_until([](auto c) { return c == '\n'; });
                    if (parser.require_character('\n'))
                    {
                        break;
                    }
                    auto end = parser.it().pointer_to_current();
                    cur_size += (end - start);
                    if (auto size_as_int = Strings::strto<uint64_t>(size))
                    {
                        func(id, *size_as_int.get());
                    }
                }
            }
        }
    };

    struct FilesWriteBinaryProvider : IWriteBinaryProvider
    {
        mutable std::vector<FilesCacheManager> file_cache_manager;

        FilesWriteBinaryProvider(std::vector<Path>&& dirs) : m_dirs(std::move(dirs)) { }

        size_t push_success(DiagnosticContext& context,
                            const Filesystem& fs,
                            const BinaryPackageWriteInfo& request) override
        {
            const auto& zip_path = request.zip_path.value_or_exit(VCPKG_LINE_INFO);
            size_t index = 0;
            uint64_t file_size = fs.file_size(zip_path, IgnoreErrors{});
            size_t count_stored = 0;
            // Can't rename if zip_path should be coppied to multiple locations;
            // otherwise, the original file would be gone.
            const bool can_attempt_rename = m_dirs.size() == 1 && request.unique_write_provider;
            for (const auto& archives_root_dir : m_dirs)
            {
                if (index >= file_cache_manager.size())
                {
                    file_cache_manager.emplace_back(fs, archives_root_dir, stdout_sink);
                }
                auto& cache_manager = file_cache_manager[index];
                ++index;

                cache_manager.make_space_for(request.package_abi, file_size);

                const auto archive_parent_path = archives_root_dir / files_archive_parent_path(request.package_abi);
                fs.create_directories(archive_parent_path, IgnoreErrors{});
                const auto archive_path = archive_parent_path / (request.package_abi + ".zip");
                const auto archive_temp_path = Path(fmt::format("{}.{}", archive_path.native(), get_process_id()));
                std::error_code ec;
                // rename_or_delete returns false without an error if the archive already exists (e.g. another
                // instance stored it first). In that case the file is already accounted for, either by the initial scan
                // of the cache or by the sync file entry of the other instance, and must not be counted twice.
                bool stored_new_file = false;
                if (can_attempt_rename)
                {
                    stored_new_file = fs.rename_or_delete(zip_path, archive_path, ec);
                }

                if (!can_attempt_rename || (ec && ec == std::make_error_condition(std::errc::cross_device_link)))
                {
                    // either we need to make a copy or the rename failed because buildtrees and the binary
                    // cache write target are on different filesystems, copy to a sibling in that directory and rename
                    // into place
                    // First copy to temporary location to avoid race between different vcpkg instances trying to upload
                    // the same archive, e.g. if 2 machines try to upload to a shared binary cache.
                    fs.copy_file(zip_path, archive_temp_path, CopyOptions::overwrite_existing, ec);
                    if (!ec)
                    {
                        stored_new_file = fs.rename_or_delete(archive_temp_path, archive_path, ec);
                    }
                }

                if (ec)
                {
                    context.report(DiagnosticLine{DiagKind::Warning,
                                                  msg::format(msgFailedToStoreBinaryCache, msg::path = archive_path)
                                                      .append_raw('\n')
                                                      .append_raw(ec.message())});
                }
                else
                {
                    count_stored++;
                    if (stored_new_file)
                    {
                        cache_manager.file_added_to_cache(archive_path, file_size);
                    }
                }
            }
            return count_stored;
        }

        bool needs_nuspec_data() const override { return false; }
        bool needs_zip_file() const override { return true; }

    private:
        std::vector<Path> m_dirs;
    };

    enum class RemoveWhen
    {
        nothing,
        always,
    };

    struct ZipResource
    {
        ZipResource(Path&& p, RemoveWhen t) : path(std::move(p)), to_remove(t) { }

        Path path;
        RemoveWhen to_remove;
    };

    // This middleware class contains logic for BinaryProviders that operate on zip files.
    // Derived classes must implement:
    // - acquire_zips()
    // - IReadBinaryProvider::precheck()
    struct ZipReadBinaryProvider : IReadBinaryProvider
    {
        ZipReadBinaryProvider(const ZipTool& zip) : m_zip(zip) { }

        struct UnzipJob
        {
            const Path* package_dir;
            const ZipResource* zip_resource;
            uint64_t zip_size;
            size_t action_idx;
            FullyBufferedDiagnosticContext fbdc;
            bool success = false;
        };

        void fetch(DiagnosticContext& context,
                   const Filesystem& fs,
                   View<const InstallPlanAction*> actions,
                   Span<RestoreResult> out_status) const override
        {
            const ElapsedTimer timer;
            std::vector<Optional<ZipResource>> zip_paths(actions.size(), nullopt);
            acquire_zips(context, fs, actions, zip_paths);
            std::vector<UnzipJob> jobs;
            jobs.reserve(actions.size());
            for (size_t i = 0; i < actions.size(); ++i)
            {
                if (auto zip_resource = zip_paths[i].get())
                {
                    jobs.push_back(
                        {&actions[i]->package_dir, zip_resource, fs.file_size(zip_resource->path, IgnoreErrors{}), i});
                }
            }

            std::sort(
                jobs.begin(), jobs.end(), [](const UnzipJob& l, const UnzipJob& r) { return l.zip_size > r.zip_size; });

            parallel_for_each(jobs, [this, &fs, &out_status](UnzipJob& job) {
                WarningDiagnosticContext wdc{job.fbdc};
                if (clean_prepare_dir(wdc, fs, *job.package_dir))
                {
                    auto cmd = m_zip.decompress_zip_archive_cmd(*job.package_dir, job.zip_resource->path);
                    auto maybe_output = cmd_execute_and_capture_output(wdc, cmd);
                    if (check_zero_exit_code(wdc, cmd, maybe_output)
#ifdef _WIN32
                        // On windows the ziptool does restore file times, we don't want that because this breaks file
                        // time based change detection.
                        && directory_last_write_time(wdc, fs, *job.package_dir)
#endif // ^^^ _WIN32
                    )
                    {
                        out_status[job.action_idx] = RestoreResult::restored;
                        job.success = true;
                    }
                    else
                    {
                        wdc.report(DiagnosticLine{
                            DiagKind::Note, job.zip_resource->path, msg::format(msgWhileExtractingThisArchive)});
                    }
                }

                if (job.zip_resource->to_remove == RemoveWhen::always)
                {
                    fs.remove(job.zip_resource->path, IgnoreErrors{});
                }
            });

            for (auto&& job : jobs)
            {
                job.fbdc.print_to(out_sink);
                if (Debug::g_debugging && job.success)
                {
                    console_diagnostic_context.report(
                        DiagnosticLine{DiagKind::Note,
                                       job.zip_resource->path,
                                       msg::format(msgExtractedInto, msg::path = *job.package_dir)});
                }
            }
        }

        // For every action denoted by actions, at corresponding indicies in out_zips, stores a ZipResource indicating
        // the downloaded location.
        //
        // Leaving an Optional disengaged indicates that the cache does not contain the requested zip.
        //
        // Note that as this API can't fail, only warnings or lower will be emitted to `context`.
        virtual void acquire_zips(DiagnosticContext& context,
                                  const Filesystem& fs,
                                  View<const InstallPlanAction*> actions,
                                  Span<Optional<ZipResource>> out_zips) const = 0;

    protected:
        ZipTool m_zip;
    };

    struct FilesReadBinaryProvider : ZipReadBinaryProvider
    {
        FilesReadBinaryProvider(const ZipTool& zip, Path&& dir) : ZipReadBinaryProvider(zip), m_dir(std::move(dir)) { }

        void acquire_zips(DiagnosticContext&,
                          const Filesystem& fs,
                          View<const InstallPlanAction*> actions,
                          Span<Optional<ZipResource>> out_zip_paths) const override
        {
            for (size_t i = 0; i < actions.size(); ++i)
            {
                const auto& abi_tag = actions[i]->package_abi_or_exit(VCPKG_LINE_INFO);
                auto archive_path = m_dir / files_archive_subpath(abi_tag);
                if (fs.exists(archive_path, IgnoreErrors{}))
                {
                    out_zip_paths[i].emplace(std::move(archive_path), RemoveWhen::nothing);
                }
            }
        }

        void precheck(DiagnosticContext&,
                      const Filesystem& fs,
                      View<const InstallPlanAction*> actions,
                      Span<CacheAvailability> cache_status) const override
        {
            for (size_t idx = 0; idx < actions.size(); ++idx)
            {
                const auto& action = *actions[idx];
                const auto& abi_tag = action.package_abi_or_exit(VCPKG_LINE_INFO);

                bool any_available = false;
                if (fs.exists(m_dir / files_archive_subpath(abi_tag), IgnoreErrors{}))
                {
                    any_available = true;
                }

                cache_status[idx] = any_available ? CacheAvailability::available : CacheAvailability::unavailable;
            }
        }
        LocalizedString restored_message(size_t count,
                                         std::chrono::high_resolution_clock::duration elapsed) const override
        {
            return msg::format(msgRestoredPackagesFromFiles,
                               msg::count = count,
                               msg::elapsed = ElapsedTime(elapsed),
                               msg::path = m_dir);
        }

    private:
        Path m_dir;
    };

    struct HTTPPutBinaryProvider : IWriteBinaryProvider
    {
        HTTPPutBinaryProvider(std::vector<UrlTemplate>&& urls, const std::vector<std::string>& secrets)
            : m_urls(std::move(urls)), m_secrets(secrets)
        {
        }

        size_t push_success(DiagnosticContext& context,
                            const Filesystem&,
                            const BinaryPackageWriteInfo& request) override
        {
            if (!request.zip_path) return 0;
            const auto& zip_path = *request.zip_path.get();
            size_t count_stored = 0;
            for (auto&& templ : m_urls)
            {
                auto url = templ.instantiate_variables(request);
                WarningDiagnosticContext wdc{context};
                auto maybe_success =
                    store_to_asset_cache(wdc, url, SanitizedUrl{url, m_secrets}, templ.headers, zip_path);
                if (maybe_success)
                {
                    count_stored++;
                }
            }
            return count_stored;
        }

        bool needs_nuspec_data() const override { return false; }
        bool needs_zip_file() const override { return true; }

    private:
        std::vector<UrlTemplate> m_urls;
        std::vector<std::string> m_secrets;
    };

    struct HttpGetBinaryProvider : ZipReadBinaryProvider
    {
        HttpGetBinaryProvider(ZipTool zip,
                              const Path& buildtrees,
                              UrlTemplate&& url_template,
                              const std::vector<std::string>& secrets)
            : ZipReadBinaryProvider(std::move(zip))
            , m_buildtrees(buildtrees)
            , m_url_template(std::move(url_template))
            , m_secrets(secrets)
        {
        }

        void acquire_zips(DiagnosticContext& context,
                          const Filesystem&,
                          View<const InstallPlanAction*> actions,
                          Span<Optional<ZipResource>> out_zip_paths) const override
        {
            std::vector<std::pair<std::string, Path>> url_paths;
            for (size_t idx = 0; idx < actions.size(); ++idx)
            {
                auto&& action = *actions[idx];
                auto read_info = BinaryPackageReadInfo{action};
                url_paths.emplace_back(m_url_template.instantiate_variables(read_info),
                                       make_temp_archive_path(m_buildtrees, read_info.spec, read_info.package_abi));
            }

            WarningDiagnosticContext wdc{context};
            auto codes = download_files_no_cache(wdc, url_paths, m_url_template.headers);
            for (size_t i = 0; i < codes.size(); ++i)
            {
                if (codes[i] == 200)
                {
                    out_zip_paths[i].emplace(std::move(url_paths[i].second), RemoveWhen::always);
                }
            }
        }

        void precheck(DiagnosticContext& context,
                      const Filesystem&,
                      View<const InstallPlanAction*> actions,
                      Span<CacheAvailability> out_status) const override
        {
            std::vector<std::string> urls;
            for (size_t idx = 0; idx < actions.size(); ++idx)
            {
                urls.push_back(m_url_template.instantiate_variables(BinaryPackageReadInfo{*actions[idx]}));
            }

            WarningDiagnosticContext wdc{context};
            auto codes = url_heads(wdc, urls, {});
            for (size_t i = 0; i < codes.size(); ++i)
            {
                out_status[i] = codes[i] == 200 ? CacheAvailability::available : CacheAvailability::unavailable;
            }

            for (size_t i = codes.size(); i < out_status.size(); ++i)
            {
                out_status[i] = CacheAvailability::unavailable;
            }
        }

        LocalizedString restored_message(size_t count,
                                         std::chrono::high_resolution_clock::duration elapsed) const override
        {
            return msg::format(msgRestoredPackagesFromHTTP, msg::count = count, msg::elapsed = ElapsedTime(elapsed));
        }

        Path m_buildtrees;
        UrlTemplate m_url_template;
        std::vector<std::string> m_secrets;
    };

    struct AzureBlobPutBinaryProvider : IWriteBinaryProvider
    {
        AzureBlobPutBinaryProvider(std::vector<UrlTemplate>&& urls, const std::vector<std::string>& secrets)
            : m_urls(std::move(urls)), m_secrets(secrets)
        {
        }

        size_t push_success(DiagnosticContext& context,
                            const Filesystem& fs,
                            const BinaryPackageWriteInfo& request) override
        {
            if (!request.zip_path) return 0;

            const auto& zip_path = *request.zip_path.get();

            size_t count_stored = 0;
            const auto file_size = fs.file_size(zip_path, VCPKG_LINE_INFO);
            if (file_size == 0) return count_stored;

            // cf.
            // https://learn.microsoft.com/en-us/rest/api/storageservices/understanding-block-blobs--append-blobs--and-page-blobs?toc=%2Fazure%2Fstorage%2Fblobs%2Ftoc.json
            constexpr size_t max_single_write = 5000000000u;
            bool use_azcopy = file_size > max_single_write;

            WarningDiagnosticContext wdc{context};

            for (auto&& templ : m_urls)
            {
                auto url = templ.instantiate_variables(request);
                auto maybe_success =
                    use_azcopy ? azcopy_to_asset_cache(wdc, url, SanitizedUrl{url, m_secrets}, zip_path)
                               : store_to_asset_cache(wdc, url, SanitizedUrl{url, m_secrets}, templ.headers, zip_path);
                if (maybe_success)
                {
                    count_stored++;
                }
            }
            return count_stored;
        }

        bool needs_nuspec_data() const override { return false; }
        bool needs_zip_file() const override { return true; }

    private:
        std::vector<UrlTemplate> m_urls;
        std::vector<std::string> m_secrets;
    };

    struct NuGetSource
    {
        StringLiteral option;
        std::string value;
    };

    NuGetSource nuget_sources_arg(View<std::string> sources) { return {"-Source", Strings::join(";", sources)}; }
    NuGetSource nuget_configfile_arg(const Path& config_path) { return {"-ConfigFile", config_path.native()}; }

    struct NuGetToolTools
    {
        Path nuget_tool;
#ifndef _WIN32
        Path mono_tool;
#endif
    };

    Optional<NuGetToolTools> get_nuget_tool_tools(DiagnosticContext& context,
                                                  const Filesystem& fs,
                                                  const ToolCache& cache)
    {
        if (auto nuget_tool = cache.get_tool_path(context, fs, Tools::NUGET))
        {
#ifdef _WIN32
            return NuGetToolTools{*nuget_tool};
#else
            if (auto mono_tool = cache.get_tool_path(context, fs, Tools::MONO))
            {
                return NuGetToolTools{*nuget_tool, *mono_tool};
            }
#endif
        }

        return nullopt;
    }

    struct NuGetTool
    {
        NuGetTool(NuGetToolTools&& nuget_tools, const BinaryConfigParserState& shared)
            : m_timeout(shared.nugettimeout)
            , m_interactive(shared.nuget_interactive)
            , m_use_nuget_cache(shared.use_nuget_cache)
        {
#ifndef _WIN32
            m_cmd.string_arg(std::move(nuget_tools.mono_tool));
#endif
            m_cmd.string_arg(std::move(nuget_tools.nuget_tool));
        }

        bool push(DiagnosticContext& context, const Path& nupkg_path, const NuGetSource& src) const
        {
            if (run_nuget_commandline(context, push_cmd(nupkg_path, src)))
            {
                return true;
            }

            context.report(DiagnosticLine{DiagKind::Note, msg::format(msgWhilePushingNuGetPackage)});
            return false;
        }
        bool pack(DiagnosticContext& context, const Path& nuspec_path, const Path& out_dir) const
        {
            if (run_nuget_commandline(context, pack_cmd(nuspec_path, out_dir)))
            {
                return true;
            }

            context.report(DiagnosticLine{DiagKind::Note, msg::format(msgWhilePackingNuGetPackage)});
            return false;
        }
        bool install(DiagnosticContext& context,
                     StringView packages_config,
                     const Path& out_dir,
                     const NuGetSource& src) const
        {
            return run_nuget_commandline(context, install_cmd(packages_config, out_dir, src));
        }

    private:
        Command subcommand(StringLiteral sub) const
        {
            auto cmd = m_cmd;
            cmd.string_arg(sub).string_arg("-ForceEnglishOutput").string_arg("-Verbosity").string_arg("detailed");
            if (!m_interactive) cmd.string_arg("-NonInteractive");
            return cmd;
        }

        Command install_cmd(StringView packages_config, const Path& out_dir, const NuGetSource& src) const
        {
            auto cmd = subcommand("install");
            cmd.string_arg(packages_config)
                .string_arg("-OutputDirectory")
                .string_arg(out_dir)
                .string_arg("-ExcludeVersion")
                .string_arg("-PreRelease")
                .string_arg("-PackageSaveMode")
                .string_arg("nupkg");
            if (!m_use_nuget_cache) cmd.string_arg("-DirectDownload").string_arg("-NoHttpCache");
            cmd.string_arg(src.option).string_arg(src.value);
            return cmd;
        }

        Command pack_cmd(const Path& nuspec_path, const Path& out_dir) const
        {
            return subcommand("pack")
                .string_arg(nuspec_path)
                .string_arg("-OutputDirectory")
                .string_arg(out_dir)
                .string_arg("-NoDefaultExcludes");
        }

        Command push_cmd(const Path& nupkg_path, const NuGetSource& src) const
        {
            return subcommand("push")
                .string_arg(nupkg_path)
                .string_arg("-SkipDuplicate")
                .string_arg("-Timeout")
                .string_arg(m_timeout)
                .string_arg(src.option)
                .string_arg(src.value);
        }

        bool run_nuget_commandline(DiagnosticContext& context, const Command& cmd) const
        {
            if (m_interactive)
            {
                // note that this must cmd_execute not cmd_execute_and_capture_output because we need
                // our console, stdin, stdout, and stderr to be inherited directly by the interactive
                // nuget process.
                auto maybe_exit_code = cmd_execute(context, cmd);
                if (check_zero_exit_code(context, cmd, maybe_exit_code))
                {
                    return true;
                }

                context.report(
                    DiagnosticLine{DiagKind::Note, msg::format(msgNuGetOutputNotCapturedBecauseInteractiveSpecified)});
                return false;
            }

            RedirectedProcessLaunchSettings settings;
            settings.echo_in_debug = EchoInDebug::Show;
            AttemptDiagnosticContext adc{context};
            auto maybe_code_and_output = cmd_execute_and_capture_output(adc, cmd, settings);
            if (auto code_and_output = maybe_code_and_output.get())
            {
                if (code_and_output->exit_code == 0)
                {
                    adc.commit();
                    return true;
                }

                // NuGet is extremely chatty in its console output so we look for some failures we know about and
                // avoid printing the whole console output in such cases.
                if (code_and_output->output.find("Authentication may require manual action.") != std::string::npos)
                {
                    adc.commit();
                    report_nonzero_exit_code(context, cmd, code_and_output->exit_code);
                    context.report(
                        DiagnosticLine{DiagKind::Note, msg::format(msgNuGetAuthenticationMayRequireManualAction)});
                    return false;
                }

                if (code_and_output->output.find(
                        "Response status code does not indicate success: 401 (Unauthorized)") != std::string::npos)
                {
                    adc.commit();
                    report_nonzero_exit_code(context, cmd, code_and_output->exit_code);
                    context.report(DiagnosticLine{DiagKind::Note,
                                                  msg::format(msgFailedVendorAuthentication,
                                                              msg::vendor = "NuGet",
                                                              msg::url = docs::troubleshoot_binary_cache_url)});
                    return false;
                }

                if (code_and_output->output.find("for example \"-ApiKey AzureDevOps\"") != std::string::npos)
                {
                    AttemptDiagnosticContext retry_adc{context};
                    auto retry_cmd = cmd;
                    retry_cmd.string_arg("-ApiKey").string_arg("AzureDevOps");
                    auto maybe_retry_code_and_output = cmd_execute_and_capture_output(retry_adc, retry_cmd, settings);
                    if (check_zero_exit_code(retry_adc, retry_cmd, maybe_retry_code_and_output, settings.echo_in_debug))
                    {
                        adc.handle();
                        retry_adc.commit();
                        return true;
                    }

                    adc.commit();
                    // we only print the whole console output from the retry
                    report_nonzero_exit_code(context, cmd, code_and_output->exit_code);
                    retry_adc.commit();
                    return false;
                }

                adc.commit();
                report_nonzero_exit_code_and_output(context, cmd, *code_and_output, settings.echo_in_debug);
            }

            return false;
        }

        Command m_cmd;
        std::string m_timeout;
        bool m_interactive;
        bool m_use_nuget_cache;
    };

    struct NugetBaseBinaryProvider
    {
        NugetBaseBinaryProvider(const NuGetTool& tool,
                                const Path& packages,
                                const Path& buildtrees,
                                StringView nuget_prefix)
            : m_cmd(tool), m_packages(packages), m_buildtrees(buildtrees), m_nuget_prefix(nuget_prefix.to_string())
        {
        }

        NuGetTool m_cmd;
        Path m_packages;
        Path m_buildtrees;
        std::string m_nuget_prefix;
    };

    struct NugetReadBinaryProvider : IReadBinaryProvider, private NugetBaseBinaryProvider
    {
        NugetReadBinaryProvider(const NugetBaseBinaryProvider& base, NuGetSource src)
            : NugetBaseBinaryProvider(base), m_src(std::move(src))
        {
        }

        NuGetSource m_src;

        static std::string generate_packages_config(View<FeedReference> refs)
        {
            XmlSerializer xml;
            xml.emit_declaration().line_break();
            xml.open_tag("packages").line_break();

            for (auto&& ref : refs)
            {
                xml.start_complex_open_tag("package")
                    .text_attr("id", ref.id)
                    .text_attr("version", ref.version)
                    .finish_self_closing_complex_tag()
                    .line_break();
            }

            xml.close_tag("packages").line_break();
            return std::move(xml.buf);
        }

        // Prechecking is too expensive with NuGet, so it is not implemented
        void precheck(DiagnosticContext&,
                      const Filesystem&,
                      View<const InstallPlanAction*>,
                      Span<CacheAvailability>) const override
        {
        }

        LocalizedString restored_message(size_t count,
                                         std::chrono::high_resolution_clock::duration elapsed) const override
        {
            return msg::format(msgRestoredPackagesFromNuGet, msg::count = count, msg::elapsed = ElapsedTime(elapsed));
        }

        void fetch(DiagnosticContext& context,
                   const Filesystem& fs,
                   View<const InstallPlanAction*> actions,
                   Span<RestoreResult> out_status) const override
        {
            auto packages_config = m_buildtrees / "packages.config";
            auto refs =
                Util::fmap(actions, [this](const InstallPlanAction* p) { return make_nugetref(*p, m_nuget_prefix); });
            WarningDiagnosticContext wdc{context};
            if (!fs.write_contents(wdc, packages_config, generate_packages_config(refs)))
            {
                return;
            }

            (void)m_cmd.install(wdc, packages_config, m_packages, m_src);
            for (size_t i = 0; i < actions.size(); ++i)
            {
                // nuget.exe provides the nupkg file and the unpacked folder
                const auto nupkg_path = m_packages / refs[i].id / refs[i].id + ".nupkg";
                if (fs.exists(nupkg_path, IgnoreErrors{}))
                {
                    (void)fs.remove(wdc, nupkg_path);
                    const auto nuget_dir = actions[i]->spec.dir();
                    if (nuget_dir == refs[i].id)
                    {
                        out_status[i] = RestoreResult::restored;
                    }
                    else
                    {
                        const auto path_from = m_packages / refs[i].id;
                        const auto path_to = m_packages / nuget_dir;
                        if (fs.rename(wdc, path_from, path_to))
                        {
                            out_status[i] = RestoreResult::restored;
                        }
                    }
                }
            }
        }
    };

    struct NugetBinaryPushProvider : IWriteBinaryProvider, private NugetBaseBinaryProvider
    {
        NugetBinaryPushProvider(const NugetBaseBinaryProvider& base,
                                std::vector<std::string>&& sources,
                                std::vector<Path>&& configs)
            : NugetBaseBinaryProvider(base), m_sources(std::move(sources)), m_configs(std::move(configs))
        {
        }

        std::vector<std::string> m_sources;
        std::vector<Path> m_configs;

        bool needs_nuspec_data() const override { return true; }
        bool needs_zip_file() const override { return false; }

        size_t push_success(DiagnosticContext& context,
                            const Filesystem& fs,
                            const BinaryPackageWriteInfo& request) override
        {
            auto& spec = request.spec;
            auto nuspec_path = m_buildtrees / spec.name() / spec.triplet().canonical_name() + ".nuspec";
            auto& nuspec_contents = request.nuspec.value_or_exit(VCPKG_LINE_INFO);
            std::error_code ec;
            fs.write_contents(nuspec_path, nuspec_contents, ec);
            if (ec)
            {
                context.report_error(
                    format_filesystem_call_error(ec, "write_contents", {nuspec_path, nuspec_contents}));
                context.report(DiagnosticLine{DiagKind::Note, msg::format(msgWhilePackingNuGetPackage)});
                return 0;
            }

            auto pack_result = m_cmd.pack(context, nuspec_path, m_buildtrees);
            fs.remove(nuspec_path, IgnoreErrors{});
            if (!pack_result)
            {
                return 0;
            }

            size_t count_stored = 0;
            auto nupkg_path = m_buildtrees / make_feedref(request, m_nuget_prefix).nupkg_filename();
            for (auto&& write_src : m_sources)
            {
                context.statusln(msg::format(msgUploadingBinariesToVendor,
                                             msg::spec = request.display_name,
                                             msg::vendor = "NuGet",
                                             msg::path = write_src));
                count_stored += m_cmd.push(context, nupkg_path, nuget_sources_arg({&write_src, 1}));
            }

            for (auto&& write_cfg : m_configs)
            {
                context.statusln(msg::format(msgUploadingBinariesToVendor,
                                             msg::spec = spec,
                                             msg::vendor = "NuGet config",
                                             msg::path = write_cfg));
                count_stored += m_cmd.push(context, nupkg_path, nuget_configfile_arg(write_cfg));
            }

            fs.remove(nupkg_path, IgnoreErrors{});
            return count_stored;
        }
    };

    struct IObjectStorageTool
    {
        virtual ~IObjectStorageTool() = default;

        virtual LocalizedString restored_message(size_t count,
                                                 std::chrono::high_resolution_clock::duration elapsed) const = 0;
        virtual Optional<CacheAvailability> stat(DiagnosticContext& context, StringView url) const = 0;
        virtual Optional<RestoreResult> download_file(DiagnosticContext& context,
                                                      StringView object,
                                                      const Path& archive) const = 0;
        virtual bool upload_file(DiagnosticContext& context, StringView object, const Path& archive) const = 0;
    };

    struct ObjectStorageProvider : ZipReadBinaryProvider
    {
        ObjectStorageProvider(const ZipTool& zip,
                              const Path& buildtrees,
                              std::string&& prefix,
                              const std::shared_ptr<const IObjectStorageTool>& tool)
            : ZipReadBinaryProvider(zip), m_buildtrees(buildtrees), m_prefix(std::move(prefix)), m_tool(tool)
        {
        }

        static std::string make_object_path(const std::string& prefix, const std::string& abi)
        {
            return Strings::concat(prefix, abi, ".zip");
        }

        void acquire_zips(DiagnosticContext& context,
                          const Filesystem&,
                          View<const InstallPlanAction*> actions,
                          Span<Optional<ZipResource>> out_zip_paths) const override
        {
            std::vector<FullyBufferedDiagnosticContext> diagnostic_contexts(actions.size());
            execute_in_parallel(actions.size(), OBJECT_STORAGE_DOWNLOAD_CONCURRENCY, [&](size_t idx) {
                auto&& action = *actions[idx];
                const auto& abi = action.package_abi_or_exit(VCPKG_LINE_INFO);
                auto tmp = make_temp_archive_path(m_buildtrees, action.spec, abi);
                WarningDiagnosticContext wdc{diagnostic_contexts[idx]};
                auto res = m_tool->download_file(wdc, make_object_path(m_prefix, abi), tmp);
                if (auto cache_result = res.get())
                {
                    if (*cache_result == RestoreResult::restored)
                    {
                        out_zip_paths[idx].emplace(std::move(tmp), RemoveWhen::always);
                    }
                }
            });

            for (auto&& diagnostic_context : diagnostic_contexts)
            {
                std::move(diagnostic_context).report_to(context);
            }
        }

        void precheck(DiagnosticContext& context,
                      const Filesystem&,
                      View<const InstallPlanAction*> actions,
                      Span<CacheAvailability> cache_status) const override
        {
            for (size_t idx = 0; idx < actions.size(); ++idx)
            {
                auto&& action = *actions[idx];
                const auto& abi = action.package_abi_or_exit(VCPKG_LINE_INFO);
                WarningDiagnosticContext wdc{context};
                auto maybe_res = m_tool->stat(wdc, make_object_path(m_prefix, abi));
                if (auto res = maybe_res.get())
                {
                    cache_status[idx] = *res;
                }
                else
                {
                    cache_status[idx] = CacheAvailability::unavailable;
                }
            }
        }

        LocalizedString restored_message(size_t count,
                                         std::chrono::high_resolution_clock::duration elapsed) const override
        {
            return m_tool->restored_message(count, elapsed);
        }

        Path m_buildtrees;
        std::string m_prefix;
        std::shared_ptr<const IObjectStorageTool> m_tool;
    };
    struct ObjectStoragePushProvider : IWriteBinaryProvider
    {
        ObjectStoragePushProvider(std::vector<std::string>&& prefixes, std::shared_ptr<const IObjectStorageTool> tool)
            : m_prefixes(std::move(prefixes)), m_tool(std::move(tool))
        {
        }

        static std::string make_object_path(const std::string& prefix, const std::string& abi)
        {
            return Strings::concat(prefix, abi, ".zip");
        }

        size_t push_success(DiagnosticContext& context,
                            const Filesystem&,
                            const BinaryPackageWriteInfo& request) override
        {
            size_t upload_count = 0;
            if (auto zip_path = request.zip_path.get())
            {
                WarningDiagnosticContext wdc{context};
                for (const auto& prefix : m_prefixes)
                {
                    upload_count += m_tool->upload_file(wdc, make_object_path(prefix, request.package_abi), *zip_path);
                }
            }

            return upload_count;
        }

        bool needs_nuspec_data() const override { return false; }
        bool needs_zip_file() const override { return true; }

        std::vector<std::string> m_prefixes;
        std::shared_ptr<const IObjectStorageTool> m_tool;
    };

    struct AzCopyStorageProvider : ZipReadBinaryProvider
    {
        AzCopyStorageProvider(const ZipTool& zip, const Path& buildtrees, AzCopyUrl&& az_url, const Path& tool)
            : ZipReadBinaryProvider(zip), m_buildtrees(buildtrees), m_url(std::move(az_url)), m_tool(tool)
        {
        }

        // Batch the azcopy arguments to fit within the maximum allowed command line length.
        static std::vector<std::vector<std::string>> batch_azcopy_args(const std::vector<std::string>& abis,
                                                                       const size_t reserved_len)
        {
            return batch_command_arguments_with_fixed_length(abis,
                                                             reserved_len,
                                                             Command::maximum_allowed,
                                                             ABI_LENGTH + 4, // ABI_LENGTH for SHA256 + 4 for ".zip"
                                                             1);             // the separator length is 1 for ';'
        }

        Optional<std::vector<std::string>> azcopy_list(DiagnosticContext& context) const
        {
            std::vector<std::string> abis;
            auto cmd = Command{m_tool}
                           .string_arg("list")
                           .string_arg("--output-level")
                           .string_arg("ESSENTIAL")
                           .string_arg(m_url.make_container_path());
            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd);
            if (auto output = check_zero_exit_code(context, cmd, maybe_code_and_output))
            {
                for (const auto& line : Strings::split(*output, '\n'))
                {
                    if (line.empty()) continue;
                    // `azcopy list` output uses format `<filename>; Content Length: <size>`, we only need the filename
                    auto first_part_end = std::find(line.begin(), line.end(), ';');
                    if (first_part_end != line.end())
                    {
                        std::string abifile{line.begin(), first_part_end};

                        // Check file names with the format `<abi>.zip`
                        if (abifile.size() == ABI_LENGTH + 4 &&
                            std::all_of(abifile.begin(), abifile.begin() + ABI_LENGTH, ParserBase::is_hex_digit) &&
                            abifile.substr(ABI_LENGTH) == ".zip")
                        {
                            // remove ".zip" extension
                            abis.emplace_back(abifile.substr(0, abifile.size() - 4));
                        }
                    }
                }
            }

            return abis;
        }

        void acquire_zips(DiagnosticContext& context,
                          const Filesystem& fs,
                          View<const InstallPlanAction*> actions,
                          Span<Optional<ZipResource>> out_zip_paths) const override
        {
            WarningDiagnosticContext wdc{context};
            std::vector<std::string> abis;
            std::map<std::string, size_t> abi_index_map;
            for (size_t idx = 0; idx < actions.size(); ++idx)
            {
                auto&& action = *actions[idx];
                const auto& abi = action.package_abi_or_exit(VCPKG_LINE_INFO);
                abis.push_back(abi);
                abi_index_map[abi] = idx;
            }

            const auto tmp_downloads_location = m_buildtrees / ".azcopy";
            auto base_cmd = Command{m_tool}
                                .string_arg("copy")
                                .string_arg("--from-to")
                                .string_arg("BlobLocal")
                                .string_arg("--output-level")
                                .string_arg("QUIET")
                                .string_arg("--overwrite")
                                .string_arg("true")
                                .string_arg(m_url.make_container_path())
                                .string_arg(tmp_downloads_location)
                                .string_arg("--include-path");

            const size_t reserved_len =
                base_cmd.command_line().size() + 4; // for space + surrounding quotes + terminator
            for (auto&& batch : batch_azcopy_args(abis, reserved_len))
            {
                auto cmd = Command{base_cmd}.string_arg(
                    Strings::join(";", Util::fmap(batch, [](const auto& abi) { return abi + ".zip"; })));
                // note that we don't check for zero exit code because azcopy returns nonzero exit codes
                // when any individual download fails, as we expect for cache misses
                (void)cmd_execute_and_capture_output(wdc, cmd);
            }

            const auto& container_url = m_url.url;
            const auto last_slash = std::find(container_url.rbegin(), container_url.rend(), '/');
            const auto container_name = std::string{last_slash.base(), container_url.end()};
            auto maybe_files = fs.try_get_files_non_recursive(wdc, tmp_downloads_location / container_name);
            if (auto files = maybe_files.get())
            {
                for (auto&& file : *files)
                {
                    auto filename = file.stem().to_string();
                    auto it = abi_index_map.find(filename);
                    if (it != abi_index_map.end())
                    {
                        out_zip_paths[it->second].emplace(std::move(file), RemoveWhen::always);
                    }
                }
            }
        }

        void precheck(DiagnosticContext& context,
                      const Filesystem&,
                      View<const InstallPlanAction*> actions,
                      Span<CacheAvailability> cache_status) const override
        {
            WarningDiagnosticContext wdc{context};
            auto maybe_abis = azcopy_list(wdc);
            if (auto abis = maybe_abis.get())
            {
                for (size_t idx = 0; idx < actions.size(); ++idx)
                {
                    auto&& action = *actions[idx];
                    const auto& abi = action.package_abi_or_exit(VCPKG_LINE_INFO);
                    cache_status[idx] =
                        Util::contains(*abis, abi) ? CacheAvailability::available : CacheAvailability::unavailable;
                }
            }
            else
            {
                // If the command failed, we assume that the cache is unavailable.
                std::fill(cache_status.begin(), cache_status.end(), CacheAvailability::unavailable);
            }
        }

        LocalizedString restored_message(size_t count,
                                         std::chrono::high_resolution_clock::duration elapsed) const override
        {
            return msg::format(
                msgRestoredPackagesFromAzureStorage, msg::count = count, msg::elapsed = ElapsedTime(elapsed));
        }

        Path m_buildtrees;
        AzCopyUrl m_url;
        Path m_tool;
    };
    struct AzCopyStoragePushProvider : IWriteBinaryProvider
    {
        AzCopyStoragePushProvider(std::vector<AzCopyUrl>&& containers, const Path& tool)
            : m_containers(std::move(containers)), m_tool(tool)
        {
        }

        bool upload_file(DiagnosticContext& context, StringView url, const Path& archive) const
        {
            auto cmd = Command{m_tool}
                           .string_arg("copy")
                           .string_arg("--from-to")
                           .string_arg("LocalBlob")
                           .string_arg("--overwrite")
                           .string_arg("true")
                           .string_arg(archive)
                           .string_arg(url);

            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd);
            return check_zero_exit_code(context, cmd, maybe_code_and_output);
        }

        size_t push_success(DiagnosticContext& context,
                            const Filesystem&,
                            const BinaryPackageWriteInfo& request) override
        {
            const auto& zip_path = request.zip_path.value_or_exit(VCPKG_LINE_INFO);
            size_t upload_count = 0;
            WarningDiagnosticContext wdc{context};
            for (const auto& container : m_containers)
            {
                upload_count += upload_file(wdc, container.make_object_path(request.package_abi), zip_path);
            }

            return upload_count;
        }

        bool needs_nuspec_data() const override { return false; }
        bool needs_zip_file() const override { return true; }

        std::vector<AzCopyUrl> m_containers;
        Path m_tool;
    };

    struct GcsStorageTool : IObjectStorageTool
    {
        GcsStorageTool(const Path& tool) : m_tool(tool) { }

        LocalizedString restored_message(size_t count,
                                         std::chrono::high_resolution_clock::duration elapsed) const override
        {
            return msg::format(msgRestoredPackagesFromGCS, msg::count = count, msg::elapsed = ElapsedTime(elapsed));
        }

        Optional<CacheAvailability> stat(DiagnosticContext& context, StringView url) const override
        {
            auto cmd = Command{m_tool}.string_arg("-q").string_arg("stat").string_arg(url);
            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd);
            if (check_zero_exit_code(context, cmd, maybe_code_and_output))
            {
                return CacheAvailability::available;
            }

            return nullopt;
        }

        Optional<RestoreResult> download_file(DiagnosticContext& context,
                                              StringView object,
                                              const Path& archive) const override
        {
            auto cmd = Command{m_tool}.string_arg("-q").string_arg("cp").string_arg(object).string_arg(archive);
            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd);
            if (check_zero_exit_code(context, cmd, maybe_code_and_output))
            {
                return RestoreResult::restored;
            }

            return nullopt;
        }

        bool upload_file(DiagnosticContext& context, StringView object, const Path& archive) const override
        {
            auto cmd = Command{m_tool}.string_arg("-q").string_arg("cp").string_arg(archive).string_arg(object);
            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd);
            return check_zero_exit_code(context, cmd, maybe_code_and_output);
        }

        Path m_tool;
    };

    struct AwsStorageTool : IObjectStorageTool
    {
        AwsStorageTool(const Path& tool, bool no_sign_request) : m_tool(tool), m_no_sign_request(no_sign_request) { }

        LocalizedString restored_message(size_t count,
                                         std::chrono::high_resolution_clock::duration elapsed) const override
        {
            return msg::format(msgRestoredPackagesFromAWS, msg::count = count, msg::elapsed = ElapsedTime(elapsed));
        }

        Optional<CacheAvailability> stat(DiagnosticContext& context, StringView url) const override
        {
            auto cmd = Command{m_tool}.string_arg("s3").string_arg("ls").string_arg(url);
            if (m_no_sign_request)
            {
                cmd.string_arg("--no-sign-request");
            }

            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd);
            // When the file is not found, "aws s3 ls" prints nothing, and returns exit code 1.
            // check_zero_exit_code would treat this as an error, but we want to treat it as a (silent)
            // cache miss instead, so we handle this special case. See
            // https://github.com/aws/aws-cli/issues/5544 for the related aws-cli bug report.
            if (auto code_and_output = maybe_code_and_output.get())
            {
                // We want to return CacheAvailability::unavailable even if aws-cli starts to return exit code 0
                // with an empty output when the file is missing. This way, both the current and possible future
                // behavior of aws-cli is covered.
                if (code_and_output->exit_code == 0 || code_and_output->exit_code == 1)
                {
                    if (Strings::trim(code_and_output->output).empty())
                    {
                        return CacheAvailability::unavailable;
                    }
                }

                if (code_and_output->exit_code == 0)
                {
                    return CacheAvailability::available;
                }

                report_nonzero_exit_code_and_output(context, cmd, *code_and_output);
            }

            return nullopt;
        }

        Optional<RestoreResult> download_file(DiagnosticContext& context,
                                              StringView object,
                                              const Path& archive) const override
        {
            auto r = stat(context, object);
            if (auto stat_result = r.get())
            {
                if (*stat_result != CacheAvailability::available)
                {
                    return RestoreResult::unavailable;
                }
            }
            else
            {
                return nullopt;
            }

            auto cmd = Command{m_tool}.string_arg("s3").string_arg("cp").string_arg(object).string_arg(archive);
            if (m_no_sign_request)
            {
                cmd.string_arg("--no-sign-request");
            }

            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd);
            if (check_zero_exit_code(context, cmd, maybe_code_and_output))
            {
                return RestoreResult::restored;
            }

            return nullopt;
        }

        bool upload_file(DiagnosticContext& context, StringView object, const Path& archive) const override
        {
            auto cmd = Command{m_tool}.string_arg("s3").string_arg("cp").string_arg(archive).string_arg(object);
            if (m_no_sign_request)
            {
                cmd.string_arg("--no-sign-request");
            }

            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd);
            return check_zero_exit_code(context, cmd, maybe_code_and_output);
        }

        Path m_tool;
        bool m_no_sign_request;
    };

    struct CosStorageTool : IObjectStorageTool
    {
        CosStorageTool(const Path& tool) : m_tool(tool) { }

        LocalizedString restored_message(size_t count,
                                         std::chrono::high_resolution_clock::duration elapsed) const override
        {
            return msg::format(msgRestoredPackagesFromCOS, msg::count = count, msg::elapsed = ElapsedTime(elapsed));
        }

        Optional<CacheAvailability> stat(DiagnosticContext& context, StringView url) const override
        {
            auto cmd = Command{m_tool}.string_arg("ls").string_arg(url);
            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd);
            if (check_zero_exit_code(context, cmd, maybe_code_and_output))
            {
                return CacheAvailability::available;
            }

            return nullopt;
        }

        Optional<RestoreResult> download_file(DiagnosticContext& context,
                                              StringView object,
                                              const Path& archive) const override
        {
            auto cmd = Command{m_tool}.string_arg("cp").string_arg(object).string_arg(archive);
            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd);
            if (check_zero_exit_code(context, cmd, maybe_code_and_output))
            {
                return RestoreResult::restored;
            }

            return nullopt;
        }

        bool upload_file(DiagnosticContext& context, StringView object, const Path& archive) const override
        {
            auto cmd = Command{m_tool}.string_arg("cp").string_arg(archive).string_arg(object);
            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd);
            return check_zero_exit_code(context, cmd, maybe_code_and_output);
        }

        Path m_tool;
    };

    struct AzureUpkgTool
    {
        AzureUpkgTool(const Path& tool_path) : az_cli(tool_path) { }

        Command base_cmd(const AzureUpkgSource& src,
                         StringView package_name,
                         StringView package_version,
                         StringView verb) const
        {
            Command cmd{az_cli};
            cmd.string_arg("artifacts")
                .string_arg("universal")
                .string_arg(verb)
                .string_arg("--organization")
                .string_arg(src.organization)
                .string_arg("--feed")
                .string_arg(src.feed)
                .string_arg("--name")
                .string_arg(package_name)
                .string_arg("--version")
                .string_arg(package_version);
            if (!src.project.empty())
            {
                cmd.string_arg("--project").string_arg(src.project).string_arg("--scope").string_arg("project");
            }
            return cmd;
        }

        bool download(DiagnosticContext& context,
                      const AzureUpkgSource& src,
                      StringView package_name,
                      StringView package_version,
                      const Path& download_path) const
        {
            Command cmd = base_cmd(src, package_name, package_version, "download");
            cmd.string_arg("--path").string_arg(download_path);
            return run_az_artifacts_cmd(context, cmd);
        }

        bool publish(DiagnosticContext& context,
                     const AzureUpkgSource& src,
                     StringView package_name,
                     StringView package_version,
                     const Path& zip_path,
                     StringView description) const
        {
            Command cmd = base_cmd(src, package_name, package_version, "publish");
            cmd.string_arg("--description").string_arg(description).string_arg("--path").string_arg(zip_path);
            return run_az_artifacts_cmd(context, cmd);
        }

        bool run_az_artifacts_cmd(DiagnosticContext& context, const Command& cmd) const
        {
            RedirectedProcessLaunchSettings show_in_debug_settings;
            show_in_debug_settings.echo_in_debug = EchoInDebug::Show;
            auto maybe_code_and_output = cmd_execute_and_capture_output(context, cmd, show_in_debug_settings);
            if (auto code_and_output = maybe_code_and_output.get())
            {
                if (code_and_output->exit_code == 0)
                {
                    return true;
                }

                report_nonzero_exit_code_and_output(context, cmd, *code_and_output);
                // az command line error message: Before you can run Azure DevOps commands, you need to
                // run the login command(az login if using AAD/MSA identity else az devops login if using PAT
                // token) to setup credentials.
                if (code_and_output->output.find("you need to run the login command") != std::string::npos)
                {
                    context.report(DiagnosticLine{
                        DiagKind::Error,
                        msg::format(msgFailedVendorAuthentication,
                                    msg::vendor = "Universal Packages",
                                    msg::url = "https://learn.microsoft.com/cli/azure/authenticate-azure-cli")});
                }
            }

            return false;
        }

        Path az_cli;
    };

    struct AzureUpkgPutBinaryProvider : public IWriteBinaryProvider
    {
        AzureUpkgPutBinaryProvider(const Path& tool_path, std::vector<AzureUpkgSource>&& sources)
            : m_azure_tool(tool_path), m_sources(std::move(sources))
        {
        }

        size_t push_success(DiagnosticContext& context,
                            const Filesystem&,
                            const BinaryPackageWriteInfo& request) override
        {
            size_t count_stored = 0;
            auto ref = make_feedref(request, "");
            std::string package_description = "Cached package for " + ref.id;

            const Path& zip_path = request.zip_path.value_or_exit(VCPKG_LINE_INFO);
            WarningDiagnosticContext wdc{context};
            for (auto&& write_src : m_sources)
            {
                count_stored +=
                    m_azure_tool.publish(wdc, write_src, ref.id, ref.version, zip_path, package_description);
            }

            return count_stored;
        }

        bool needs_nuspec_data() const override { return false; }
        bool needs_zip_file() const override { return true; }

    private:
        AzureUpkgTool m_azure_tool;
        std::vector<AzureUpkgSource> m_sources;
    };

    struct AzureUpkgGetBinaryProvider : public ZipReadBinaryProvider
    {
        AzureUpkgGetBinaryProvider(const ZipTool& zip,
                                   const Path& azcli_path,
                                   AzureUpkgSource&& source,
                                   const Path& buildtrees)
            : ZipReadBinaryProvider(zip)
            , m_azure_tool(azcli_path)
            , m_source(std::move(source))
            , m_buildtrees(buildtrees)
        {
        }

        // Prechecking doesn't exist with universal packages so it's not implemented
        void precheck(DiagnosticContext&,
                      const Filesystem&,
                      View<const InstallPlanAction*>,
                      Span<CacheAvailability>) const override
        {
        }

        LocalizedString restored_message(size_t count,
                                         std::chrono::high_resolution_clock::duration elapsed) const override
        {
            return msg::format(msgRestoredPackagesFromAZUPKG, msg::count = count, msg::elapsed = ElapsedTime(elapsed));
        }

        void acquire_zips(DiagnosticContext& context,
                          const Filesystem& fs,
                          View<const InstallPlanAction*> actions,
                          Span<Optional<ZipResource>> out_zips) const override
        {
            WarningDiagnosticContext wdc{context};
            for (size_t i = 0; i < actions.size(); ++i)
            {
                const auto& action = *actions[i];
                const auto info = BinaryPackageReadInfo{action};
                const auto ref = make_feedref(info, "");

                Path temp_dir = m_buildtrees / fmt::format("upkg_download_{}", info.package_abi);
                Path temp_zip_path = temp_dir / fmt::format("{}.zip", ref.id);
                Path final_zip_path = m_buildtrees / fmt::format("{}.zip", ref.id);

                const auto result = m_azure_tool.download(wdc, m_source, ref.id, ref.version, temp_dir);
                if (result && fs.exists(temp_zip_path, IgnoreErrors{}) && fs.rename(wdc, temp_zip_path, final_zip_path))
                {
                    out_zips[i].emplace(std::move(final_zip_path), RemoveWhen::always);
                }

                if (fs.exists(temp_dir, IgnoreErrors{}))
                {
                    fs.remove_all(temp_dir, IgnoreErrors{});
                }
            }
        }

    private:
        AzureUpkgTool m_azure_tool;
        AzureUpkgSource m_source;
        const Path& m_buildtrees;
    };

    ExpectedL<Path> default_cache_path_impl()
    {
        auto maybe_cachepath = get_environment_variable_nonempty(EnvironmentVariableVcpkgDefaultBinaryCache);
        if (const auto pcachepath = maybe_cachepath.get())
        {
            get_global_metrics_collector().track_define(DefineMetric::VcpkgDefaultBinaryCache);
            Path path = std::move(*pcachepath);
            path.make_preferred();
            if (!real_filesystem.is_directory(path))
            {
                return msg::format(msgDefaultBinaryCacheRequiresDirectory, msg::path = path);
            }

            if (!path.is_absolute())
            {
                return msg::format(msgDefaultBinaryCacheRequiresAbsolutePath, msg::path = path);
            }

            return std::move(path);
        }

        return get_platform_cache_vcpkg().then([](Path p) -> ExpectedL<Path> {
            if (p.is_absolute())
            {
                p /= "archives";
                p.make_preferred();
                return std::move(p);
            }

            return msg::format(msgDefaultBinaryCachePlatformCacheRequiresAbsolutePath, msg::path = p);
        });
    }

    const ExpectedL<Path>& default_cache_path()
    {
        static auto cachepath = default_cache_path_impl();
        return cachepath;
    }

    struct BinaryConfigParser : ConfigSegmentsParser
    {
        BinaryConfigParser(StringView text, Optional<StringView> origin, BinaryConfigParserState* state)
            : ConfigSegmentsParser(text, origin, {0, 0}), state(state)
        {
        }

        BinaryConfigParserState* state;

        void parse()
        {
            auto all_segments = parse_all_segments();
            for (auto&& x : all_segments)
            {
                if (messages().any_errors()) return;
                handle_segments(std::move(x));
            }
        }

    private:
        bool check_azure_base_url(const std::pair<SourceLoc, std::string>& candidate_segment,
                                  StringLiteral binary_source)
        {
            if (!Strings::starts_with(candidate_segment.second, "https://") &&
                // Allow unencrypted Azurite for testing (not reflected in error msg)
                !Strings::starts_with(candidate_segment.second, "http://127.0.0.1"))
            {
                add_error(msg::format(msgInvalidArgumentRequiresBaseUrl,
                                      msg::base_url = "https://",
                                      msg::binary_source = binary_source),
                          candidate_segment.first);
                return false;
            }

            return true;
        }

        void handle_azcopy_segments(const std::vector<std::pair<SourceLoc, std::string>>& segments)
        {
            // Scheme: x-azcopy,<baseurl>[,<readwrite>]
            if (segments.size() < 2)
            {
                add_error(msg::format(msgInvalidArgumentRequiresBaseUrl,
                                      msg::base_url = "https://",
                                      msg::binary_source = "x-azcopy"),
                          segments[0].first);
                return;
            }

            if (segments.size() > 3)
            {
                add_error(msg::format(msgInvalidArgumentRequiresOneOrTwoArguments, msg::binary_source = "x-azcopy"),
                          segments[3].first);
                return;
            }

            // handle base URL
            if (!check_azure_base_url(segments[1], "x-azcopy"))
            {
                return;
            }

            handle_readwrite(
                state->azcopy_read_templates, state->azcopy_write_templates, {segments[1].second, ""}, segments, 2);

            // We count azcopy and azcopy-sas as the same provider
            state->binary_cache_providers.insert("azcopy");
        }

        void handle_azcopy_sas_segments(const std::vector<std::pair<SourceLoc, std::string>>& segments)
        {
            // Scheme: x-azcopy-sas,<baseurl>,<sas>[,<readwrite>]
            if (segments.size() < 3)
            {
                add_error(msg::format(msgInvalidArgumentRequiresBaseUrlAndToken, msg::binary_source = "x-azcopy-sas"),
                          segments[0].first);
                return;
            }

            if (segments.size() > 4)
            {
                add_error(
                    msg::format(msgInvalidArgumentRequiresTwoOrThreeArguments, msg::binary_source = "x-azcopy-sas"),
                    segments[4].first);
                return;
            }

            if (!check_azure_base_url(segments[1], "x-azcopy-sas"))
            {
                return;
            }

            // handle SAS token
            const auto& sas = segments[2].second;
            if (sas.empty() || Strings::starts_with(sas, "?"))
            {
                return add_error(msg::format(msgInvalidArgumentRequiresValidToken, msg::binary_source = "x-azcopy-sas"),
                                 segments[2].first);
            }
            state->secrets.push_back(sas);

            handle_readwrite(
                state->azcopy_read_templates, state->azcopy_write_templates, {segments[1].second, sas}, segments, 3);

            // We count azcopy and azcopy-sas as the same provider
            state->binary_cache_providers.insert("azcopy-sas");
        }

        void handle_segments(std::vector<std::pair<SourceLoc, std::string>>&& segments)
        {
            Checks::check_exit(VCPKG_LINE_INFO, !segments.empty());
            if (segments[0].second == "clear")
            {
                if (segments.size() != 1)
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresNoneArguments, msg::binary_source = "clear"),
                                     segments[1].first);
                }

                state->clear();
            }
            else if (segments[0].second == "files")
            {
                if (segments.size() < 2)
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresPathArgument, msg::binary_source = "files"),
                                     segments[0].first);
                }

                Path p = segments[1].second;
                if (!p.is_absolute())
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresAbsolutePath, msg::binary_source = "files"),
                                     segments[1].first);
                }

                handle_readwrite(state->archives_to_read, state->archives_to_write, std::move(p), segments, 2);
                if (segments.size() > 3)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresOneOrTwoArguments, msg::binary_source = "files"),
                        segments[3].first);
                }
                state->binary_cache_providers.insert("files");
            }
            else if (segments[0].second == "interactive")
            {
                if (segments.size() > 1)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresNoneArguments, msg::binary_source = "interactive"),
                        segments[1].first);
                }

                state->nuget_interactive = true;
            }
            else if (segments[0].second == "nugetconfig")
            {
                if (segments.size() < 2)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresSourceArgument, msg::binary_source = "nugetconfig"),
                        segments[0].first);
                }

                Path p = segments[1].second;
                if (!p.is_absolute())
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresAbsolutePath, msg::binary_source = "nugetconfig"),
                        segments[1].first);
                }

                handle_readwrite(state->configs_to_read, state->configs_to_write, std::move(p), segments, 2);
                if (segments.size() > 3)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresOneOrTwoArguments, msg::binary_source = "nugetconfig"),
                        segments[3].first);
                }
                state->binary_cache_providers.insert("nuget");
            }
            else if (segments[0].second == "nuget")
            {
                if (segments.size() < 2)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresSourceArgument, msg::binary_source = "nuget"),
                        segments[0].first);
                }

                auto&& p = segments[1].second;
                if (p.empty())
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresSourceArgument, msg::binary_source = "nuget"));
                }

                handle_readwrite(state->sources_to_read, state->sources_to_write, std::move(p), segments, 2);
                if (segments.size() > 3)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresOneOrTwoArguments, msg::binary_source = "nuget"),
                        segments[3].first);
                }
                state->binary_cache_providers.insert("nuget");
            }
            else if (segments[0].second == "nugettimeout")
            {
                if (segments.size() != 2)
                {
                    return add_error(msg::format(msgNuGetTimeoutExpectsSinglePositiveInteger));
                }

                long timeout = Strings::strto<long>(segments[1].second).value_or(-1);
                if (timeout <= 0)
                {
                    return add_error(msg::format(msgNuGetTimeoutExpectsSinglePositiveInteger));
                }

                state->nugettimeout = std::to_string(timeout);
                state->binary_cache_providers.insert("nuget");
            }
            else if (segments[0].second == "default")
            {
                if (segments.size() > 2)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresSingleArgument, msg::binary_source = "default"),
                        segments[0].first);
                }

                const auto& maybe_home = default_cache_path();
                if (!maybe_home)
                {
                    return add_error(LocalizedString{maybe_home.error()}, segments[0].first);
                }

                handle_readwrite(
                    state->archives_to_read, state->archives_to_write, Path(*maybe_home.get()), segments, 1);
                state->binary_cache_providers.insert("default");
            }
            else if (segments[0].second == "x-azblob")
            {
                // Scheme: x-azblob,<baseurl>,<sas>[,<readwrite>]
                if (segments.size() < 3)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresBaseUrlAndToken, msg::binary_source = "azblob"),
                        segments[0].first);
                }

                if (!check_azure_base_url(segments[1], "azblob"))
                {
                    return;
                }

                // <url>/{sha}.zip[?<sas>]
                AzCopyUrl p;
                p.url = segments[1].second;

                const auto& sas = segments[2].second;
                if (sas.empty() || Strings::starts_with(sas, "?"))
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresValidToken, msg::binary_source = "azblob"),
                                     segments[2].first);
                }
                state->secrets.push_back(sas);
                p.sas = sas;

                if (segments.size() > 4)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresTwoOrThreeArguments, msg::binary_source = "azblob"),
                        segments[4].first);
                }

                UrlTemplate url_template = {p.make_object_path("{sha}")};
                bool read = false, write = false;
                handle_readwrite(read, write, segments, 3);
                if (read) state->url_templates_to_get.push_back(url_template);
                auto headers = azure_blob_headers();
                url_template.headers.assign(headers.begin(), headers.end());
                if (write) state->azblob_templates_to_put.push_back(url_template);

                state->binary_cache_providers.insert("azblob");
            }
            else if (segments[0].second == "x-gcs")
            {
                // Scheme: x-gcs,<prefix>[,<readwrite>]
                if (segments.size() < 2)
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresPrefix, msg::binary_source = "gcs"),
                                     segments[0].first);
                }

                if (!Strings::starts_with(segments[1].second, "gs://"))
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresBaseUrl,
                                                 msg::base_url = "gs://",
                                                 msg::binary_source = "gcs"),
                                     segments[1].first);
                }

                if (segments.size() > 3)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresOneOrTwoArguments, msg::binary_source = "gcs"),
                        segments[3].first);
                }

                auto p = segments[1].second;
                if (p.back() != '/')
                {
                    p.push_back('/');
                }

                handle_readwrite(state->gcs_read_prefixes, state->gcs_write_prefixes, std::move(p), segments, 2);

                state->binary_cache_providers.insert("gcs");
            }
            else if (segments[0].second == "x-aws")
            {
                // Scheme: x-aws,<prefix>[,<readwrite>]
                if (segments.size() < 2)
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresPrefix, msg::binary_source = "aws"),
                                     segments[0].first);
                }

                if (!Strings::starts_with(segments[1].second, "s3://"))
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresBaseUrl,
                                                 msg::base_url = "s3://",
                                                 msg::binary_source = "aws"),
                                     segments[1].first);
                }

                if (segments.size() > 3)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresOneOrTwoArguments, msg::binary_source = "aws"),
                        segments[3].first);
                }

                auto p = segments[1].second;
                if (p.back() != '/')
                {
                    p.push_back('/');
                }

                handle_readwrite(state->aws_read_prefixes, state->aws_write_prefixes, std::move(p), segments, 2);

                state->binary_cache_providers.insert("aws");
            }
            else if (segments[0].second == "x-aws-config")
            {
                if (segments.size() != 2)
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresSingleStringArgument,
                                                 msg::binary_source = "x-aws-config"));
                }

                bool no_sign_request = false;
                if (segments[1].second == "no-sign-request")
                {
                    no_sign_request = true;
                }
                else
                {
                    return add_error(msg::format(msgInvalidArgument), segments[1].first);
                }

                state->aws_no_sign_request = no_sign_request;
                state->binary_cache_providers.insert("aws");
            }
            else if (segments[0].second == "x-cos")
            {
                // Scheme: x-cos,<prefix>[,<readwrite>]
                if (segments.size() < 2)
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresPrefix, msg::binary_source = "cos"),
                                     segments[0].first);
                }

                if (!Strings::starts_with(segments[1].second, "cos://"))
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresBaseUrl,
                                                 msg::base_url = "cos://",
                                                 msg::binary_source = "cos"),
                                     segments[1].first);
                }

                if (segments.size() > 3)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresOneOrTwoArguments, msg::binary_source = "cos"),
                        segments[3].first);
                }

                auto p = segments[1].second;
                if (p.back() != '/')
                {
                    p.push_back('/');
                }

                handle_readwrite(state->cos_read_prefixes, state->cos_write_prefixes, std::move(p), segments, 2);
                state->binary_cache_providers.insert("cos");
            }
            else if (segments[0].second == "x-gha")
            {
                add_warning(msg::format(msgGhaBinaryCacheDeprecated, msg::url = docs::binarycaching_url));
            }
            else if (segments[0].second == "http")
            {
                // Scheme: http,<url_template>[,<readwrite>[,<header>]]
                if (segments.size() < 2)
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresPrefix, msg::binary_source = "http"),
                                     segments[0].first);
                }

                if (!Strings::starts_with(segments[1].second, "http://") &&
                    !Strings::starts_with(segments[1].second, "https://"))
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresBaseUrl,
                                                 msg::base_url = "https://",
                                                 msg::binary_source = "http"),
                                     segments[1].first);
                }

                if (segments.size() > 4)
                {
                    return add_error(
                        msg::format(msgInvalidArgumentRequiresTwoOrThreeArguments, msg::binary_source = "http"),
                        segments[3].first);
                }

                UrlTemplate url_template{segments[1].second};
                if (auto err = url_template.valid(); !err.empty())
                {
                    return add_error(std::move(err), segments[1].first);
                }
                bool has_sha = false;
                bool has_other = false;
                api_stable_format(
                    null_diagnostic_context, url_template.url_template, [&](std::string&, StringView key) {
                        if (key == "sha")
                        {
                            has_sha = true;
                        }
                        else
                        {
                            has_other = true;
                        }

                        return true;
                    });
                if (!has_sha)
                {
                    if (has_other)
                    {
                        return add_error(msg::format(msgMissingShaVariable), segments[1].first);
                    }
                    if (url_template.url_template.back() != '/')
                    {
                        url_template.url_template.push_back('/');
                    }
                    url_template.url_template.append("{sha}.zip");
                }
                if (segments.size() == 4)
                {
                    url_template.headers.push_back(segments[3].second);
                }

                handle_readwrite(
                    state->url_templates_to_get, state->url_templates_to_put, std::move(url_template), segments, 2);
                state->binary_cache_providers.insert("http");
            }
            else if (segments[0].second == "x-az-universal")
            {
                // Scheme: x-az-universal,<organization>,<project>,<feed>[,<readwrite>]
                if (segments.size() < 4 || segments.size() > 5)
                {
                    return add_error(msg::format(msgInvalidArgumentRequiresFourOrFiveArguments,
                                                 msg::binary_source = "Universal Packages"));
                }
                AzureUpkgSource upkg_template{
                    segments[1].second,
                    segments[2].second,
                    segments[3].second,
                };

                state->binary_cache_providers.insert("upkg");
                handle_readwrite(
                    state->upkg_templates_to_get, state->upkg_templates_to_put, std::move(upkg_template), segments, 4);
            }
            else if (segments[0].second == "x-azcopy")
            {
                handle_azcopy_segments(segments);
            }
            else if (segments[0].second == "x-azcopy-sas")
            {
                handle_azcopy_sas_segments(segments);
            }
            else
            {
                return add_error(msg::format(msgUnknownBinaryProviderType), segments[0].first);
            }
        }
    };

    struct AssetSourcesState
    {
        bool cleared = false;
        bool block_origin = false;
        std::vector<std::string> url_templates_to_get;
        std::vector<std::string> azblob_templates_to_put;
        std::vector<std::string> secrets;
        Optional<std::string> script;

        void clear()
        {
            cleared = true;
            block_origin = false;
            url_templates_to_get.clear();
            azblob_templates_to_put.clear();
            secrets.clear();
            script.clear();
        }
    };

    struct AssetSourcesParser : ConfigSegmentsParser
    {
        AssetSourcesParser(StringView text, StringView origin, AssetSourcesState* state)
            : ConfigSegmentsParser(text, origin, {0, 0}), state(state)
        {
        }

        AssetSourcesState* state;

        void parse()
        {
            auto all_segments = parse_all_segments();
            for (auto&& x : all_segments)
            {
                if (messages().any_errors()) return;
                handle_segments(std::move(x));
            }
        }

        void handle_segments(std::vector<std::pair<SourceLoc, std::string>>&& segments)
        {
            Checks::check_exit(VCPKG_LINE_INFO, !segments.empty());

            if (segments[0].second == "x-block-origin")
            {
                if (segments.size() >= 2)
                {
                    return add_error(
                        msg::format(msgAssetCacheProviderAcceptsNoArguments, msg::value = "x-block-origin"),
                        segments[1].first);
                }

                state->block_origin = true;
            }
            else if (segments[0].second == "clear")
            {
                if (segments.size() >= 2)
                {
                    return add_error(msg::format(msgAssetCacheProviderAcceptsNoArguments, msg::value = "clear"),
                                     segments[1].first);
                }

                state->clear();
            }
            else if (segments[0].second == "x-azurl")
            {
                // Scheme: x-azurl,<baseurl>[,<sas>[,<readwrite>]]
                if (segments.size() < 2)
                {
                    return add_error(msg::format(msgAzUrlAssetCacheRequiresBaseUrl), segments[0].first);
                }

                if (segments.size() > 4)
                {
                    return add_error(msg::format(msgAzUrlAssetCacheRequiresLessThanFour), segments[4].first);
                }

                if (segments[1].second.empty())
                {
                    return add_error(msg::format(msgAzUrlAssetCacheRequiresBaseUrl), segments[1].first);
                }

                auto p = segments[1].second;
                if (p.back() != '/')
                {
                    p.push_back('/');
                }

                p.append("<SHA>");
                if (segments.size() > 2 && !segments[2].second.empty())
                {
                    if (!Strings::starts_with(segments[2].second, "?"))
                    {
                        p.push_back('?');
                    }
                    p.append(segments[2].second);
                    // Note: the download manager does not currently respect secrets
                    state->secrets.push_back(segments[2].second);
                }
                handle_readwrite(
                    state->url_templates_to_get, state->azblob_templates_to_put, std::move(p), segments, 3);
            }
            else if (segments[0].second == "x-script")
            {
                // Scheme: x-script,<script-template>
                if (segments.size() != 2)
                {
                    return add_error(msg::format(msgScriptAssetCacheRequiresScript), segments[0].first);
                }
                state->script = segments[1].second;
            }
            else
            {
                // Don't forget to update this message if new providers are added.
                return add_error(msg::format(msgUnexpectedAssetCacheProvider), segments[0].first);
            }
        }
    };
}

namespace vcpkg
{
    LocalizedString UrlTemplate::valid() const
    {
        SinkBufferedDiagnosticContext bdc{out_sink};
        std::vector<std::string> invalid_keys;
        auto result = api_stable_format(bdc, url_template, [&](std::string&, StringView key) {
            static constexpr StringLiteral valid_keys[] = {"name", "version", "sha", "triplet"};
            if (!Util::Vectors::contains(valid_keys, key))
            {
                invalid_keys.push_back(key.to_string());
            }

            return true;
        });

        if (!invalid_keys.empty())
        {
            bdc.report_error(msg::format(msgUnknownVariablesInTemplate,
                                         msg::value = url_template,
                                         msg::list = Strings::join(", ", invalid_keys)));
            result.clear();
        }

        if (result.has_value())
        {
            return {};
        }

        return LocalizedString::from_raw(std::move(bdc).to_string());
    }

    std::string UrlTemplate::instantiate_variables(const BinaryPackageReadInfo& info) const
    {
        return api_stable_format(console_diagnostic_context,
                                 url_template,
                                 [&](std::string& out, StringView key) {
                                     if (key == "version")
                                     {
                                         out += info.version.text;
                                     }
                                     else if (key == "name")
                                     {
                                         out += info.spec.name();
                                     }
                                     else if (key == "triplet")
                                     {
                                         out += info.spec.triplet().canonical_name();
                                     }
                                     else if (key == "sha")
                                     {
                                         out += info.package_abi;
                                     }
                                     else
                                     {
                                         Checks::unreachable(
                                             VCPKG_LINE_INFO,
                                             "used instantiate_variables without checking valid() first");
                                     };

                                     return true;
                                 })
            .value_or_exit(VCPKG_LINE_INFO);
    }

    std::string AzCopyUrl::make_object_path(const std::string& abi) const
    {
        const auto base_url = url.back() == '/' ? url : Strings::concat(url, "/");
        return sas.empty() ? Strings::concat(base_url, abi, ".zip") : Strings::concat(base_url, abi, ".zip?", sas);
    }

    std::string AzCopyUrl::make_container_path() const { return sas.empty() ? url : Strings::concat(url, "?", sas); }

    static NuGetRepoInfo get_nuget_repo_info_from_env(const VcpkgCmdArguments& args)
    {
        if (auto p = args.vcpkg_nuget_repository.get())
        {
            get_global_metrics_collector().track_define(DefineMetric::VcpkgNuGetRepository);
            return {*p};
        }

        auto maybe_gh_repo = get_environment_variable(EnvironmentVariableGitHubRepository);
        const auto pgh_repo = maybe_gh_repo.get();
        if (!pgh_repo || pgh_repo->empty())
        {
            return {};
        }

        auto maybe_gh_server = get_environment_variable(EnvironmentVariableGitHubServerUrl);
        const auto pgh_server = maybe_gh_server.get();
        if (!pgh_server || pgh_server->empty())
        {
            return {};
        }

        get_global_metrics_collector().track_define(DefineMetric::GitHubRepository);
        return {Strings::concat(*pgh_server, '/', *pgh_repo, ".git"),
                get_environment_variable(EnvironmentVariableGitHubRef).value_or(""),
                get_environment_variable(EnvironmentVariableGitHubSha).value_or("")};
    }

    void ReadOnlyBinaryCache::fetch(DiagnosticContext& context, const Filesystem& fs, View<InstallPlanAction> actions)
    {
        std::vector<const InstallPlanAction*> action_ptrs;
        std::vector<RestoreResult> restores;
        std::vector<CacheStatus*> statuses;
        for (auto&& provider : m_config.read)
        {
            action_ptrs.clear();
            restores.clear();
            statuses.clear();
            for (size_t i = 0; i < actions.size(); ++i)
            {
                if (auto abi = actions[i].package_abi())
                {
                    CacheStatus& status = m_status[*abi];
                    if (status.should_attempt_restore(provider.get()))
                    {
                        action_ptrs.push_back(&actions[i]);
                        restores.push_back(RestoreResult::unavailable);
                        statuses.push_back(&status);
                    }
                }
            }
            if (action_ptrs.empty()) continue;

            ElapsedTimer timer;
            provider->fetch(context, fs, action_ptrs, restores);
            size_t num_restored = 0;
            for (size_t i = 0; i < restores.size(); ++i)
            {
                if (restores[i] == RestoreResult::unavailable)
                {
                    statuses[i]->mark_unavailable(provider.get());
                }
                else
                {
                    statuses[i]->mark_restored();
                    ++num_restored;
                }
            }
            context.statusln(provider->restored_message(
                num_restored, timer.elapsed().as<std::chrono::high_resolution_clock::duration>()));
        }
    }

    bool ReadOnlyBinaryCache::is_restored(const InstallPlanAction& action) const
    {
        if (auto abi = action.package_abi())
        {
            auto it = m_status.find(*abi);
            if (it != m_status.end()) return it->second.is_restored();
        }
        return false;
    }

    void ReadOnlyBinaryCache::install_read_provider(std::unique_ptr<IReadBinaryProvider>&& provider)
    {
        m_config.read.push_back(std::move(provider));
    }

    void ReadOnlyBinaryCache::mark_all_unrestored()
    {
        for (auto& entry : m_status)
        {
            entry.second.mark_unrestored();
        }
    }

    std::vector<CacheAvailability> ReadOnlyBinaryCache::precheck(DiagnosticContext& context,
                                                                 const Filesystem& fs,
                                                                 View<const InstallPlanAction*> actions)
    {
        const std::vector<CacheStatus*> statuses = Util::fmap(actions, [this](const InstallPlanAction* action) {
            Checks::check_exit(VCPKG_LINE_INFO, action);
            return &m_status[action->package_abi_or_exit(VCPKG_LINE_INFO)];
        });

        std::vector<const InstallPlanAction*> action_ptrs;
        std::vector<CacheAvailability> cache_result;
        std::vector<size_t> indexes;
        for (auto&& provider : m_config.read)
        {
            action_ptrs.clear();
            cache_result.clear();
            indexes.clear();
            for (size_t i = 0; i < actions.size(); ++i)
            {
                if (statuses[i]->should_attempt_precheck(provider.get()))
                {
                    action_ptrs.push_back(actions[i]);
                    cache_result.push_back(CacheAvailability::unknown);
                    indexes.push_back(i);
                }
            }
            if (action_ptrs.empty()) continue;

            provider->precheck(context, fs, action_ptrs, cache_result);

            for (size_t i = 0; i < action_ptrs.size(); ++i)
            {
                if (cache_result[i] == CacheAvailability::available)
                {
                    statuses[indexes[i]]->mark_available(provider.get());
                }
                else if (cache_result[i] == CacheAvailability::unavailable)
                {
                    statuses[indexes[i]]->mark_unavailable(provider.get());
                }
            }
        }

        return Util::fmap(statuses, [](CacheStatus* s) {
            return s->get_available_provider() ? CacheAvailability::available : CacheAvailability::unavailable;
        });
    }

    void BinaryCacheSynchronizer::add_submitted() noexcept
    {
        // This can set the unused bit but if that happens we are terminating anyway.
        if ((m_state.fetch_add(1, std::memory_order_acq_rel) & SubmittedMask) == SubmittedMask)
        {
            Checks::unreachable(VCPKG_LINE_INFO, "Maximum job count exceeded");
        }
    }

    BinaryCacheSyncState BinaryCacheSynchronizer::fetch_add_completed() noexcept
    {
        auto old = m_state.load(std::memory_order_acquire);
        backing_uint_t local;
        do
        {
            local = old;
            if ((local & CompletedMask) == CompletedMask)
            {
                Checks::unreachable(VCPKG_LINE_INFO, "Maximum job count exceeded");
            }

            local += OneCompleted;
        } while (!m_state.compare_exchange_weak(old, local, std::memory_order_acq_rel));

        BinaryCacheSyncState result;
        result.jobs_submitted = local & SubmittedMask;
        result.jobs_completed = (local & CompletedMask) >> UpperShift;
        result.submission_complete = (local & SubmissionCompleteBit) != 0;
        return result;
    }

    BinaryCacheSynchronizer::counter_uint_t BinaryCacheSynchronizer::
        fetch_incomplete_mark_submission_complete() noexcept
    {
        auto old = m_state.load(std::memory_order_acquire);
        backing_uint_t local;
        BinaryCacheSynchronizer::counter_uint_t submitted;
        do
        {
            local = old;

            // Remove completions from the submission counter so that the (X/Y) console
            // output is prettier.
            submitted = local & SubmittedMask;
            auto completed = (local & CompletedMask) >> UpperShift;
            if (completed >= submitted)
            {
                local = SubmissionCompleteBit;
            }
            else
            {
                local = (submitted - completed) | SubmissionCompleteBit;
            }
        } while (!m_state.compare_exchange_weak(old, local, std::memory_order_acq_rel));
        auto state = m_state.fetch_or(SubmissionCompleteBit, std::memory_order_acq_rel);

        return (state & SubmittedMask) - ((state & CompletedMask) >> UpperShift);
    }

    bool BinaryCache::install_providers(DiagnosticContext& context,
                                        const VcpkgCmdArguments& args,
                                        const VcpkgPaths& paths)
    {
        if (!args.parse_binary_cache_compression_level(context, m_compression_level))
        {
            return false;
        }

        auto& fs = paths.get_filesystem();
        auto& tools = paths.get_tool_cache();
        if (args.binary_caching_enabled())
        {
            if (Debug::g_debugging)
            {
                const auto& maybe_cachepath = default_cache_path();
                if (const auto cachepath = maybe_cachepath.get())
                {
                    Debug::print("Default binary cache path is: ", *cachepath, '\n');
                }
                else
                {
                    Debug::print("No binary cache path. Reason: ", maybe_cachepath.error(), '\n');
                }
            }

            if (args.env_binary_sources.has_value())
            {
                get_global_metrics_collector().track_define(DefineMetric::VcpkgBinarySources);
            }

            if (args.cli_binary_sources.size() != 0)
            {
                get_global_metrics_collector().track_define(DefineMetric::BinaryCachingSource);
            }

            auto sRawHolder =
                parse_binary_provider_configs(args.env_binary_sources.value_or(""), args.cli_binary_sources);
            if (!sRawHolder)
            {
                context.report_error(std::move(sRawHolder).error());
                return false;
            }
            auto& s = *sRawHolder.get();

            static const std::map<StringLiteral, DefineMetric> metric_names{
                {"aws", DefineMetric::BinaryCachingAws},
                {"azblob", DefineMetric::BinaryCachingAzBlob},
                {"azcopy", DefineMetric::BinaryCachingAzCopy},
                {"azcopy-sas", DefineMetric::BinaryCachingAzCopySas},
                {"cos", DefineMetric::BinaryCachingCos},
                {"default", DefineMetric::BinaryCachingDefault},
                {"files", DefineMetric::BinaryCachingFiles},
                {"gcs", DefineMetric::BinaryCachingGcs},
                {"http", DefineMetric::BinaryCachingHttp},
                {"nuget", DefineMetric::BinaryCachingNuGet},
                {"upkg", DefineMetric::BinaryCachingUpkg},
            };

            MetricsSubmission metrics;
            for (const auto& cache_provider : s.binary_cache_providers)
            {
                auto it = metric_names.find(cache_provider);
                if (it != metric_names.end())
                {
                    metrics.track_define(it->second);
                }
            }

            get_global_metrics_collector().track_submission(std::move(metrics));

            s.nuget_prefix = args.nuget_id_prefix.value_or("");
            if (!s.nuget_prefix.empty()) s.nuget_prefix.push_back('_');
            m_config.nuget_prefix = s.nuget_prefix;

            s.use_nuget_cache = args.use_nuget_cache.value_or(false);

            m_config.nuget_repo = get_nuget_repo_info_from_env(args);

            const auto& buildtrees = paths.buildtrees();

            m_config.nuget_prefix = s.nuget_prefix;

            std::shared_ptr<const GcsStorageTool> gcs_tool;
            if (!s.gcs_read_prefixes.empty() || !s.gcs_write_prefixes.empty())
            {
                if (auto gcs_tool_path = tools.get_tool_path(context, fs, Tools::GSUTIL))
                {
                    gcs_tool = std::make_shared<GcsStorageTool>(*gcs_tool_path);
                }
                else
                {
                    return false;
                }
            }
            std::shared_ptr<const AwsStorageTool> aws_tool;
            if (!s.aws_read_prefixes.empty() || !s.aws_write_prefixes.empty())
            {
                if (auto aws_tool_path = tools.get_tool_path(context, fs, Tools::AWSCLI))
                {
                    aws_tool = std::make_shared<AwsStorageTool>(*aws_tool_path, s.aws_no_sign_request);
                }
                else
                {
                    return false;
                }
            }
            std::shared_ptr<const CosStorageTool> cos_tool;
            if (!s.cos_read_prefixes.empty() || !s.cos_write_prefixes.empty())
            {
                if (auto cos_tool_path = tools.get_tool_path(context, fs, Tools::COSCLI))
                {
                    cos_tool = std::make_shared<CosStorageTool>(*cos_tool_path);
                }
                else
                {
                    return false;
                }
            }
            Path azcopy_tool;
            if (!s.azcopy_read_templates.empty() || !s.azcopy_write_templates.empty())
            {
                if (auto tool = tools.get_tool_path(context, fs, Tools::AZCOPY))
                {
                    azcopy_tool = *tool;
                }
                else
                {
                    return false;
                }
            }

            if (!s.archives_to_read.empty() || !s.url_templates_to_get.empty() || !s.gcs_read_prefixes.empty() ||
                !s.aws_read_prefixes.empty() || !s.cos_read_prefixes.empty() || !s.upkg_templates_to_get.empty() ||
                !s.azcopy_read_templates.empty())
            {
                ZipTool zip_tool;
                if (!zip_tool.setup(context, fs, tools))
                {
                    return false;
                }

                for (auto&& dir : s.archives_to_read)
                {
                    m_config.read.push_back(std::make_unique<FilesReadBinaryProvider>(zip_tool, std::move(dir)));
                }

                for (auto&& url : s.url_templates_to_get)
                {
                    m_config.read.push_back(
                        std::make_unique<HttpGetBinaryProvider>(zip_tool, buildtrees, std::move(url), s.secrets));
                }

                for (auto&& prefix : s.gcs_read_prefixes)
                {
                    m_config.read.push_back(
                        std::make_unique<ObjectStorageProvider>(zip_tool, buildtrees, std::move(prefix), gcs_tool));
                }

                for (auto&& prefix : s.aws_read_prefixes)
                {
                    m_config.read.push_back(
                        std::make_unique<ObjectStorageProvider>(zip_tool, buildtrees, std::move(prefix), aws_tool));
                }

                for (auto&& prefix : s.cos_read_prefixes)
                {
                    m_config.read.push_back(
                        std::make_unique<ObjectStorageProvider>(zip_tool, buildtrees, std::move(prefix), cos_tool));
                }

                if (!s.upkg_templates_to_get.empty())
                {
                    if (const auto* azcli_tool = tools.get_tool_path(context, fs, Tools::AZCLI))
                    {
                        for (auto&& src : s.upkg_templates_to_get)
                        {
                            m_config.read.push_back(std::make_unique<AzureUpkgGetBinaryProvider>(
                                zip_tool, *azcli_tool, std::move(src), buildtrees));
                        }
                    }
                    else
                    {
                        return false;
                    }
                }

                for (auto&& prefix : s.azcopy_read_templates)
                {
                    m_config.read.push_back(
                        std::make_unique<AzCopyStorageProvider>(zip_tool, buildtrees, std::move(prefix), azcopy_tool));
                }
            }
            if (!s.upkg_templates_to_put.empty())
            {
                if (const auto* azcli_tool = tools.get_tool_path(context, fs, Tools::AZCLI))
                {
                    m_config.write.push_back(
                        std::make_unique<AzureUpkgPutBinaryProvider>(*azcli_tool, std::move(s.upkg_templates_to_put)));
                }
                else
                {
                    return false;
                }
            }
            if (!s.archives_to_write.empty())
            {
                m_config.write.push_back(std::make_unique<FilesWriteBinaryProvider>(std::move(s.archives_to_write)));
            }
            if (!s.azblob_templates_to_put.empty())
            {
                m_config.write.push_back(
                    std::make_unique<AzureBlobPutBinaryProvider>(std::move(s.azblob_templates_to_put), s.secrets));
            }
            if (!s.url_templates_to_put.empty())
            {
                m_config.write.push_back(
                    std::make_unique<HTTPPutBinaryProvider>(std::move(s.url_templates_to_put), s.secrets));
            }
            if (!s.gcs_write_prefixes.empty())
            {
                m_config.write.push_back(
                    std::make_unique<ObjectStoragePushProvider>(std::move(s.gcs_write_prefixes), gcs_tool));
            }
            if (!s.aws_write_prefixes.empty())
            {
                m_config.write.push_back(
                    std::make_unique<ObjectStoragePushProvider>(std::move(s.aws_write_prefixes), aws_tool));
            }
            if (!s.cos_write_prefixes.empty())
            {
                m_config.write.push_back(
                    std::make_unique<ObjectStoragePushProvider>(std::move(s.cos_write_prefixes), cos_tool));
            }

            if (!s.sources_to_read.empty() || !s.configs_to_read.empty() || !s.sources_to_write.empty() ||
                !s.configs_to_write.empty())
            {
                auto maybe_nuget_tools = get_nuget_tool_tools(context, fs, tools);
                if (auto* nuget_tools = maybe_nuget_tools.get())
                {
                    NugetBaseBinaryProvider nuget_base(
                        NuGetTool(std::move(*nuget_tools), s), paths.packages(), buildtrees, s.nuget_prefix);
                    if (!s.sources_to_read.empty())
                        m_config.read.push_back(std::make_unique<NugetReadBinaryProvider>(
                            nuget_base, nuget_sources_arg(s.sources_to_read)));
                    for (auto&& config : s.configs_to_read)
                        m_config.read.push_back(
                            std::make_unique<NugetReadBinaryProvider>(nuget_base, nuget_configfile_arg(config)));
                    if (!s.sources_to_write.empty() || !s.configs_to_write.empty())
                    {
                        m_config.write.push_back(std::make_unique<NugetBinaryPushProvider>(
                            nuget_base, std::move(s.sources_to_write), std::move(s.configs_to_write)));
                    }
                }
                else
                {
                    return false;
                }
            }

            if (!s.azcopy_write_templates.empty())
            {
                m_config.write.push_back(
                    std::make_unique<AzCopyStoragePushProvider>(std::move(s.azcopy_write_templates), azcopy_tool));
            }
        }

        m_needs_nuspec_data = Util::any_of(m_config.write, [](auto&& p) { return p->needs_nuspec_data(); });
        m_needs_zip_file = Util::any_of(m_config.write, [](auto&& p) { return p->needs_zip_file(); });
        if (m_needs_zip_file)
        {
            if (!m_zip_tool.setup(context, fs, tools))
            {
                return false;
            }
        }

        return true;
    }
    BinaryCache::BinaryCache(const Filesystem& fs) : BinaryCache(fs, stdout_sink) { }
    BinaryCache::BinaryCache(const Filesystem& fs, MessageSink& message_sink)
        : m_fs(fs), m_bg_msg_sink(message_sink), m_push_thread(&BinaryCache::push_thread_main, this)
    {
    }
    BinaryCache::~BinaryCache() { wait_for_async_complete_and_join(); }

    void BinaryCache::push_success(CleanPackages clean_packages, const InstallPlanAction& action)
    {
        if (auto abi = action.package_abi())
        {
            bool restored;
            auto it = m_status.find(*abi);
            if (it == m_status.end())
            {
                restored = false;
            }
            else
            {
                restored = it->second.is_restored();

                // Purge all status information on push_success (cache invalidation)
                // - push_success may delete packages/ (invalidate restore)
                // - push_success may make the package available from providers (invalidate unavailable)
                m_status.erase(it);
            }

            if (!restored && !m_config.write.empty())
            {
                ElapsedTimer timer;
                BinaryPackageWriteInfo request{action};

                if (m_needs_nuspec_data)
                {
                    request.nuspec =
                        generate_nuspec(request.package_dir, action, m_config.nuget_prefix, m_config.nuget_repo);
                }

                if (m_config.write.size() == 1)
                {
                    request.unique_write_provider = true;
                }

                m_synchronizer.add_submitted();
                msg::println(msg::format(msgSubmittingBinaryCacheBackground,
                                         msg::spec = action.display_name(),
                                         msg::count = m_config.write.size()));
                m_actions_to_push.push(ActionToPush{std::move(request), clean_packages});
                return;
            }
        }

        if (clean_packages == CleanPackages::Yes)
        {
            m_fs.remove_all(action.package_dir, VCPKG_LINE_INFO);
        }
    }

    void BinaryCache::print_updates() { m_bg_msg_sink.print_published(); }

    void BinaryCache::wait_for_async_complete_and_join()
    {
        m_bg_msg_sink.print_published();
        auto incomplete_count = m_synchronizer.fetch_incomplete_mark_submission_complete();
        if (incomplete_count != 0)
        {
            msg::println(msgWaitUntilPackagesUploaded, msg::count = incomplete_count);
        }

        m_bg_msg_sink.publish_directly_to_out_sink();
        m_actions_to_push.stop();
        if (m_push_thread.joinable())
        {
            m_push_thread.join();
        }
    }

    void BinaryCache::push_thread_main()
    {
        std::vector<ActionToPush> my_tasks;
        PrintingDiagnosticContext pdc{m_bg_msg_sink};
        WarningDiagnosticContext wdc{pdc};
        while (m_actions_to_push.get_work(my_tasks))
        {
            for (auto& action_to_push : my_tasks)
            {
                ElapsedTimer timer;
                if (m_needs_zip_file)
                {
                    Path zip_path = action_to_push.request.package_dir + ".zip";
                    if (m_zip_tool.compress_directory_to_zip(
                            pdc, m_fs, action_to_push.request.package_dir, zip_path, m_compression_level))
                    {
                        action_to_push.request.zip_path = std::move(zip_path);
                    }
                }

                size_t num_destinations = 0;
                for (auto&& provider : m_config.write)
                {
                    if (!provider->needs_zip_file() || action_to_push.request.zip_path.has_value())
                    {
                        BinaryCacheUploadDiagnosticContext upload_context{pdc};
                        num_destinations += provider->push_success(upload_context, m_fs, action_to_push.request);
                    }
                }

                if (action_to_push.request.zip_path)
                {
                    (void)m_fs.remove(wdc, *action_to_push.request.zip_path.get());
                }

                if (action_to_push.clean_after_push == CleanPackages::Yes)
                {
                    (void)m_fs.remove_all(wdc, action_to_push.request.package_dir);
                }

                auto sync_state = m_synchronizer.fetch_add_completed();
                auto message = msg::format(msgSubmittingBinaryCacheComplete,
                                           msg::spec = action_to_push.request.display_name,
                                           msg::count = num_destinations,
                                           msg::elapsed = timer.elapsed());
                if (sync_state.submission_complete)
                {
                    message.append_raw(fmt::format(" ({}/{})", sync_state.jobs_completed, sync_state.jobs_submitted));
                }

                m_bg_msg_sink.println(message);
            }
        }
    }

    bool CacheStatus::should_attempt_precheck(const IReadBinaryProvider* sender) const noexcept
    {
        switch (m_status)
        {
            case CacheStatusState::unknown: return !Util::Vectors::contains(m_known_unavailable_providers, sender);
            case CacheStatusState::available: return false;
            case CacheStatusState::restored: return false;
            default: Checks::unreachable(VCPKG_LINE_INFO);
        }
    }

    bool CacheStatus::should_attempt_restore(const IReadBinaryProvider* sender) const noexcept
    {
        switch (m_status)
        {
            case CacheStatusState::unknown: return !Util::Vectors::contains(m_known_unavailable_providers, sender);
            case CacheStatusState::available: return m_available_provider == sender;
            case CacheStatusState::restored: return false;
            default: Checks::unreachable(VCPKG_LINE_INFO);
        }
    }

    bool CacheStatus::is_unavailable(const IReadBinaryProvider* sender) const noexcept
    {
        return Util::Vectors::contains(m_known_unavailable_providers, sender);
    }

    bool CacheStatus::is_restored() const noexcept { return m_status == CacheStatusState::restored; }

    void CacheStatus::mark_unavailable(const IReadBinaryProvider* sender)
    {
        if (!Util::Vectors::contains(m_known_unavailable_providers, sender))
        {
            m_known_unavailable_providers.push_back(sender);
        }
    }
    void CacheStatus::mark_available(const IReadBinaryProvider* sender) noexcept
    {
        switch (m_status)
        {
            case CacheStatusState::unknown:
                m_status = CacheStatusState::available;
                m_available_provider = sender;
                break;
            case CacheStatusState::available:
            case CacheStatusState::restored: break;
            default: Checks::unreachable(VCPKG_LINE_INFO);
        }
    }

    void CacheStatus::mark_restored() noexcept
    {
        switch (m_status)
        {
            case CacheStatusState::unknown: m_known_unavailable_providers.clear(); [[fallthrough]];
            case CacheStatusState::available: m_status = CacheStatusState::restored; break;
            case CacheStatusState::restored: break;
            default: Checks::unreachable(VCPKG_LINE_INFO);
        }
    }

    void CacheStatus::mark_unrestored() noexcept
    {
        if (m_status == CacheStatusState::restored)
        {
            m_status = CacheStatusState::available;
        }
    }

    const IReadBinaryProvider* CacheStatus::get_available_provider() const noexcept
    {
        switch (m_status)
        {
            case CacheStatusState::available: return m_available_provider;
            case CacheStatusState::unknown:
            case CacheStatusState::restored: return nullptr;
            default: Checks::unreachable(VCPKG_LINE_INFO);
        }
    }

    void BinaryConfigParserState::clear()
    {
        *this = BinaryConfigParserState();
        binary_cache_providers.insert("clear");
    }

    BinaryPackageReadInfo::BinaryPackageReadInfo(const InstallPlanAction& action)
        : package_abi(action.package_abi_or_exit(VCPKG_LINE_INFO))
        , spec(action.spec)
        , display_name(action.display_name())
        , version(action.version)
        , package_dir(action.package_dir)
    {
    }
}

ExpectedL<AssetCachingSettings> vcpkg::parse_download_configuration(const Optional<std::string>& arg)
{
    AssetCachingSettings result;
    if (!arg || arg.get()->empty()) return result;

    get_global_metrics_collector().track_define(DefineMetric::AssetSource);

    AssetSourcesState s;
    const auto source = format_environment_variable(EnvironmentVariableXVcpkgAssetSources);
    AssetSourcesParser parser(*arg.get(), source, &s);
    parser.parse();
    if (parser.messages().any_errors())
    {
        auto&& messages = std::move(parser).extract_messages();
        messages.add_line(DiagnosticLine{DiagKind::Note, msg::format(msgSeeURL, msg::url = docs::assetcaching_url)});
        return messages.join();
    }

    if (s.azblob_templates_to_put.size() > 1)
    {
        return msg::format_error(msgAMaximumOfOneAssetWriteUrlCanBeSpecified)
            .append_raw('\n')
            .append_raw(NotePrefix)
            .append(msgSeeURL, msg::url = docs::assetcaching_url);
    }
    if (s.url_templates_to_get.size() > 1)
    {
        return msg::format_error(msgAMaximumOfOneAssetReadUrlCanBeSpecified)
            .append_raw('\n')
            .append_raw(NotePrefix)
            .append(msgSeeURL, msg::url = docs::assetcaching_url);
    }

    if (!s.url_templates_to_get.empty())
    {
        result.m_read_url_template = std::move(s.url_templates_to_get.back());
    }

    if (!s.azblob_templates_to_put.empty())
    {
        result.m_write_url_template = std::move(s.azblob_templates_to_put.back());
        auto v = azure_blob_headers();
        result.m_write_headers.assign(v.begin(), v.end());
    }

    result.m_secrets = std::move(s.secrets);
    result.m_block_origin = s.block_origin;
    result.m_script = std::move(s.script);
    return result;
}

ExpectedL<BinaryConfigParserState> vcpkg::parse_binary_provider_configs(const std::string& env_string,
                                                                        View<std::string> args)
{
    BinaryConfigParserState s;

    BinaryConfigParser default_parser("default,readwrite", "<defaults>", &s);
    default_parser.parse();
    if (default_parser.messages().any_errors())
    {
        return default_parser.messages().join();
    }

    for (const auto& line : default_parser.messages().lines())
    {
        line.print_to(out_sink);
    }

    // must live until the end of the function due to StringView in BinaryConfigParser
    const auto source = format_environment_variable("VCPKG_BINARY_SOURCES");
    BinaryConfigParser env_parser(env_string, source, &s);
    env_parser.parse();
    if (env_parser.messages().any_errors())
    {
        return env_parser.messages().join();
    }

    for (const auto& line : env_parser.messages().lines())
    {
        line.print_to(out_sink);
    }

    for (auto&& arg : args)
    {
        BinaryConfigParser arg_parser(arg, nullopt, &s);
        arg_parser.parse();
        if (arg_parser.messages().any_errors())
        {
            return arg_parser.messages().join();
        }

        for (const auto& line : arg_parser.messages().lines())
        {
            line.print_to(out_sink);
        }
    }

    return s;
}

std::string vcpkg::format_version_for_feedref(StringView version_text, StringView abi_tag)
{
    // this cannot use DotVersion::try_parse or DateVersion::try_parse,
    // since this is a subtly different algorithm
    // and ignores random extra stuff from the end

    ParsedExternalVersion parsed_version;
    if (try_extract_external_date_version(parsed_version, version_text))
    {
        parsed_version.normalize();
        return fmt::format(
            "{}.{}.{}-vcpkg{}", parsed_version.major, parsed_version.minor, parsed_version.patch, abi_tag);
    }

    if (!version_text.empty() && version_text[0] == 'v')
    {
        version_text = version_text.substr(1);
    }
    if (try_extract_external_dot_version(parsed_version, version_text))
    {
        parsed_version.normalize();
        return fmt::format(
            "{}.{}.{}-vcpkg{}", parsed_version.major, parsed_version.minor, parsed_version.patch, abi_tag);
    }

    return Strings::concat("0.0.0-vcpkg", abi_tag);
}

std::string vcpkg::generate_nuspec(const Path& package_dir,
                                   const InstallPlanAction& action,
                                   StringView id_prefix,
                                   const NuGetRepoInfo& rinfo)
{
    auto& spec = action.spec;
    auto& scf = *action.source_control_file_and_location().source_control_file;
    auto& version = scf.core_paragraph->version;
    const auto& abi_info = action.abi_info.value_or_exit(VCPKG_LINE_INFO);
    Checks::check_exit(VCPKG_LINE_INFO, abi_info.compiler_info != nullptr);
    const auto& compiler_info = *abi_info.compiler_info;
    Checks::check_exit(VCPKG_LINE_INFO, abi_info.triplet_abi != nullptr);
    auto ref = make_nugetref(action, id_prefix);
    std::string description =
        Strings::concat("NOT FOR DIRECT USE. Automatically generated cache package.\n\n",
                        Strings::join("\n    ", scf.core_paragraph->description),
                        "\n\nVersion: ",
                        version,
                        "\nTriplet: ",
                        spec.triplet().to_string(),
                        "\nCXX Compiler id: ",
                        compiler_info.id,
                        "\nCXX Compiler version: ",
                        compiler_info.version,
                        "\nTriplet/Compiler hash: ",
                        *abi_info.triplet_abi,
                        "\nFeatures:",
                        Strings::join(",", action.feature_list, [](const std::string& s) { return " " + s; }),
                        "\nDependencies:\n");

    for (auto&& dep : action.package_dependencies)
    {
        Strings::append(description, "    ", dep.name(), '\n');
    }

    XmlSerializer xml;
    xml.open_tag("package").line_break();
    xml.open_tag("metadata").line_break();
    xml.simple_tag("id", ref.id).line_break();
    xml.simple_tag("version", ref.version).line_break();
    if (!scf.core_paragraph->homepage.empty())
    {
        xml.simple_tag("projectUrl", scf.core_paragraph->homepage);
    }

    xml.simple_tag("authors", "vcpkg").line_break();
    xml.simple_tag("description", description).line_break();
    xml.open_tag("packageTypes");
    xml.start_complex_open_tag("packageType").text_attr("name", "vcpkg").finish_self_closing_complex_tag();
    xml.close_tag("packageTypes").line_break();
    if (!rinfo.repo.empty())
    {
        xml.start_complex_open_tag("repository").text_attr("type", "git").text_attr("url", rinfo.repo);
        if (!rinfo.branch.empty())
        {
            xml.text_attr("branch", rinfo.branch);
        }

        if (!rinfo.commit.empty())
        {
            xml.text_attr("commit", rinfo.commit);
        }

        xml.finish_self_closing_complex_tag().line_break();
    }

    xml.close_tag("metadata").line_break();
    xml.open_tag("files");
    xml.start_complex_open_tag("file")
        .text_attr("src", package_dir / "**")
        .text_attr("target", "")
        .finish_self_closing_complex_tag();
    xml.close_tag("files").line_break();
    xml.close_tag("package").line_break();
    return std::move(xml.buf);
}

LocalizedString vcpkg::format_help_topic_asset_caching()
{
    HelpTableFormatter table;
    table.format("clear", msg::format(msgHelpCachingClear));
    table.format("x-azurl,<url>[,<sas>[,<rw>]]", msg::format(msgHelpAssetCachingAzUrl));
    table.format("x-script,<template>", msg::format(msgHelpAssetCachingScript));
    table.format("x-block-origin", msg::format(msgHelpAssetCachingBlockOrigin));
    return msg::format(msgHelpAssetCaching)
        .append_raw('\n')
        .append_raw(table.m_str)
        .append_raw('\n')
        .append(msgExtendedDocumentationAtUrl, msg::url = docs::assetcaching_url);
}

LocalizedString vcpkg::format_help_topic_binary_caching()
{
    HelpTableFormatter table;

    // General sources:
    table.format("clear", msg::format(msgHelpCachingClear));
    const auto& maybe_cachepath = default_cache_path();
    if (auto p = maybe_cachepath.get())
    {
        table.format("default[,<rw>]", msg::format(msgHelpBinaryCachingDefaults, msg::path = *p));
    }
    else
    {
        table.format("default[,<rw>]", msg::format(msgHelpBinaryCachingDefaultsError));
    }

    table.format("files,<path>[,<rw>]", msg::format(msgHelpBinaryCachingFiles));
    table.format("http,<url_template>[,<rw>[,<header>]]", msg::format(msgHelpBinaryCachingHttp));
    table.format("x-azblob,<url>,<sas>[,<rw>]", msg::format(msgHelpBinaryCachingAzBlob));
    table.format("x-gcs,<prefix>[,<rw>]", msg::format(msgHelpBinaryCachingGcs));
    table.format("x-cos,<prefix>[,<rw>]", msg::format(msgHelpBinaryCachingCos));
    table.format("x-az-universal,<organization>,<project>,<feed>[,<rw>]", msg::format(msgHelpBinaryCachingAzUpkg));
    table.blank();

    // NuGet sources:
    table.header(msg::format(msgHelpBinaryCachingNuGetHeader));
    table.format("nuget,<uri>[,<rw>]", msg::format(msgHelpBinaryCachingNuGet));
    table.format("nugetconfig,<path>[,<rw>]", msg::format(msgHelpBinaryCachingNuGetConfig));
    table.format("nugettimeout,<seconds>", msg::format(msgHelpBinaryCachingNuGetTimeout));
    table.format("interactive", msg::format(msgHelpBinaryCachingNuGetInteractive));
    table.text(msg::format(msgHelpBinaryCachingNuGetFooter), 2);
    table.text("\n<repository type=\"git\" url=\"${VCPKG_NUGET_REPOSITORY}\"/>\n"
               "<repository type=\"git\"\n"
               "            url=\"${GITHUB_SERVER_URL}/${GITHUB_REPOSITORY}.git\"\n"
               "            branch=\"${GITHUB_REF}\"\n"
               "            commit=\"${GITHUB_SHA}\"/>",
               4);
    table.blank();

    // AWS sources:
    table.blank();
    table.header(msg::format(msgHelpBinaryCachingAwsHeader));
    table.format("x-aws,<prefix>[,<rw>]", msg::format(msgHelpBinaryCachingAws));
    table.format("x-aws-config,<parameter>", msg::format(msgHelpBinaryCachingAwsConfig));

    return msg::format(msgHelpBinaryCaching)
        .append_raw('\n')
        .append_raw(table.m_str)
        .append_raw('\n')
        .append(msgExtendedDocumentationAtUrl, msg::url = docs::binarycaching_url);
}

std::string vcpkg::generate_nuget_packages_config(const ActionPlan& plan, StringView prefix)
{
    XmlSerializer xml;
    xml.emit_declaration().line_break();
    xml.open_tag("packages").line_break();
    for (auto&& action : plan.install_actions)
    {
        auto ref = make_nugetref(action, prefix);
        xml.start_complex_open_tag("package")
            .text_attr("id", ref.id)
            .text_attr("version", ref.version)
            .finish_self_closing_complex_tag()
            .line_break();
    }

    xml.close_tag("packages").line_break();
    return std::move(xml.buf);
}

FeedReference vcpkg::make_nugetref(const InstallPlanAction& action, StringView prefix)
{
    return ::make_feedref(
        action.spec, action.version, action.abi_info.value_or_exit(VCPKG_LINE_INFO).package_abi, prefix);
}

std::vector<std::vector<std::string>> vcpkg::batch_command_arguments_with_fixed_length(
    const std::vector<std::string>& entries,
    const std::size_t reserved_len,
    const std::size_t max_len,
    const std::size_t fixed_len,
    const std::size_t separator_len)
{
    const auto available_len = static_cast<ptrdiff_t>(max_len) - reserved_len;

    // Not enough space for even one entry
    if (available_len < fixed_len) return {};

    const size_t entries_per_batch = 1 + (available_len - fixed_len) / (fixed_len + separator_len);

    auto first = entries.begin();
    const auto last = entries.end();
    std::vector<std::vector<std::string>> batches;
    while (first != last)
    {
        auto end_of_batch = first + std::min(static_cast<size_t>(last - first), entries_per_batch);
        batches.emplace_back(first, end_of_batch);
        first = end_of_batch;
    }
    return batches;
}
