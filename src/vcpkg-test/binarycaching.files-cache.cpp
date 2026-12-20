#include <vcpkg-test/util.h>

#include <vcpkg/base/chrono.h>
#include <vcpkg/base/diagnostics.h>
#include <vcpkg/base/files.h>
#include <vcpkg/base/json.h>
#include <vcpkg/base/message_sinks.h>

#include <vcpkg/binarycaching.files-cache.h>

#include <chrono>

using namespace vcpkg;
using vcpkg::Test::base_temporary_directory;

namespace
{
    using DeletePolicy = FilesCacheSettings::DeletePolicy;

    Optional<FilesCacheSettings> parse(StringView text, SinkBufferedDiagnosticContext& context)
    {
        return parse_files_cache_settings(context, text, "settings.json");
    }

    Optional<FilesCacheSettings> parse(StringView text)
    {
        SinkBufferedDiagnosticContext context{null_sink};
        return parse(text, context);
    }

    // Distinct ABIs with distinct prefixes
    std::string make_abi(int n) { return fmt::format("{:02x}{:062x}", n, n); }

    struct TestCache
    {
        explicit TestCache(StringView name) : root(base_temporary_directory() / name)
        {
            real_filesystem.remove_all(root, VCPKG_LINE_INFO);
            real_filesystem.create_directories(root, VCPKG_LINE_INFO);
        }

        ~TestCache() { real_filesystem.remove_all(root, IgnoreErrors{}); }

        void write_settings(StringView json) const
        {
            real_filesystem.write_contents(root / "settings.json", json, VCPKG_LINE_INFO);
        }

        // Creates an archive of size bytes that was last modified age ago
        Path add_archive(StringView abi, size_t size, std::chrono::hours age) const
        {
            const auto path = root / files_archive_subpath(abi.to_string());
            real_filesystem.create_directories(Path(path.parent_path()), VCPKG_LINE_INFO);
            real_filesystem.write_contents(path, std::string(size, 'x'), VCPKG_LINE_INFO);
            set_age(path, age);
            return path;
        }

        static void set_age(const Path& path, std::chrono::hours age)
        {
            SinkBufferedDiagnosticContext context{null_sink};
            REQUIRE(real_filesystem.last_write_time(
                context, path, real_filesystem.file_time_now() - to_file_time_duration(age)));
        }

        Path root;
    };

    bool exists(const Path& path) { return real_filesystem.exists(path, IgnoreErrors{}); }

    // Stages an archive of size bytes next to its final location and stores it like the files provider does
    FilesCacheStoreResult store(FilesCacheManager& manager,
                                const TestCache& cache,
                                StringView abi,
                                size_t size,
                                SinkBufferedDiagnosticContext& context)
    {
        const auto archive_path = cache.root / files_archive_subpath(abi.to_string());
        const auto staged_path = Path(archive_path.native() + ".1234");
        real_filesystem.create_directories(Path(archive_path.parent_path()), VCPKG_LINE_INFO);
        real_filesystem.write_contents(staged_path, std::string(size, 'x'), VCPKG_LINE_INFO);
        std::error_code ec;
        const auto result = manager.store(context, staged_path, archive_path, abi, size, ec);
        CHECK(!ec);
        CHECK(!exists(staged_path));
        return result;
    }

    FilesCacheStoreResult store(FilesCacheManager& manager, const TestCache& cache, StringView abi, size_t size)
    {
        SinkBufferedDiagnosticContext context{null_sink};
        const auto result = store(manager, cache, abi, size, context);
        CHECK(context.lines.empty());
        return result;
    }

    constexpr StringLiteral SIZE_LIMIT_SETTINGS_PREFIX =
        R"json({"delete-policy": "OldestModificationDate", "keep-available-in-percentage": 0, "max-size-in-gb": )json";

    // Settings that limit the cache to max_bytes bytes
    std::string size_limit_settings(int max_bytes)
    {
        return fmt::format("{}{}}}", SIZE_LIMIT_SETTINGS_PREFIX, max_bytes / 1e9);
    }
}

TEST_CASE ("files cache settings parsing", "[files-cache]")
{
    SECTION ("all fields")
    {
        SinkBufferedDiagnosticContext context{null_sink};
        auto settings = parse(
            R"json({"$schema": "x", "delete-policy": "OldestAccessDate", "max-size-in-gb": 2, "max-age-in-days": 1.5,
"keep-available-in-percentage": 10})json",
            context);
        REQUIRE(settings.has_value());
        CHECK(context.lines.empty());
        CHECK(settings.get()->delete_policy == DeletePolicy::OldestAccessDate);
        CHECK(settings.get()->max_size_in_bytes == 2'000'000'000);
        CHECK(settings.get()->max_age == std::chrono::hours(36));
        CHECK(settings.get()->keep_available_percentage == 10);
    }

    SECTION ("defaults")
    {
        auto settings = parse(R"json({"delete-policy": "None"})json");
        REQUIRE(settings.has_value());
        CHECK(!settings.get()->deletion_enabled());
        CHECK(settings.get()->max_size_in_bytes == 0);
        CHECK(settings.get()->max_age.count() == 0);
        CHECK(settings.get()->keep_available_percentage == 4);
    }

    SECTION ("0 disables a limit")
    {
        auto settings =
            parse(R"json({"delete-policy": "OldestModificationDate", "max-size-in-gb": 0, "max-age-in-days": 3})json");
        REQUIRE(settings.has_value());
        CHECK(settings.get()->deletion_enabled());
        CHECK(settings.get()->max_size_in_bytes == 0);
    }

    SECTION ("no limit at all disables deletion")
    {
        SinkBufferedDiagnosticContext context{null_sink};
        auto settings =
            parse(R"json({"delete-policy": "OldestModificationDate", "keep-available-in-percentage": 0})json", context);
        REQUIRE(settings.has_value());
        CHECK(!settings.get()->deletion_enabled());
        CHECK(!context.lines.empty());
        CHECK(!context.any_errors());
    }

    SECTION ("unknown fields are warnings")
    {
        SinkBufferedDiagnosticContext context{null_sink};
        auto settings = parse(R"json({"delete-policy": "None", "future-field": 1})json", context);
        REQUIRE(settings.has_value());
        CHECK(!context.lines.empty());
        CHECK(!context.any_errors());
    }

    SECTION ("invalid settings are rejected")
    {
        for (StringView invalid : {
                 R"json({"delete-policy": "Newest"})json",
                 R"json({"max-size-in-gb": 1})json",
                 R"json({"delete-policy": "OldestAccessDate", "max-size-in-gb": -1})json",
                 R"json({"delete-policy": "OldestAccessDate", "max-size-in-gb": "1"})json",
                 R"json({"delete-policy": "OldestAccessDate", "keep-available-in-percentage": 101})json",
                 R"json({"delete-policy": "OldestAccessDate", "max-age-in-days": 100001})json",
                 R"json({"delete-policy": "OldestAccessDate", "max-size-in-gb": 1e10})json",
                 R"json([])json",
                 R"json({"delete-policy": )json",
             })
        {
            INFO(invalid.to_string());
            SinkBufferedDiagnosticContext context{null_sink};
            CHECK(!parse(invalid, context).has_value());
            CHECK(context.any_errors());
        }
    }
}

TEST_CASE ("files cache settings serialization round trip", "[files-cache]")
{
    FilesCacheSettings settings;
    settings.delete_policy = DeletePolicy::OldestModificationDate;
    settings.max_size_in_bytes = 1'500'000'000;
    settings.max_age = std::chrono::hours(48);
    settings.keep_available_percentage = 0.5;

    auto parsed = parse(Json::stringify(serialize_files_cache_settings(settings)));
    REQUIRE(parsed.has_value());
    CHECK(parsed.get()->delete_policy == settings.delete_policy);
    CHECK(parsed.get()->max_size_in_bytes == settings.max_size_in_bytes);
    CHECK(parsed.get()->max_age == settings.max_age);
    CHECK(parsed.get()->keep_available_percentage == settings.keep_available_percentage);
}

TEST_CASE ("files cache manager creates default settings", "[files-cache]")
{
    TestCache cache("files-cache-default-settings");
    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(context.lines.empty());
    CHECK(manager.settings().deletion_enabled());

    const auto settings_path = cache.root / "settings.json";
    REQUIRE(exists(settings_path));
    auto parsed = parse(real_filesystem.read_contents(settings_path, VCPKG_LINE_INFO));
    REQUIRE(parsed.has_value());
    CHECK(parsed.get()->delete_policy == manager.settings().delete_policy);

    // no temporary files are left behind
    CHECK(real_filesystem.get_regular_files_non_recursive(cache.root, VCPKG_LINE_INFO).size() == 1);
}

TEST_CASE ("files cache manager with invalid settings deletes nothing", "[files-cache]")
{
    TestCache cache("files-cache-invalid-settings");
    cache.write_settings(R"json({"delete-policy": "OldestModificationDate", "max-size-in-gb": -1})json");
    const auto archive = cache.add_archive(make_abi(1), 1000, std::chrono::hours(1));

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(context.any_errors());
    CHECK(!manager.settings().deletion_enabled());
    CHECK(store(manager, cache, make_abi(2), 5000) == FilesCacheStoreResult::Stored);
    CHECK(exists(archive));
}

TEST_CASE ("files cache manager deletes the oldest archives", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-size-limit");
    cache.write_settings(size_limit_settings(3500));
    const auto oldest = cache.add_archive(make_abi(1), 1000, hours(3));
    const auto middle = cache.add_archive(make_abi(2), 1000, hours(2));
    const auto newest = cache.add_archive(make_abi(3), 1000, hours(1));

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(context.lines.empty());

    SECTION ("fits after deleting the oldest archive")
    {
        CHECK(store(manager, cache, make_abi(4), 1000) == FilesCacheStoreResult::Stored);
        CHECK(!exists(oldest));
        CHECK(exists(middle));
        CHECK(exists(newest));
        CHECK(manager.current_size() == 3000);
    }

    SECTION ("an archive that was used in the meantime is kept")
    {
        CHECK(store(manager, cache, make_abi(4), 400) == FilesCacheStoreResult::Stored);
        CHECK(manager.current_size() == 3400);
        TestCache::set_age(oldest, hours(0));
        CHECK(store(manager, cache, make_abi(5), 1000) == FilesCacheStoreResult::Stored);
        CHECK(exists(oldest));
        CHECK(!exists(middle));
        CHECK(exists(newest));
    }

    SECTION ("an archive larger than the limit is rejected without deleting anything")
    {
        CHECK(store(manager, cache, make_abi(4), 5000) == FilesCacheStoreResult::DoesNotFit);
        CHECK(!exists(cache.root / files_archive_subpath(make_abi(4))));
        CHECK(exists(oldest));
        CHECK(exists(middle));
        CHECK(exists(newest));
        CHECK(manager.current_size() == 3000);
    }

    SECTION ("an archive that is already present is not counted twice")
    {
        CHECK(store(manager, cache, make_abi(4), 1000) == FilesCacheStoreResult::Stored);
        CHECK(store(manager, cache, make_abi(4), 1000) != FilesCacheStoreResult::DoesNotFit);
        CHECK(manager.current_size() == 3000);
    }
}

TEST_CASE ("files cache manager deletes archives older than the maximum age", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-age-limit");
    cache.write_settings(
        R"json({"delete-policy": "OldestModificationDate", "max-age-in-days": 1, "keep-available-in-percentage": 0})json");
    const auto old_archive = cache.add_archive(make_abi(1), 10, hours(48));
    const auto new_archive = cache.add_archive(make_abi(2), 10, hours(1));

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(store(manager, cache, make_abi(3), 10) == FilesCacheStoreResult::Stored);
    CHECK(!exists(old_archive));
    CHECK(exists(new_archive));
    CHECK(manager.current_size() == 20);
}

TEST_CASE ("files cache manager only deletes archives", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-unrelated-files");
    cache.write_settings(size_limit_settings(1000));
    const auto archive = cache.add_archive(make_abi(1), 10, hours(1));
    const auto unrelated_files = {
        Path(archive.native() + ".5678"), // in-progress upload of another instance
        Path(archive.parent_path()) / "readme.txt",
        cache.root / "notes.zip",
        cache.root / "zz" / (make_abi(2) + ".zip"),
        Path(archive.parent_path()) / (make_abi(2) + ".zip"), // wrong prefix directory
    };
    for (const auto& file : unrelated_files)
    {
        real_filesystem.create_directories(Path(file.parent_path()), VCPKG_LINE_INFO);
        real_filesystem.write_contents(file, std::string(100, 'x'), VCPKG_LINE_INFO);
        TestCache::set_age(file, hours(100));
    }

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(store(manager, cache, make_abi(3), 1000) == FilesCacheStoreResult::Stored);
    CHECK(!exists(archive));
    CHECK(manager.current_size() == 1000);
    for (const auto& file : unrelated_files)
    {
        INFO(file.native());
        CHECK(exists(file));
    }
}

TEST_CASE ("files cache manager syncs between instances", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-sync");
    cache.write_settings(size_limit_settings(2000));

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager first(context, real_filesystem, cache.root);
    FilesCacheManager second(context, real_filesystem, cache.root);
    FilesCacheManager third(context, real_filesystem, cache.root);
    CHECK(context.lines.empty());

    CHECK(store(first, cache, make_abi(1), 1000) == FilesCacheStoreResult::Stored);
    // make the first archive the oldest one
    TestCache::set_age(cache.root / files_archive_subpath(make_abi(1)), hours(2));

    // the second instance sees the archive of the first one
    CHECK(store(second, cache, make_abi(2), 900) == FilesCacheStoreResult::Stored);
    CHECK(second.current_size() == 1900);

    // the third instance must delete the archive of the first one
    CHECK(store(third, cache, make_abi(3), 600) == FilesCacheStoreResult::Stored);
    CHECK(!exists(cache.root / files_archive_subpath(make_abi(1))));
    CHECK(third.current_size() == 1500);

    // the first instance sees all changes
    CHECK(store(first, cache, make_abi(4), 100) == FilesCacheStoreResult::Stored);
    CHECK(first.current_size() == 1600);

    // a new instance reads the state from the log
    FilesCacheManager fourth(context, real_filesystem, cache.root);
    CHECK(store(fourth, cache, make_abi(5), 0) == FilesCacheStoreResult::Stored);
    CHECK(fourth.current_size() == 1600);
}

TEST_CASE ("files cache manager ignores invalid journal entries", "[files-cache]")
{
    TestCache cache("files-cache-invalid-journal");
    cache.write_settings(size_limit_settings(1000));

    // A file outside of the cache that an entry tries to reach
    const auto outside = base_temporary_directory() / "files-cache-invalid-journal-outside.zip";
    real_filesystem.write_contents(outside, "important", VCPKG_LINE_INFO);

    const auto generation = cache.root / "sync" / "1";
    real_filesystem.create_directories(generation, VCPKG_LINE_INFO);
    real_filesystem.write_contents(generation / "1",
                                   fmt::format("+../files-cache-invalid-journal-outside;9;0\n"
                                               "not a line\n"
                                               "+{};not-a-number;0\n"
                                               "+{};5;0\n" // the archive doesn't exist
                                               "-{}\n"
                                               "+{};7;0", // incomplete line of a crashed instance
                                               make_abi(1),
                                               make_abi(2),
                                               make_abi(3),
                                               make_abi(4)),
                                   VCPKG_LINE_INFO);

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(store(manager, cache, make_abi(5), 1000) == FilesCacheStoreResult::Stored);
    CHECK(manager.current_size() == 1000);
    CHECK(exists(outside));
    real_filesystem.remove(outside, VCPKG_LINE_INFO);

    // the entry of the missing archive was removed, and the new archive was added
    const auto journal = real_filesystem.read_contents(generation / "2", VCPKG_LINE_INFO);
    CHECK(Strings::starts_with(journal, fmt::format("-{}\n+{};1000;", make_abi(2), make_abi(5))));
}

TEST_CASE ("files cache manager starts a new journal generation", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-journal-generation");
    cache.write_settings(size_limit_settings(1'000'000));
    // An archive that is not in the journal, e.g. stored by an old vcpkg version. Only the first generation is created
    // from a scan of the cache, so this archive is not managed.
    cache.add_archive(make_abi(1), 10, hours(1));

    const auto old_generation = cache.root / "sync" / "1";
    real_filesystem.create_directories(old_generation, VCPKG_LINE_INFO);
    real_filesystem.write_contents(old_generation / "1", "", VCPKG_LINE_INFO);
    for (int i = 2; i < 1000; ++i)
    {
        real_filesystem.write_contents(old_generation / fmt::format("{}", i), "", VCPKG_LINE_INFO);
    }

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager first(context, real_filesystem, cache.root);
    CHECK(store(first, cache, make_abi(3), 20) == FilesCacheStoreResult::Stored);
    CHECK(first.current_size() == 20);
    CHECK(real_filesystem.exists(old_generation / "1000", IgnoreErrors{}));

    // the 1000th journal file is reached, so the second instance starts a new generation from its state
    FilesCacheManager second(context, real_filesystem, cache.root);
    CHECK(store(second, cache, make_abi(4), 30) == FilesCacheStoreResult::Stored);
    CHECK(second.current_size() == 50);
    CHECK(real_filesystem.read_contents(old_generation / "1001", VCPKG_LINE_INFO) == ">2\n");
    const auto new_generation = cache.root / "sync" / "2";
    const auto snapshot = real_filesystem.read_contents(new_generation / "1", VCPKG_LINE_INFO);
    CHECK(Strings::starts_with(snapshot, fmt::format("+{};20;", make_abi(3))));
    CHECK(Strings::starts_with(real_filesystem.read_contents(new_generation / "2", VCPKG_LINE_INFO),
                               fmt::format("+{};30;", make_abi(4))));

    // the first instance follows the journal into the new generation
    CHECK(store(first, cache, make_abi(5), 40) == FilesCacheStoreResult::Stored);
    CHECK(first.current_size() == 90);
    CHECK(real_filesystem.exists(new_generation / "3", IgnoreErrors{}));
}

TEST_CASE ("files cache manager stores without size management if the lock is taken", "[files-cache]")
{
    TestCache cache("files-cache-lock-taken");
    cache.write_settings(size_limit_settings(1000));
    real_filesystem.create_directories(cache.root / "sync", VCPKG_LINE_INFO);
    SinkBufferedDiagnosticContext lock_context{null_sink};
    const auto lock = real_filesystem.take_exclusive_file_lock(lock_context, cache.root / "sync" / "lock");
    REQUIRE(lock);

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(store(manager, cache, make_abi(1), 2000, context) == FilesCacheStoreResult::Stored);
    CHECK(!context.lines.empty());
    CHECK(!context.any_errors());
    CHECK(!manager.settings().deletion_enabled());
}
