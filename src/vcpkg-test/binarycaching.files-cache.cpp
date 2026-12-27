#include <vcpkg/base/system-headers.h>

#include <vcpkg-test/util.h>

#include <vcpkg/base/chrono.h>
#include <vcpkg/base/diagnostics.h>
#include <vcpkg/base/files.h>
#include <vcpkg/base/json.h>
#include <vcpkg/base/message_sinks.h>
#include <vcpkg/base/strings.h>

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

    bool contains(StringView text, StringView part) { return Strings::search(text, part) != text.end(); }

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

TEST_CASE ("files cache settings serialization keeps a disabled free space check", "[files-cache]")
{
    // 0 disables the check, while a missing field means the default of 4 percent
    FilesCacheSettings settings;
    settings.delete_policy = DeletePolicy::OldestAccessDate;
    settings.max_size_in_bytes = 1'000'000;
    settings.keep_available_percentage = 0;

    auto parsed = parse(Json::stringify(serialize_files_cache_settings(settings)));
    REQUIRE(parsed.has_value());
    CHECK(parsed.get()->keep_available_percentage == 0);
}

TEST_CASE ("files cache manager creates default settings", "[files-cache]")
{
    TestCache cache("files-cache-default-settings");
    const auto archive = cache.add_archive(make_abi(1), 10, std::chrono::hours(1));
    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    // caches of earlier vcpkg versions keep their behavior: nothing is deleted
    CHECK(!manager.settings().deletion_enabled());

    // the user is told where the settings are and how to limit the size
    const auto settings_path = cache.root / "settings.json";
    REQUIRE(context.lines.size() == 1);
    CHECK(context.lines[0].kind() == DiagKind::None);
    const auto message = context.lines[0].to_string();
    CHECK(contains(message, settings_path.native()));
    CHECK((contains(message, "'OldestAccessDate'") || contains(message, "'OldestModificationDate'")));

    REQUIRE(exists(settings_path));
    auto parsed = parse(real_filesystem.read_contents(settings_path, VCPKG_LINE_INFO));
    REQUIRE(parsed.has_value());
    CHECK(parsed.get()->delete_policy == DeletePolicy::None);

    // no temporary files are left behind, and no journal is needed
    CHECK(real_filesystem.get_regular_files_non_recursive(cache.root, VCPKG_LINE_INFO).size() == 1);
    CHECK(!exists(cache.root / "sync"));

    // the settings file is reported only when it is created
    SinkBufferedDiagnosticContext second_context{null_sink};
    FilesCacheManager second(second_context, real_filesystem, cache.root);
    CHECK(second_context.lines.empty());
    CHECK(store(second, cache, make_abi(2), 1000) == FilesCacheStoreResult::Stored);
    CHECK(exists(archive));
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
                                               "+{};5;9223372036854775807\n"  // out of range time
                                               "+{};5;-1\n"                   // negative time
                                               "+{};18446744073709551615;0\n" // out of range size
                                               "+{};7;0",                     // incomplete line of a crashed instance
                                               make_abi(1),
                                               make_abi(2),
                                               make_abi(3),
                                               make_abi(6),
                                               make_abi(7),
                                               make_abi(8),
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
    // An archive that is not in the journal, e.g. stored by an old vcpkg version; it is added to the journal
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
    CHECK(first.current_size() == 30);
    CHECK(Strings::starts_with(real_filesystem.read_contents(old_generation / "1000", VCPKG_LINE_INFO),
                               fmt::format("+{};10;", make_abi(1))));

    // the 1000th journal file is reached, so the second instance starts a new generation from its state
    FilesCacheManager second(context, real_filesystem, cache.root);
    CHECK(store(second, cache, make_abi(4), 30) == FilesCacheStoreResult::Stored);
    CHECK(second.current_size() == 60);
    CHECK(real_filesystem.read_contents(old_generation / "1001", VCPKG_LINE_INFO) == ">2\n");
    const auto new_generation = cache.root / "sync" / "2";
    const auto snapshot = real_filesystem.read_contents(new_generation / "1", VCPKG_LINE_INFO);
    CHECK(contains(snapshot, fmt::format("+{};10;", make_abi(1))));
    CHECK(contains(snapshot, fmt::format("+{};20;", make_abi(3))));
    CHECK(Strings::starts_with(real_filesystem.read_contents(new_generation / "2", VCPKG_LINE_INFO),
                               fmt::format("+{};30;", make_abi(4))));
    // the first file was renamed into place
    CHECK(real_filesystem.get_regular_files_non_recursive(new_generation, VCPKG_LINE_INFO).size() == 2);

    // the first instance follows the journal into the new generation
    CHECK(store(first, cache, make_abi(5), 40) == FilesCacheStoreResult::Stored);
    CHECK(first.current_size() == 100);
    CHECK(real_filesystem.exists(new_generation / "3", IgnoreErrors{}));
}

namespace
{
    // Creates a journal generation whose first file lists the archive abi of size bytes, followed by empty files up
    // to file 1000
    Path write_full_generation(const TestCache& cache, StringView abi, size_t size)
    {
        const auto generation = cache.root / "sync" / "1";
        real_filesystem.create_directories(generation, VCPKG_LINE_INFO);
        real_filesystem.write_contents(generation / "1", fmt::format("+{};{};0\n", abi, size), VCPKG_LINE_INFO);
        for (int i = 2; i <= 1000; ++i)
        {
            real_filesystem.write_contents(generation / fmt::format("{}", i), "", VCPKG_LINE_INFO);
        }
        return generation;
    }
}

TEST_CASE ("files cache manager recovers from an instance that stopped while starting a generation", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-generation-crash");
    cache.write_settings(size_limit_settings(1'000'000));
    cache.add_archive(make_abi(1), 10, hours(1));
    const auto old_generation = write_full_generation(cache, make_abi(1), 10);
    const auto new_generation = cache.root / "sync" / "2";
    real_filesystem.create_directories(new_generation, VCPKG_LINE_INFO);
    // an incomplete first file that was not renamed into place
    real_filesystem.write_contents(new_generation / "1.0000.tmp", "+incomplete", VCPKG_LINE_INFO);

    SECTION ("stopped after pointing to the new generation")
    {
        real_filesystem.write_contents(old_generation / "1001", ">2\n", VCPKG_LINE_INFO);

        // the next instance writes the first file of the new generation from the state of the old one
        SinkBufferedDiagnosticContext context{null_sink};
        FilesCacheManager manager(context, real_filesystem, cache.root);
        CHECK(store(manager, cache, make_abi(2), 20) == FilesCacheStoreResult::Stored);
        CHECK(manager.current_size() == 30);
        CHECK(Strings::starts_with(real_filesystem.read_contents(new_generation / "1", VCPKG_LINE_INFO),
                                   fmt::format("+{};10;", make_abi(1))));
        CHECK(Strings::starts_with(real_filesystem.read_contents(new_generation / "2", VCPKG_LINE_INFO),
                                   fmt::format("+{};20;", make_abi(2))));
        CHECK(!exists(cache.root / "sync" / "3"));

        // a new instance finds the repaired generation
        FilesCacheManager second(context, real_filesystem, cache.root);
        CHECK(store(second, cache, make_abi(3), 30) == FilesCacheStoreResult::Stored);
        CHECK(second.current_size() == 60);
        CHECK(exists(new_generation / "3"));
    }

    SECTION ("stopped before pointing to the new generation")
    {
        // the reserved journal file stays empty
        real_filesystem.write_contents(old_generation / "1001", "", VCPKG_LINE_INFO);

        // the generation without a first file is skipped; nothing can find it
        SinkBufferedDiagnosticContext context{null_sink};
        FilesCacheManager manager(context, real_filesystem, cache.root);
        CHECK(store(manager, cache, make_abi(2), 20) == FilesCacheStoreResult::Stored);
        CHECK(manager.current_size() == 30);
        CHECK(real_filesystem.read_contents(old_generation / "1002", VCPKG_LINE_INFO) == ">3\n");
        CHECK(!exists(new_generation / "1"));
        const auto third_generation = cache.root / "sync" / "3";
        CHECK(Strings::starts_with(real_filesystem.read_contents(third_generation / "1", VCPKG_LINE_INFO),
                                   fmt::format("+{};10;", make_abi(1))));
        CHECK(Strings::starts_with(real_filesystem.read_contents(third_generation / "2", VCPKG_LINE_INFO),
                                   fmt::format("+{};20;", make_abi(2))));
    }
}

TEST_CASE ("files cache manager ignores an incomplete first journal file", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-first-file-crash");
    cache.write_settings(size_limit_settings(1'000'000));
    cache.add_archive(make_abi(1), 10, hours(1));
    cache.add_archive(make_abi(2), 20, hours(1));
    // an instance stopped while it wrote the first file of the first generation
    const auto crashed_generation = cache.root / "sync" / "1";
    real_filesystem.create_directories(crashed_generation, VCPKG_LINE_INFO);
    real_filesystem.write_contents(
        crashed_generation / "1.0000.tmp", fmt::format("+{};10;0\n+", make_abi(1)), VCPKG_LINE_INFO);

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(store(manager, cache, make_abi(3), 30) == FilesCacheStoreResult::Stored);
    CHECK(manager.current_size() == 60);
    CHECK(!exists(crashed_generation / "1"));
    CHECK(exists(cache.root / "sync" / "2" / "1"));
}

TEST_CASE ("files cache manager tracks archives that are not in the journal", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-untracked");
    cache.write_settings(size_limit_settings(2500));

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager first(context, real_filesystem, cache.root);
    CHECK(store(first, cache, make_abi(1), 1000) == FilesCacheStoreResult::Stored);

    // an archive that was stored without the journal, e.g. by an instance that couldn't take the lock
    const auto untracked = cache.add_archive(make_abi(2), 1000, hours(5));

    // the next run adds it to the journal and deletes it because it is the oldest archive
    FilesCacheManager second(context, real_filesystem, cache.root);
    CHECK(store(second, cache, make_abi(3), 1000) == FilesCacheStoreResult::Stored);
    CHECK(!exists(untracked));
    CHECK(exists(cache.root / files_archive_subpath(make_abi(1))));
    CHECK(second.current_size() == 2000);
    const auto journal = real_filesystem.read_contents(cache.root / "sync" / "1" / "3", VCPKG_LINE_INFO);
    CHECK(Strings::starts_with(journal, fmt::format("+{};1000;", make_abi(2))));
    CHECK(contains(journal, fmt::format("\n-{}\n", make_abi(2))));

    // an archive that is found when storing it is tracked as well
    cache.add_archive(make_abi(4), 500, hours(0));
    CHECK(store(second, cache, make_abi(4), 500) == FilesCacheStoreResult::AlreadyPresent);
    CHECK(second.current_size() == 2500);
    CHECK(store(first, cache, make_abi(5), 0) == FilesCacheStoreResult::Stored);
    CHECK(first.current_size() == 2500);
}

TEST_CASE ("files cache manager ignores journal entries with values out of range", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-journal-range");
    cache.write_settings(R"json({"delete-policy": "OldestModificationDate", "keep-available-in-percentage": 0,
                                 "max-size-in-gb": 0.000001, "max-age-in-days": 1})json");
    const auto huge = cache.add_archive(make_abi(1), 10, hours(1));
    const auto expired = cache.add_archive(make_abi(2), 10, hours(48));

    const auto generation = cache.root / "sync" / "1";
    real_filesystem.create_directories(generation, VCPKG_LINE_INFO);
    real_filesystem.write_contents(generation / "1",
                                   fmt::format("+{};2305843009213693953;0\n" // a size that could overflow the total
                                               "+{};10;10000000000\n",       // a time after the year 2262
                                               make_abi(1),
                                               make_abi(2)),
                                   VCPKG_LINE_INFO);

    // Both are added with the values on disk as untracked archives instead
    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(store(manager, cache, make_abi(3), 100) == FilesCacheStoreResult::Stored);
    CHECK(exists(huge));
    CHECK(!exists(expired));
    CHECK(manager.current_size() == 110);
}

TEST_CASE ("files cache manager journals archive times that are out of range only once", "[files-cache]")
{
    TestCache cache("files-cache-old-archive-time");
    cache.write_settings(size_limit_settings(1'000'000));
    // An archive whose file system reports a time before 1970
    const auto old_archive = cache.add_archive(make_abi(1), 10, std::chrono::hours(1));
    SinkBufferedDiagnosticContext time_context{null_sink};
    REQUIRE(real_filesystem.last_write_time(time_context, old_archive, unix_seconds_to_file_time(-315'619'200)));

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager first(context, real_filesystem, cache.root);
    CHECK(store(first, cache, make_abi(2), 20) == FilesCacheStoreResult::Stored);
    const auto generation = cache.root / "sync" / "1";
    CHECK(contains(real_filesystem.read_contents(generation / "1", VCPKG_LINE_INFO),
                   fmt::format("+{};10;0\n", make_abi(1))));

    // The next run reads the entry and doesn't add the archive again
    FilesCacheManager second(context, real_filesystem, cache.root);
    CHECK(store(second, cache, make_abi(3), 30) == FilesCacheStoreResult::Stored);
    CHECK(second.current_size() == 60);
    CHECK(!contains(real_filesystem.read_contents(generation / "3", VCPKG_LINE_INFO), make_abi(1)));
}

TEST_CASE ("files cache manager repairs a journal that points to a missing generation", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-missing-generation");
    cache.write_settings(size_limit_settings(1'000'000));
    cache.add_archive(make_abi(1), 10, hours(1));
    const auto old_generation = cache.root / "sync" / "1";
    real_filesystem.create_directories(old_generation, VCPKG_LINE_INFO);
    real_filesystem.write_contents(old_generation / "1", fmt::format("+{};10;0\n", make_abi(1)), VCPKG_LINE_INFO);
    // e.g. the directory of the next generation was deleted by hand
    real_filesystem.write_contents(old_generation / "2", ">2\n", VCPKG_LINE_INFO);

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(store(manager, cache, make_abi(2), 20) == FilesCacheStoreResult::Stored);
    CHECK(manager.current_size() == 30);
    const auto new_generation = cache.root / "sync" / "2";
    CHECK(Strings::starts_with(real_filesystem.read_contents(new_generation / "1", VCPKG_LINE_INFO),
                               fmt::format("+{};10;", make_abi(1))));
    CHECK(Strings::starts_with(real_filesystem.read_contents(new_generation / "2", VCPKG_LINE_INFO),
                               fmt::format("+{};20;", make_abi(2))));
}

TEST_CASE ("files cache manager joins a newer generation that is in use", "[files-cache]")
{
    TestCache cache("files-cache-generation-in-use");
    cache.write_settings(size_limit_settings(1'000'000));

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(store(manager, cache, make_abi(1), 10) == FilesCacheStoreResult::Stored);

    // Instances that didn't see the first generation, e.g. because of an outdated directory listing, started the
    // second one. The first generation is full.
    const auto old_generation = cache.root / "sync" / "1";
    const auto other_generation = cache.root / "sync" / "2";
    real_filesystem.create_directories(other_generation, VCPKG_LINE_INFO);
    real_filesystem.write_contents(other_generation / "1", fmt::format("+{};40;0\n", make_abi(4)), VCPKG_LINE_INFO);
    for (int i = 3; i <= 1000; ++i)
    {
        real_filesystem.write_contents(old_generation / fmt::format("{}", i), "", VCPKG_LINE_INFO);
    }

    // The manager continues in the second generation instead of starting a third one
    CHECK(store(manager, cache, make_abi(2), 20) == FilesCacheStoreResult::Stored);
    CHECK(!exists(old_generation / "1001"));
    CHECK(!exists(cache.root / "sync" / "3"));
    CHECK(Strings::starts_with(real_filesystem.read_contents(other_generation / "2", VCPKG_LINE_INFO),
                               fmt::format("+{};20;", make_abi(2))));
    CHECK(manager.current_size() == 60);
}

TEST_CASE ("files cache manager leaves a generation that was partially deleted", "[files-cache]")
{
    TestCache cache("files-cache-partially-deleted");
    cache.write_settings(size_limit_settings(1'000'000));

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager lagging(context, real_filesystem, cache.root);
    CHECK(store(lagging, cache, make_abi(1), 10) == FilesCacheStoreResult::Stored);

    // Other instances moved on to a newer generation and deleted the first one, except for a file that was open
    const auto old_generation = cache.root / "sync" / "1";
    Path new_generation;
    SECTION ("the next generation")
    {
        new_generation = cache.root / "sync" / "2";
    }

    SECTION ("a generation after a skipped one")
    {
        // the directory of a generation that was never started
        real_filesystem.create_directories(cache.root / "sync" / "2", VCPKG_LINE_INFO);
        new_generation = cache.root / "sync" / "3";
    }

    real_filesystem.remove(old_generation / "2", VCPKG_LINE_INFO);
    real_filesystem.create_directories(new_generation, VCPKG_LINE_INFO);
    real_filesystem.write_contents(
        new_generation / "1", fmt::format("+{};10;0\n+{};50;0\n", make_abi(1), make_abi(5)), VCPKG_LINE_INFO);
    real_filesystem.write_contents(new_generation / "2", fmt::format("+{};60;0\n", make_abi(6)), VCPKG_LINE_INFO);

    // The lagging instance doesn't write into the deleted generation, and sees the changes of the others
    CHECK(store(lagging, cache, make_abi(2), 20) == FilesCacheStoreResult::Stored);
    CHECK(!exists(old_generation / "2"));
    CHECK(!exists(old_generation / "3"));
    CHECK(Strings::starts_with(real_filesystem.read_contents(new_generation / "3", VCPKG_LINE_INFO),
                               fmt::format("+{};20;", make_abi(2))));
    CHECK(lagging.current_size() == 140);
}

TEST_CASE ("files cache manager stores without size management if the journal can't be used", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-journal-fails");
    cache.write_settings(size_limit_settings(1000));
    const auto archive = cache.add_archive(make_abi(1), 1000, hours(1));
    // A journal file that can't be read
    real_filesystem.create_directories(cache.root / "sync" / "1" / "1", VCPKG_LINE_INFO);

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    CHECK(store(manager, cache, make_abi(2), 1000, context) == FilesCacheStoreResult::Stored);
    REQUIRE(context.lines.size() == 1);
    CHECK(context.lines[0].kind() == DiagKind::Warning);
    CHECK(!manager.settings().deletion_enabled());
    CHECK(exists(archive));
}

#if defined(_WIN32)
TEST_CASE ("files cache manager keeps counting an archive that can't be deleted", "[files-cache]")
{
    using std::chrono::hours;
    TestCache cache("files-cache-delete-fails");
    cache.write_settings(size_limit_settings(2500));
    const auto oldest = cache.add_archive(make_abi(1), 1000, hours(3));
    const auto middle = cache.add_archive(make_abi(2), 1000, hours(2));

    SinkBufferedDiagnosticContext context{null_sink};
    FilesCacheManager manager(context, real_filesystem, cache.root);
    {
        // another instance reads the oldest archive; Windows doesn't allow to delete it meanwhile
        const auto wide_path = Strings::to_utf16(oldest.native());
        const auto reader = ::CreateFileW(
            wide_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        REQUIRE(reader != INVALID_HANDLE_VALUE);
        CHECK(store(manager, cache, make_abi(3), 1000) == FilesCacheStoreResult::Stored);
        ::CloseHandle(reader);
    }

    // the next oldest archive was deleted instead, and the oldest one still counts
    CHECK(exists(oldest));
    CHECK(!exists(middle));
    CHECK(manager.current_size() == 2000);

    // it is deleted the next time
    CHECK(store(manager, cache, make_abi(4), 1000) == FilesCacheStoreResult::Stored);
    CHECK(!exists(oldest));
    CHECK(manager.current_size() == 2000);
}
#endif

TEST_CASE ("files cache manager stores without size management if the lock is taken", "[files-cache]")
{
    TestCache cache("files-cache-lock-taken");
    cache.write_settings(size_limit_settings(1000));
    real_filesystem.create_directories(cache.root / "sync", VCPKG_LINE_INFO);
    SinkBufferedDiagnosticContext lock_context{null_sink};
    const auto lock = real_filesystem.take_exclusive_file_lock(lock_context, cache.root / "sync" / "lock");
    REQUIRE(lock);

    SinkBufferedDiagnosticContext context{null_sink};
    // Give up after the first attempt instead of waiting for the default timeout
    FilesCacheManager manager(context, real_filesystem, cache.root, std::chrono::seconds(0));
    CHECK(store(manager, cache, make_abi(1), 2000, context) == FilesCacheStoreResult::Stored);
    CHECK(!context.lines.empty());
    CHECK(!context.any_errors());
    CHECK(!manager.settings().deletion_enabled());
}
