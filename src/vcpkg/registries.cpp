#include <vcpkg/base/cache.h>
#include <vcpkg/base/contractual-constants.h>
#include <vcpkg/base/delayed-init.h>
#include <vcpkg/base/files.h>
#include <vcpkg/base/git.h>
#include <vcpkg/base/hash.h>
#include <vcpkg/base/json.h>
#include <vcpkg/base/jsonreader.h>
#include <vcpkg/base/message_sinks.h>
#include <vcpkg/base/messages.h>
#include <vcpkg/base/strings.h>
#include <vcpkg/base/system.process.h>
#include <vcpkg/base/util.h>

#include <vcpkg/documentation.h>
#include <vcpkg/metrics.h>
#include <vcpkg/paragraphs.h>
#include <vcpkg/registries-parsing.h>
#include <vcpkg/sourceparagraph.h>
#include <vcpkg/tools.h>
#include <vcpkg/vcpkgpaths.h>
#include <vcpkg/versiondeserializers.h>
#include <vcpkg/versions.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace
{
    using namespace vcpkg;

    constexpr StringLiteral builtin_registry_git_url_with_dot_git = "https://github.com/microsoft/vcpkg.git";
    constexpr StringLiteral builtin_registry_git_url_git_form = "git@github.com:microsoft/vcpkg";
    constexpr StringLiteral builtin_registry_git_url_git_form_with_dot_git = "git@github.com:microsoft/vcpkg.git";

    Path registries_work_tree_dir(const VcpkgPaths& paths) { return paths.registries_cache() / "git"; }

    Path registries_dot_git_dir(const VcpkgPaths& paths)
    {
        return paths.registries_cache() / "git" VCPKG_PREFERRED_SEPARATOR ".git";
    }

    Path registries_git_trees_dir(const VcpkgPaths& paths) { return paths.registries_cache() / "git-trees"; }

    ExpectedL<std::string> git_show_from_dot_git(const VcpkgPaths& paths,
                                                 MessageSink& status_sink,
                                                 const Path& dot_git_dir,
                                                 StringView object)
    {
        SinkBufferedDiagnosticContext bdc{status_sink};
        if (const auto* git_tool_path = paths.get_tool_path(bdc, Tools::GIT))
        {
            if (auto output = vcpkg::git_show(
                    bdc, *git_tool_path, GitRepoLocator{GitRepoLocatorKind::DotGitDir, dot_git_dir}, object))
            {
                return std::move(*output.get());
            }
        }

        return LocalizedString::from_raw(std::move(bdc).to_string());
    }

    ExpectedL<Unit> git_fetch_remote_registry_impl(const VcpkgPaths& paths,
                                                   StringView repo,
                                                   StringView ref_or_treeish,
                                                   const RemoteRegistryTrackingRef* tracking_ref,
                                                   std::string* out_commit)
    {
        SinkBufferedDiagnosticContext bdc{stderr_sink};

        auto& fs = paths.get_filesystem();
        const auto work_tree = registries_work_tree_dir(paths);
        if (!fs.create_directories(bdc, work_tree))
        {
            return LocalizedString::from_raw(std::move(bdc).to_string());
        }

        const auto dot_git_dir = registries_dot_git_dir(paths);
        const auto* git_tool_path = paths.get_tool_path(bdc, Tools::GIT);
        if (!git_tool_path)
        {
            return LocalizedString::from_raw(std::move(bdc).to_string());
        }

        // Serialize `git init`, `git fetch`, and updating local tracking refs in the shared remote-registry repo
        // so concurrent vcpkg instances do not race on repo initialization or ref updates.
        // Tree extractions (`git_extract_tree`/`git_extract_trees`) intentionally do not take this lock: they
        // only write content-addressed objects, use PID-scoped temp paths/indexes, and publish via `rename_or_delete`.
        auto lock_file = work_tree / ".vcpkg-lock";
        auto guard = fs.take_exclusive_file_lock(bdc, lock_file);
        if (!guard)
        {
            return LocalizedString::from_raw(std::move(bdc).to_string());
        }

        Command base_cmd(*git_tool_path);
        base_cmd.string_arg(Strings::concat("--git-dir=", dot_git_dir))
            .string_arg(Strings::concat("--work-tree=", work_tree))
            .string_arg("-c")
            .string_arg("core.autocrlf=false");

        auto init_cmd = base_cmd;
        init_cmd.string_arg("init");
        auto maybe_init_output = cmd_execute_and_capture_output(bdc, init_cmd);
        if (!check_zero_exit_code(bdc, init_cmd, maybe_init_output))
        {
            return LocalizedString::from_raw(std::move(bdc).to_string());
        }

        auto fetch_git_ref = base_cmd;
        fetch_git_ref.string_arg("fetch").string_arg("--update-shallow").string_arg("--").string_arg(repo);
        if (tracking_ref)
        {
            fetch_git_ref.string_arg(fmt::format("+{}:{}", ref_or_treeish, tracking_ref->ref_name));
        }
        else
        {
            fetch_git_ref.string_arg(ref_or_treeish);
        }

        auto maybe_fetch_output = cmd_execute_and_capture_output(bdc, fetch_git_ref);
        if (!check_zero_exit_code(bdc, fetch_git_ref, maybe_fetch_output))
        {
            return LocalizedString::from_raw(std::move(bdc).to_string());
        }

        if (out_commit && tracking_ref)
        {
            if (auto commit = vcpkg::git_rev_parse(bdc,
                                                   *git_tool_path,
                                                   GitRepoLocator{GitRepoLocatorKind::DotGitDir, dot_git_dir},
                                                   tracking_ref->ref_name))
            {
                *out_commit = std::move(*commit.get());
                return Unit{};
            }

            return LocalizedString::from_raw(std::move(bdc).to_string());
        }

        return Unit{};
    }

    Optional<std::string> git_find_remote_registry_cached_commit(const VcpkgPaths& paths,
                                                                 StringView repo,
                                                                 StringView reference)
    {
        const auto& fs = paths.get_filesystem();
        const auto dot_git_dir = registries_dot_git_dir(paths);
        if (!fs.exists(dot_git_dir, IgnoreErrors{}))
        {
            return nullopt;
        }

        SinkBufferedDiagnosticContext bdc{stderr_sink};
        const auto* git_tool_path = paths.get_tool_path(bdc, Tools::GIT);
        if (!git_tool_path)
        {
            return nullopt;
        }

        const auto tracking_ref = RemoteRegistryTrackingRef::from_repo_and_reference(fs, repo, reference);
        const auto work_tree = registries_work_tree_dir(paths);
        Command cmd(*git_tool_path);
        cmd.string_arg(Strings::concat("--git-dir=", dot_git_dir))
            .string_arg(Strings::concat("--work-tree=", work_tree))
            .string_arg("-c")
            .string_arg("core.autocrlf=false")
            .string_arg("rev-parse")
            .string_arg("--verify")
            .string_arg("--quiet")
            .string_arg(tracking_ref.ref_name);

        auto maybe_output = cmd_execute_and_capture_output(bdc, cmd);
        if (auto* output = maybe_output.get())
        {
            if (output->exit_code == 0)
            {
                Strings::inplace_trim(output->output);
                if (is_git_sha(output->output))
                {
                    return std::move(output->output);
                }
            }
        }

        return nullopt;
    }

    ExpectedL<Unit> git_fetch(const VcpkgPaths& paths, StringView repo, StringView treeish)
    {
        return git_fetch_remote_registry_impl(paths, repo, treeish, nullptr, nullptr);
    }

    ExpectedL<std::string> git_show_from_remote_registry(const VcpkgPaths& paths,
                                                         StringView hash,
                                                         const Path& relative_path)
    {
        return git_show_from_dot_git(paths,
                                     stderr_sink,
                                     registries_dot_git_dir(paths),
                                     fmt::format("{}:{}", hash, relative_path.generic_u8string()));
    }

    ExpectedL<std::string> git_find_object_id_for_remote_registry_path(const VcpkgPaths& paths,
                                                                       StringView hash,
                                                                       const Path& relative_path)
    {
        SinkBufferedDiagnosticContext bdc{stderr_sink};
        if (const auto* git_tool_path = paths.get_tool_path(bdc, Tools::GIT))
        {
            const auto dot_git_dir = registries_dot_git_dir(paths);
            auto revision = fmt::format("{}:{}", hash, relative_path.generic_u8string());
            if (auto output = vcpkg::git_rev_parse(
                    bdc, *git_tool_path, GitRepoLocator{GitRepoLocatorKind::DotGitDir, dot_git_dir}, revision))
            {
                return std::move(*output.get());
            }
        }

        return LocalizedString::from_raw(std::move(bdc).to_string());
    }

    ExpectedL<Path> git_extract_tree_from_remote_registry(const VcpkgPaths& paths, StringView tree)
    {
        auto git_tree_final = registries_git_trees_dir(paths) / tree;
        if (paths.get_filesystem().exists(git_tree_final, IgnoreErrors{}))
        {
            return git_tree_final;
        }

        SinkBufferedDiagnosticContext bdc{out_sink};
        if (auto git_path = paths.get_tool_path(bdc, Tools::GIT))
        {
            const auto dot_git_dir = registries_dot_git_dir(paths);
            if (vcpkg::git_extract_tree(bdc,
                                        paths.get_filesystem(),
                                        *git_path,
                                        GitRepoLocator{GitRepoLocatorKind::DotGitDir, dot_git_dir},
                                        git_tree_final,
                                        tree))
            {
                return git_tree_final;
            }
        }

        return LocalizedString::from_raw(std::move(bdc).to_string());
    }

    struct GitTreeStringDeserializer : Json::StringDeserializer
    {
        LocalizedString type_name() const override { return msg::format(msgAGitObjectSha); }
        Optional<std::string> visit_string(Json::Reader& r, StringView sv) const override;

        static const GitTreeStringDeserializer instance;
    };

    Optional<std::string> GitTreeStringDeserializer::visit_string(Json::Reader& r, StringView sv) const
    {
        if (is_git_sha(sv))
        {
            return sv.to_string();
        }

        r.add_generic_error(type_name(), msg::format(msgInvalidGitObjectSha, msg::sha = sv));
        return std::string();
    }

    const GitTreeStringDeserializer GitTreeStringDeserializer::instance;

    struct RegistryPathStringDeserializer : Json::StringDeserializer
    {
        LocalizedString type_name() const override { return msg::format(msgARegistryPath); }

        static const RegistryPathStringDeserializer instance;
    };

    const RegistryPathStringDeserializer RegistryPathStringDeserializer::instance;

    using Baseline = std::map<std::string, Version, std::less<>>;

    struct GitRegistry;

    struct GitRegistryEntry final : RegistryEntry
    {
        GitRegistryEntry(StringView port_name,
                         const GitRegistry& parent,
                         bool stale,
                         std::vector<GitVersionDbEntry>&& version_entries);

        ExpectedL<SourceControlFileAndLocation> try_load_port(const Version& version) const override;

    private:
        ExpectedL<Unit> ensure_not_stale() const;

        std::string port_name;

        const GitRegistry& parent;

        // Indicates whether last_loaded was filled in from the cached tracking ref rather than a fresh fetch.
        mutable bool stale;

        mutable std::vector<GitVersionDbEntry> last_loaded;
    };

    struct GitRegistry final : RegistryImplementation
    {
        GitRegistry(const VcpkgPaths& paths, std::string&& repo, std::string&& reference, std::string&& baseline)
            : m_paths(paths)
            , m_repo(std::move(repo))
            , m_reference(std::move(reference))
            , m_baseline_identifier(std::move(baseline))
        {
        }

        StringLiteral kind() const override { return "git"; }

        ExpectedL<std::unique_ptr<RegistryEntry>> get_port_entry(StringView) const override;

        ExpectedL<Unit> append_all_port_names(std::vector<std::string>&) const override;

        ExpectedL<bool> try_append_all_port_names_no_network(std::vector<std::string>& port_names) const override;

        ExpectedL<Optional<Version>> get_baseline_version(StringView) const override;

        void prefetch_ports(View<VersionSpec> ports) const override;

    private:
        friend GitRegistryEntry;

        const ExpectedL<std::string>& fetch_commit() const
        {
            if (const auto* cached = m_paths.git_find_fetched_remote_registry_commit(m_repo, m_reference))
            {
                return *cached;
            }

            msg::println(msgFetchingRegistryInfo, msg::url = m_repo, msg::value = m_reference);
            return m_paths.git_fetch_from_remote_registry(m_repo, m_reference);
        }

        const ExpectedL<Path>& get_versions_tree_path() const
        {
            return m_versions_tree.get([this]() -> ExpectedL<Path> {
                const auto& maybe_commit = fetch_commit();
                const auto* commit_id = maybe_commit.get();
                if (!commit_id)
                {
                    return maybe_commit.error();
                }

                auto maybe_tree =
                    git_find_object_id_for_remote_registry_path(m_paths, *commit_id, FileVersions.to_string());
                auto tree = maybe_tree.get();
                if (!tree)
                {
                    get_global_metrics_collector().track_define(DefineMetric::RegistriesErrorNoVersionsAtCommit);
                    return msg::format_error(
                               msgCouldNotFindGitTreeAtCommit, msg::package_name = m_repo, msg::commit_sha = *commit_id)
                        .append_raw('\n')
                        .append_raw(maybe_tree.error());
                }

                auto maybe_path = git_extract_tree_from_remote_registry(m_paths, *tree);
                auto path = maybe_path.get();
                if (!path)
                {
                    return msg::format_error(msgFailedToCheckoutRepo, msg::package_name = m_repo)
                        .append_raw('\n')
                        .append(maybe_path.error());
                }

                return std::move(*path);
            });
        }

        struct VersionsTreePathResult
        {
            Path p;
            bool stale;
        };

        ExpectedL<VersionsTreePathResult> get_unstale_stale_versions_tree_path() const
        {
            auto& maybe_versions_tree = get_versions_tree_path();
            if (auto versions_tree = maybe_versions_tree.get())
            {
                return VersionsTreePathResult{*versions_tree, false};
            }

            return maybe_versions_tree.error();
        }

        ExpectedL<VersionsTreePathResult> get_stale_versions_tree_path() const
        {
            if (const auto* fetched = m_paths.git_find_fetched_remote_registry_commit(m_repo, m_reference);
                fetched && fetched->has_value())
            {
                return get_unstale_stale_versions_tree_path();
            }

            if (!m_stale_versions_tree.has_value())
            {
                auto maybe_commit = git_find_remote_registry_cached_commit(m_paths, m_repo, m_reference);
                const auto* commit_id = maybe_commit.get();
                if (!commit_id)
                {
                    return get_unstale_stale_versions_tree_path();
                }

                auto maybe_tree =
                    git_find_object_id_for_remote_registry_path(m_paths, *commit_id, FileVersions.to_string());
                auto tree = maybe_tree.get();
                if (!tree)
                {
                    return get_unstale_stale_versions_tree_path();
                }

                auto maybe_path = git_extract_tree_from_remote_registry(m_paths, *tree);
                auto path = maybe_path.get();
                if (!path)
                {
                    return get_unstale_stale_versions_tree_path();
                }

                m_stale_versions_tree = std::move(*path);
            }

            return VersionsTreePathResult{m_stale_versions_tree.value_or_exit(VCPKG_LINE_INFO), true};
        }

        const VcpkgPaths& m_paths;

        std::string m_repo;
        std::string m_reference;
        std::string m_baseline_identifier;
        mutable Optional<Path> m_stale_versions_tree;
        DelayedInit<ExpectedL<Path>> m_versions_tree;
        DelayedInit<ExpectedL<Baseline>> m_baseline;
    };

    struct BuiltinPortTreeRegistryEntry final : RegistryEntry
    {
        BuiltinPortTreeRegistryEntry(const SourceControlFileAndLocation& load_result_) : load_result(load_result_) { }

        ExpectedL<SourceControlFileAndLocation> try_load_port(const Version& v) const override
        {
            auto& core_paragraph = load_result.source_control_file->core_paragraph;
            if (v == core_paragraph->version)
            {
                return load_result.clone();
            }

            return msg::format_error(msgVersionBuiltinPortTreeEntryMissing,
                                     msg::package_name = core_paragraph->name,
                                     msg::expected = v.to_string(),
                                     msg::actual = core_paragraph->version.to_string());
        }

        const SourceControlFileAndLocation& load_result;
    };

    struct BuiltinGitRegistryEntry final : RegistryEntry
    {
        BuiltinGitRegistryEntry(const VcpkgPaths& paths) : m_paths(paths) { }

        ExpectedL<SourceControlFileAndLocation> try_load_port(const Version& version) const override;

        const VcpkgPaths& m_paths;

        std::string port_name;

        std::vector<GitVersionDbEntry> port_version_entries;
    };

    struct FilesystemRegistryEntry final : RegistryEntry
    {
        explicit FilesystemRegistryEntry(const ReadOnlyFilesystem& fs,
                                         StringView port_name,
                                         std::vector<FilesystemVersionDbEntry>&& version_entries)
            : fs(fs), port_name(port_name.data(), port_name.size()), version_entries(std::move(version_entries))
        {
        }

        ExpectedL<SourceControlFileAndLocation> try_load_port(const Version& version) const override;

        const ReadOnlyFilesystem& fs;
        std::string port_name;
        std::vector<FilesystemVersionDbEntry> version_entries;
    };

    // This registry implementation is the builtin registry without a baseline
    // that will only consult files in ports
    struct BuiltinFilesRegistry final : RegistryImplementation
    {
        BuiltinFilesRegistry(const VcpkgPaths& paths)
            : m_fs(paths.get_filesystem()), m_builtin_ports_directory(paths.builtin_ports_directory())
        {
        }

        StringLiteral kind() const override { return JsonIdBuiltinFiles; }

        ExpectedL<std::unique_ptr<RegistryEntry>> get_port_entry(StringView port_name) const override;

        ExpectedL<Unit> append_all_port_names(std::vector<std::string>&) const override;

        ExpectedL<bool> try_append_all_port_names_no_network(std::vector<std::string>& port_names) const override;

        ExpectedL<Optional<Version>> get_baseline_version(StringView port_name) const override;

        ~BuiltinFilesRegistry() = default;

        DelayedInit<Baseline> m_baseline;

    private:
        const ExpectedL<SourceControlFileAndLocation>& get_scfl(StringView port_name) const
        {
            auto path = m_builtin_ports_directory / port_name;
            return m_scfls.get_lazy(path, [&, this]() {
                return Paragraphs::try_load_builtin_port_required(m_fs, port_name, m_builtin_ports_directory)
                    .maybe_scfl;
            });
        }

        const ReadOnlyFilesystem& m_fs;
        const Path m_builtin_ports_directory;
        Cache<Path, ExpectedL<SourceControlFileAndLocation>> m_scfls;
    };

    // This registry implementation is a builtin registry with a provided
    // baseline that will perform git operations on the root git repo
    struct BuiltinGitRegistry final : RegistryImplementation
    {
        BuiltinGitRegistry(const VcpkgPaths& paths, std::string&& baseline)
            : m_baseline_identifier(std::move(baseline))
            , m_files_impl(std::make_unique<BuiltinFilesRegistry>(paths))
            , m_paths(paths)
        {
        }

        StringLiteral kind() const override { return JsonIdBuiltinGit; }

        ExpectedL<std::unique_ptr<RegistryEntry>> get_port_entry(StringView port_name) const override;

        ExpectedL<Unit> append_all_port_names(std::vector<std::string>&) const override;

        ExpectedL<bool> try_append_all_port_names_no_network(std::vector<std::string>& port_names) const override;

        ExpectedL<Optional<Version>> get_baseline_version(StringView port_name) const override;

        void prefetch_ports(View<VersionSpec> ports) const override;

        ~BuiltinGitRegistry() = default;

        std::string m_baseline_identifier;
        DelayedInit<ExpectedL<Baseline>> m_baseline;

    private:
        std::unique_ptr<BuiltinFilesRegistry> m_files_impl;

        const VcpkgPaths& m_paths;
    };

    // This registry entry is a stub that fails on all APIs; this is used in
    // read-only vcpkg if the user has not provided a baseline.
    struct BuiltinErrorRegistry final : RegistryImplementation
    {
        StringLiteral kind() const override { return JsonIdBuiltinError; }

        ExpectedL<std::unique_ptr<RegistryEntry>> get_port_entry(StringView) const override
        {
            return msg::format_error(msgErrorRequireBaseline);
        }

        ExpectedL<Unit> append_all_port_names(std::vector<std::string>&) const override
        {
            return msg::format_error(msgErrorRequireBaseline);
        }

        ExpectedL<bool> try_append_all_port_names_no_network(std::vector<std::string>&) const override
        {
            return msg::format_error(msgErrorRequireBaseline);
        }

        ExpectedL<Optional<Version>> get_baseline_version(StringView) const override
        {
            return msg::format_error(msgErrorRequireBaseline);
        }

        ~BuiltinErrorRegistry() = default;
    };

    struct FilesystemRegistry final : RegistryImplementation
    {
        FilesystemRegistry(const ReadOnlyFilesystem& fs, Path&& path, std::string&& baseline)
            : m_fs(fs), m_path(std::move(path)), m_baseline_identifier(std::move(baseline))
        {
        }

        StringLiteral kind() const override { return JsonIdFilesystem; }

        ExpectedL<std::unique_ptr<RegistryEntry>> get_port_entry(StringView) const override;

        ExpectedL<Unit> append_all_port_names(std::vector<std::string>&) const override;

        ExpectedL<bool> try_append_all_port_names_no_network(std::vector<std::string>& port_names) const override;

        ExpectedL<Optional<Version>> get_baseline_version(StringView) const override;

    private:
        const ReadOnlyFilesystem& m_fs;

        Path m_path;
        std::string m_baseline_identifier;
        DelayedInit<ExpectedL<Baseline>> m_baseline;
    };

    Path relative_path_to_versions(StringView port_name);

    // returns nullopt if the baseline is valid, but doesn't contain the specified baseline,
    // or (equivalently) if the baseline does not exist.
    ExpectedL<Baseline> parse_baseline_versions(StringView contents, StringView baseline, StringView origin);
    ExpectedL<Baseline> load_baseline_versions(const ReadOnlyFilesystem& fs,
                                               const Path& baseline_path,
                                               StringView identifier = {});

    ExpectedL<Unit> load_all_port_names_from_registry_versions(std::vector<std::string>& out,
                                                               const ReadOnlyFilesystem& fs,
                                                               const Path& registry_versions)
    {
        auto maybe_super_directories = fs.try_get_directories_non_recursive(registry_versions);
        const auto super_directories = maybe_super_directories.get();
        if (!super_directories)
        {
            return std::move(maybe_super_directories).error();
        }

        for (auto&& super_directory : *super_directories)
        {
            auto maybe_files = fs.try_get_regular_files_non_recursive(super_directory);
            const auto files = maybe_files.get();
            if (!files)
            {
                return std::move(maybe_files).error();
            }

            for (auto&& file : *files)
            {
                auto filename = file.filename();
                if (!Strings::case_insensitive_ascii_ends_with(filename, ".json")) continue;

                if (!filename.ends_with(".json"))
                {
                    return msg::format_error(msgJsonFileMissingExtension, msg::path = file);
                }

                auto port_name = filename.substr(0, filename.size() - 5);
                if (!Json::IdentifierDeserializer::is_ident(port_name))
                {
                    return msg::format_error(msgInvalidPortVersonName, msg::path = file);
                }

                out.push_back(port_name.to_string());
            }
        }

        return Unit{};
    }

    static ExpectedL<Path> git_checkout_baseline(const VcpkgPaths& paths, StringView commit_sha)
    {
        const Filesystem& fs = paths.get_filesystem();
        const auto destination_parent = paths.baselines_output() / commit_sha;
        auto destination = destination_parent / FileBaselineDotJson;
        if (!fs.exists(destination, IgnoreErrors{}))
        {
            const auto destination_tmp = destination_parent / "baseline.json.tmp";
            auto treeish = Strings::concat(commit_sha, ":versions/baseline.json");
            auto maybe_contents = paths.versions_dot_git_dir().then(
                [&](Path&& dot_git) { return git_show_from_dot_git(paths, out_sink, dot_git, treeish); });

            if (auto contents = maybe_contents.get())
            {
                std::error_code ec;
                fs.create_directories(destination_parent, ec);
                if (ec)
                {
                    return {error_prefix()
                                .append(format_filesystem_call_error(ec, "create_directories", {destination_parent}))
                                .append_raw('\n')
                                .append_raw(NotePrefix)
                                .append(msgWhileCheckingOutBaseline, msg::commit_sha = commit_sha),
                            expected_right_tag};
                }
                fs.write_contents(destination_tmp, *contents, ec);
                if (ec)
                {
                    return {error_prefix()
                                .append(format_filesystem_call_error(ec, "write_contents", {destination_tmp}))
                                .append_raw('\n')
                                .append_raw(NotePrefix)
                                .append(msgWhileCheckingOutBaseline, msg::commit_sha = commit_sha),
                            expected_right_tag};
                }
                fs.rename(destination_tmp, destination, ec);
                if (ec)
                {
                    return {error_prefix()
                                .append(format_filesystem_call_error(ec, "rename", {destination_tmp, destination}))
                                .append_raw('\n')
                                .append_raw(NotePrefix)
                                .append(msgWhileCheckingOutBaseline, msg::commit_sha = commit_sha),
                            expected_right_tag};
                }
            }
            else
            {
                return {msg::format_error(msgBaselineGitShowFailed, msg::commit_sha = commit_sha)
                            .append_raw('\n')
                            .append(maybe_contents.error()),
                        expected_right_tag};
            }
        }

        return destination;
    }

    // { RegistryImplementation

    // { BuiltinFilesRegistry::RegistryImplementation
    ExpectedL<std::unique_ptr<RegistryEntry>> BuiltinFilesRegistry::get_port_entry(StringView port_name) const
    {
        return get_scfl(port_name).then(
            [&](const SourceControlFileAndLocation& scfl) -> ExpectedL<std::unique_ptr<RegistryEntry>> {
                auto scf = scfl.source_control_file.get();
                if (!scf)
                {
                    return std::unique_ptr<RegistryEntry>();
                }

                if (scf->core_paragraph->name == port_name)
                {
                    return std::make_unique<BuiltinPortTreeRegistryEntry>(scfl);
                }

                return msg::format_error(msgUnexpectedPortName,
                                         msg::expected = scf->core_paragraph->name,
                                         msg::actual = port_name,
                                         msg::path = scfl.port_directory());
            });
    }

    ExpectedL<Optional<Version>> BuiltinFilesRegistry::get_baseline_version(StringView port_name) const
    {
        // if a baseline is not specified, use the ports directory version
        return get_scfl(port_name).then([&](const SourceControlFileAndLocation& scfl) -> ExpectedL<Optional<Version>> {
            auto scf = scfl.source_control_file.get();
            if (!scf)
            {
                return Optional<Version>();
            }

            return scf->to_version();
        });
    }

    ExpectedL<Unit> BuiltinFilesRegistry::append_all_port_names(std::vector<std::string>& out) const
    {
        auto maybe_port_directories = m_fs.try_get_directories_non_recursive(m_builtin_ports_directory);
        if (auto port_directories = maybe_port_directories.get())
        {
            for (auto&& port_directory : *port_directories)
            {
                auto filename = port_directory.filename();
                if (filename == FileDotDsStore) continue;
                out.emplace_back(filename.data(), filename.size());
            }

            return Unit{};
        }

        return std::move(maybe_port_directories).error();
    }

    ExpectedL<bool> BuiltinFilesRegistry::try_append_all_port_names_no_network(
        std::vector<std::string>& port_names) const
    {
        return append_all_port_names(port_names).map([](Unit) { return true; });
    }
    // } BuiltinFilesRegistry::RegistryImplementation

    // { BuiltinGitRegistry::RegistryImplementation
    ExpectedL<std::unique_ptr<RegistryEntry>> BuiltinGitRegistry::get_port_entry(StringView port_name) const
    {
        const auto& fs = m_paths.get_filesystem();

        auto versions_path = m_paths.builtin_registry_versions / relative_path_to_versions(port_name);
        return load_git_versions_file(fs, m_paths.builtin_registry_versions, port_name)
            .entries.then([this, &port_name](Optional<std::vector<GitVersionDbEntry>>&& maybe_version_entries)
                              -> ExpectedL<std::unique_ptr<RegistryEntry>> {
                auto version_entries = maybe_version_entries.get();
                if (!version_entries)
                {
                    return m_files_impl->get_port_entry(port_name);
                }

                auto res = std::make_unique<BuiltinGitRegistryEntry>(m_paths);
                res->port_name.assign(port_name.data(), port_name.size());
                res->port_version_entries = std::move(*version_entries);
                return res;
            });
    }

    ExpectedL<Optional<Version>> lookup_in_maybe_baseline(const ExpectedL<Baseline>& maybe_baseline,
                                                          StringView port_name)
    {
        auto baseline = maybe_baseline.get();
        if (!baseline)
        {
            return LocalizedString(maybe_baseline.error())
                .append_raw('\n')
                .append(msgWhileLoadingBaselineVersionForPort, msg::package_name = port_name);
        }

        auto it = baseline->find(port_name);
        if (it != baseline->end())
        {
            return it->second;
        }

        return Optional<Version>();
    }

    ExpectedL<Optional<Version>> BuiltinGitRegistry::get_baseline_version(StringView port_name) const
    {
        return lookup_in_maybe_baseline(m_baseline.get([this]() -> ExpectedL<Baseline> {
            return git_checkout_baseline(m_paths, m_baseline_identifier)
                .then([&](Path&& path) { return load_baseline_versions(m_paths.get_filesystem(), path); })
                .map_error([&](LocalizedString&& error) {
                    return std::move(error).append(msgWhileCheckingOutBaseline,
                                                   msg::commit_sha = m_baseline_identifier);
                });
        }),
                                        port_name);
    }

    // Builtin git registries extract ports to `<versions_output>/<port_name>/<git_tree>`, whereas
    // remote git registries share the flat `<registries_cache>/git-trees/<git_tree>` layout with
    // `versions/` tree extractions (and existing persistent caches). `include_port_name_in_dest`
    // selects between those two layouts so prefetch populates the exact path `try_load_port` checks.
    void prefetch_git_registry_ports(const VcpkgPaths& paths,
                                     const Path& versions_dir,
                                     const Path& dot_git_dir,
                                     const Path& output_base,
                                     bool include_port_name_in_dest,
                                     View<VersionSpec> ports)
    {
        if (ports.size() < 2)
        {
            return;
        }

        const auto* git_path = paths.get_tool_path(null_diagnostic_context, Tools::GIT);
        if (!git_path)
        {
            return;
        }

        const auto& fs = paths.get_filesystem();
        std::vector<GitTreeExtraction> extractions;
        extractions.reserve(ports.size());
        for (const auto& spec : ports)
        {
            auto maybe_entries = load_git_versions_file(fs, versions_dir, spec.port_name).entries;
            auto* opt_entries = maybe_entries.get();
            if (!opt_entries) continue;
            auto* entries = opt_entries->get();
            if (!entries) continue;

            auto it = std::find_if(entries->begin(), entries->end(), [&](const GitVersionDbEntry& entry) noexcept {
                return entry.version.version == spec.version;
            });
            if (it != entries->end())
            {
                auto dest = output_base;
                if (include_port_name_in_dest)
                {
                    dest /= spec.port_name;
                }

                dest /= it->git_tree;
                extractions.push_back(GitTreeExtraction{std::move(dest), std::move(it->git_tree)});
            }
        }

        if (extractions.size() >= 2)
        {
            (void)vcpkg::git_extract_trees(null_diagnostic_context,
                                           fs,
                                           *git_path,
                                           GitRepoLocator{GitRepoLocatorKind::DotGitDir, dot_git_dir},
                                           output_base,
                                           extractions);
        }
    }

    void BuiltinGitRegistry::prefetch_ports(View<VersionSpec> ports) const
    {
        if (ports.size() < 2)
        {
            return;
        }

        auto maybe_dot_git = m_paths.versions_dot_git_dir();
        if (const auto* dot_git = maybe_dot_git.get())
        {
            prefetch_git_registry_ports(
                m_paths, m_paths.builtin_registry_versions, *dot_git, m_paths.versions_output(), true, ports);
        }
    }

    ExpectedL<Unit> BuiltinGitRegistry::append_all_port_names(std::vector<std::string>& out) const
    {
        const auto& fs = m_paths.get_filesystem();

        if (fs.exists(m_paths.builtin_registry_versions, IgnoreErrors{}))
        {
            return load_all_port_names_from_registry_versions(out, fs, m_paths.builtin_registry_versions);
        }
        else
        {
            return m_files_impl->append_all_port_names(out);
        }
    }

    ExpectedL<bool> BuiltinGitRegistry::try_append_all_port_names_no_network(std::vector<std::string>& port_names) const
    {
        return append_all_port_names(port_names).map([](Unit) { return true; });
    }
    // } BuiltinGitRegistry::RegistryImplementation

    // { FilesystemRegistry::RegistryImplementation
    ExpectedL<Optional<Version>> FilesystemRegistry::get_baseline_version(StringView port_name) const
    {
        return lookup_in_maybe_baseline(m_baseline.get([this]() {
            return load_baseline_versions(m_fs, m_path / FileVersions / FileBaselineDotJson, m_baseline_identifier);
        }),
                                        port_name);
    }

    ExpectedL<std::unique_ptr<RegistryEntry>> FilesystemRegistry::get_port_entry(StringView port_name) const
    {
        return load_filesystem_versions_file(m_fs, m_path / FileVersions, port_name, m_path)
            .then([&](Optional<std::vector<FilesystemVersionDbEntry>>&& maybe_version_entries)
                      -> ExpectedL<std::unique_ptr<RegistryEntry>> {
                auto version_entries = maybe_version_entries.get();
                if (!version_entries)
                {
                    return std::unique_ptr<RegistryEntry>{};
                }

                return std::make_unique<FilesystemRegistryEntry>(m_fs, port_name, std::move(*version_entries));
            });
    }

    ExpectedL<Unit> FilesystemRegistry::append_all_port_names(std::vector<std::string>& out) const
    {
        return load_all_port_names_from_registry_versions(out, m_fs, m_path / FileVersions);
    }

    ExpectedL<bool> FilesystemRegistry::try_append_all_port_names_no_network(std::vector<std::string>& port_names) const
    {
        return append_all_port_names(port_names).map([](Unit) { return true; });
    }
    // } FilesystemRegistry::RegistryImplementation

    // { GitRegistry::RegistryImplementation
    ExpectedL<std::unique_ptr<RegistryEntry>> GitRegistry::get_port_entry(StringView port_name) const
    {
        auto maybe_stale_vtp = get_stale_versions_tree_path();
        auto stale_vtp = maybe_stale_vtp.get();
        if (!stale_vtp)
        {
            return std::move(maybe_stale_vtp).error();
        }

        {
            // try to load using "stale" version database
            auto maybe_maybe_version_entries =
                load_git_versions_file(m_paths.get_filesystem(), stale_vtp->p, port_name).entries;
            auto maybe_version_entries = maybe_maybe_version_entries.get();
            if (!maybe_version_entries)
            {
                return std::move(maybe_maybe_version_entries).error();
            }

            auto version_entries = maybe_version_entries->get();
            if (version_entries)
            {
                return std::make_unique<GitRegistryEntry>(
                    port_name, *this, stale_vtp->stale, std::move(*version_entries));
            }
        }

        if (!stale_vtp->stale)
        {
            // data is already live but we don't know of this port
            return std::unique_ptr<RegistryEntry>();
        }

        return get_versions_tree_path().then([this, &port_name](const Path& live_vcb) {
            return load_git_versions_file(m_paths.get_filesystem(), live_vcb, port_name)
                .entries.then([this, &port_name](Optional<std::vector<GitVersionDbEntry>>&& maybe_version_entries)
                                  -> ExpectedL<std::unique_ptr<RegistryEntry>> {
                    auto version_entries = maybe_version_entries.get();
                    if (!version_entries)
                    {
                        // data is already live but we don't know of this port
                        return std::unique_ptr<RegistryEntry>();
                    }

                    return std::make_unique<GitRegistryEntry>(port_name, *this, false, std::move(*version_entries));
                });
        });
    }

    GitRegistryEntry::GitRegistryEntry(StringView port_name,
                                       const GitRegistry& parent,
                                       bool stale,
                                       std::vector<GitVersionDbEntry>&& version_entries)
        : port_name(port_name.data(), port_name.size())
        , parent(parent)
        , stale(stale)
        , last_loaded(std::move(version_entries))
    {
    }

    ExpectedL<Optional<Version>> GitRegistry::get_baseline_version(StringView port_name) const
    {
        return lookup_in_maybe_baseline(m_baseline.get([this, port_name]() -> ExpectedL<Baseline> {
            // We delay baseline validation until here to give better error messages and suggestions
            if (!is_git_sha(m_baseline_identifier))
            {
                const auto& maybe_commit = fetch_commit();
                if (const auto* commit_id = maybe_commit.get())
                {
                    return msg::format_error(
                        msgGitRegistryMustHaveBaseline, msg::url = m_repo, msg::commit_sha = *commit_id);
                }

                return maybe_commit.error();
            }

            auto path_to_baseline = Path(FileVersions) / FileBaselineDotJson;
            auto maybe_contents = git_show_from_remote_registry(m_paths, m_baseline_identifier, path_to_baseline);
            if (!maybe_contents)
            {
                bool fetched = false;
                const ExpectedL<std::string>* maybe_commit =
                    m_paths.git_find_fetched_remote_registry_commit(m_repo, m_reference);
                if (!maybe_commit)
                {
                    fetched = true;
                    msg::println(msgFetchingRegistryInfo, msg::url = m_repo, msg::value = m_reference);
                    maybe_commit = &m_paths.git_fetch_from_remote_registry(m_repo, m_reference);
                }

                if (!*maybe_commit)
                {
                    return maybe_commit->error();
                }

                if (fetched)
                {
                    maybe_contents = git_show_from_remote_registry(m_paths, m_baseline_identifier, path_to_baseline);
                }

                if (!maybe_contents)
                {
                    fetched = false;
                    maybe_commit = m_paths.git_find_fetched_remote_registry_commit(m_repo, m_baseline_identifier);
                    if (!maybe_commit)
                    {
                        fetched = true;
                        msg::println(msgFetchingBaselineInfo, msg::package_name = m_repo);
                        maybe_commit = &m_paths.git_fetch_from_remote_registry(m_repo, m_baseline_identifier);
                    }

                    if (!*maybe_commit)
                    {
                        get_global_metrics_collector().track_define(DefineMetric::RegistriesErrorCouldNotFindBaseline);
                        return msg::format_error(msgFailedToFetchRepo, msg::url = m_repo)
                            .append_raw('\n')
                            .append(maybe_commit->error());
                    }

                    if (fetched)
                    {
                        maybe_contents = git_show_from_remote_registry(m_paths, m_baseline_identifier, path_to_baseline);
                    }
                }

                if (!maybe_contents)
                {
                    get_global_metrics_collector().track_define(DefineMetric::RegistriesErrorCouldNotFindBaseline);
                    return msg::format_error(msgCouldNotFindBaselineInCommit,
                                             msg::url = m_repo,
                                             msg::commit_sha = m_baseline_identifier,
                                             msg::package_name = port_name)
                        .append_raw('\n')
                        .append_raw(maybe_contents.error());
                }
            }

            auto contents = maybe_contents.get();
            return parse_baseline_versions(*contents, JsonIdDefault, path_to_baseline)
                .map_error([&](LocalizedString&& error) {
                    get_global_metrics_collector().track_define(DefineMetric::RegistriesErrorCouldNotFindBaseline);
                    return msg::format_error(msgErrorWhileFetchingBaseline,
                                             msg::value = m_baseline_identifier,
                                             msg::package_name = m_repo)
                        .append_raw('\n')
                        .append(error);
                });
        }),
                                        port_name);
    }

    ExpectedL<Unit> GitRegistry::append_all_port_names(std::vector<std::string>& out) const
    {
        auto maybe_versions_path = get_stale_versions_tree_path();
        if (auto versions_path = maybe_versions_path.get())
        {
            return load_all_port_names_from_registry_versions(out, m_paths.get_filesystem(), versions_path->p);
        }

        return std::move(maybe_versions_path).error();
    }

    void GitRegistry::prefetch_ports(View<VersionSpec> ports) const
    {
        if (ports.size() < 2)
        {
            return;
        }

        auto maybe_versions_path = get_stale_versions_tree_path();
        if (const auto* versions_path = maybe_versions_path.get())
        {
            prefetch_git_registry_ports(m_paths,
                                        versions_path->p,
                                        registries_dot_git_dir(m_paths),
                                        registries_git_trees_dir(m_paths),
                                        false,
                                        ports);
        }
    }

    ExpectedL<bool> GitRegistry::try_append_all_port_names_no_network(std::vector<std::string>& out) const
    {
        const auto& maybe_files = m_paths.git_list_remote_registry_cached_tree_files(m_repo, m_reference, FileVersions);
        const auto* files = maybe_files.get();
        if (!files)
        {
            return false;
        }

        for (const auto& file : *files)
        {
            const auto first_slash = file.find('/');
            if (first_slash == std::string::npos || file.rfind('/') != first_slash)
            {
                continue;
            }

            const StringView filename = StringView{file}.substr(first_slash + 1);
            if (!filename.ends_with(".json"))
            {
                continue;
            }

            const auto port_name = filename.substr(0, filename.size() - 5);
            if (!Json::IdentifierDeserializer::is_ident(port_name))
            {
                continue;
            }

            out.push_back(port_name.to_string());
        }

        return true;
    }
    // } GitRegistry::RegistryImplementation

    // } RegistryImplementation

    LocalizedString format_version_git_entry_missing(StringView port_name,
                                                     const Version& expected_version,
                                                     const std::vector<GitVersionDbEntry>& version_entries)
    {
        auto error_msg =
            msg::format_error(msgVersionGitEntryMissing, msg::package_name = port_name, msg::version = expected_version)
                .append_raw('\n');
        for (auto&& version_entry : version_entries)
        {
            error_msg.append_indent().append_raw(version_entry.version.version.to_string()).append_raw('\n');
        }

        error_msg.append(msgVersionIncomparable4, msg::url = docs::versioning_url).append_raw('\n');
        error_msg.append(msgSeeURL, msg::url = docs::troubleshoot_versioning_url);
        return error_msg;
    }

    // { RegistryEntry

    // { BuiltinRegistryEntry::RegistryEntry
    ExpectedL<SourceControlFileAndLocation> BuiltinGitRegistryEntry::try_load_port(const Version& version) const
    {
        auto it =
            std::find_if(port_version_entries.begin(),
                         port_version_entries.end(),
                         [&](const GitVersionDbEntry& entry) noexcept { return entry.version.version == version; });
        if (it == port_version_entries.end())
        {
            return format_version_git_entry_missing(port_name, version, port_version_entries);
        }

        return m_paths.versions_dot_git_dir()
            .then([&, this](Path&& dot_git) -> ExpectedL<Path> {
                SinkBufferedDiagnosticContext bdc{out_sink};
                if (const auto* git_exe = m_paths.get_tool_path(bdc, Tools::GIT))
                {
                    return git_checkout_port(m_paths.get_filesystem(),
                                             *git_exe,
                                             GitRepoLocator{GitRepoLocatorKind::DotGitDir, dot_git},
                                             m_paths.versions_output(),
                                             port_name,
                                             it->git_tree)
                        .map_error([](LocalizedString&& err) {
                            return std::move(err)
                                .append_raw('\n')
                                .append_raw(NotePrefix)
                                .append(msgSeeURL, msg::url = docs::troubleshoot_versioning_url);
                        });
                }

                return LocalizedString::from_raw(std::move(bdc).to_string())
                    .append_raw('\n')
                    .append_raw(NotePrefix)
                    .append(msgSeeURL, msg::url = docs::troubleshoot_versioning_url);
            })
            .then([this, &it](Path&& p) -> ExpectedL<SourceControlFileAndLocation> {
                return Paragraphs::try_load_port_required(
                           m_paths.get_filesystem(),
                           port_name,
                           PortLocation{std::move(p),
                                        Paragraphs::builtin_git_tree_spdx_location(it->git_tree),
                                        std::string(),
                                        PortSourceKind::Builtin,
                                        it->git_tree})
                    .maybe_scfl;
            });
    }
    // } BuiltinRegistryEntry::RegistryEntry

    // { FilesystemRegistryEntry::RegistryEntry
    ExpectedL<SourceControlFileAndLocation> FilesystemRegistryEntry::try_load_port(const Version& version) const
    {
        auto it = std::find_if(
            version_entries.begin(), version_entries.end(), [&](const FilesystemVersionDbEntry& entry) noexcept {
                return entry.version.version == version;
            });
        if (it == version_entries.end())
        {
            return msg::format_error(
                msgVersionDatabaseEntryMissing, msg::package_name = port_name, msg::version = version);
        }

        return Paragraphs::try_load_port_required(
                   fs,
                   port_name,
                   PortLocation{it->p, std::string{}, std::string{}, PortSourceKind::Filesystem, StringView{}})
            .maybe_scfl;
    }
    // } FilesystemRegistryEntry::RegistryEntry

    // { GitRegistryEntry::RegistryEntry
    ExpectedL<Unit> GitRegistryEntry::ensure_not_stale() const
    {
        if (stale)
        {
            auto maybe_live_vdb = parent.get_versions_tree_path();
            auto live_vdb = maybe_live_vdb.get();
            if (!live_vdb)
            {
                return std::move(maybe_live_vdb).error();
            }

            auto maybe_maybe_version_entries =
                load_git_versions_file(parent.m_paths.get_filesystem(), *live_vdb, port_name).entries;
            auto maybe_version_entries = maybe_maybe_version_entries.get();
            if (!maybe_version_entries)
            {
                return std::move(maybe_maybe_version_entries).error();
            }

            auto version_entries = maybe_version_entries->get();
            if (!version_entries)
            {
                // Somehow the port existed in the stale version database but doesn't exist in the
                // live one?
                return msg::format_error(msgCouldNotFindVersionDatabaseFile,
                                         msg::path = *live_vdb / relative_path_to_versions(port_name));
            }

            last_loaded = std::move(*version_entries);
            stale = false;
        }

        return Unit{};
    }

    ExpectedL<SourceControlFileAndLocation> GitRegistryEntry::try_load_port(const Version& version) const
    {
        auto match_version = [&](const GitVersionDbEntry& entry) noexcept { return entry.version.version == version; };
        auto it = std::find_if(last_loaded.begin(), last_loaded.end(), match_version);
        if (it == last_loaded.end() && stale)
        {
            // didn't find the version, maybe a newer version database will have it
            auto maybe_not_stale = ensure_not_stale();
            if (!maybe_not_stale)
            {
                return std::move(maybe_not_stale).error();
            }

            it = std::find_if(last_loaded.begin(), last_loaded.end(), match_version);
        }

        if (it == last_loaded.end())
        {
            return format_version_git_entry_missing(port_name, version, last_loaded);
        }

        return git_extract_tree_from_remote_registry(parent.m_paths, it->git_tree)
            .then([this, &it](Path&& p) -> ExpectedL<SourceControlFileAndLocation> {
                return Paragraphs::try_load_port_required(
                           parent.m_paths.get_filesystem(),
                           port_name,
                           PortLocation{std::move(p),
                                        fmt::format("git+{}@{}", parent.m_repo, it->git_tree),
                                        is_builtin_git_registry_url(parent.m_repo) ? std::string()
                                                                                   : std::string(parent.m_repo),
                                        PortSourceKind::Git,
                                        it->git_tree})
                    .maybe_scfl;
            });
    }

    // } GitRegistryEntry::RegistryEntry

    // } RegistryEntry
}

// deserializers
namespace
{
    using namespace vcpkg;

    struct BaselineDeserializer final : Json::IDeserializer<std::map<std::string, Version, std::less<>>>
    {
        LocalizedString type_name() const override { return msg::format(msgABaselineObject); }

        Optional<type> visit_object(Json::Reader& r, const Json::Object& obj) const override
        {
            std::map<std::string, Version, std::less<>> result;

            for (auto pr : obj)
            {
                const auto& version_value = pr.second;
                Version version;
                r.visit_in_key(version_value, pr.first, version, baseline_version_tag_deserializer);

                result.emplace(pr.first.to_string(), std::move(version));
            }

            return result;
        }

        static const BaselineDeserializer instance;
    };

    const BaselineDeserializer BaselineDeserializer::instance;

    Path relative_path_to_versions(StringView port_name)
    {
        char prefix[] = {port_name[0], '-', '\0'};
        return Path(prefix) / port_name.to_string() + ".json";
    }

    ExpectedL<Baseline> parse_baseline_versions(StringView contents, StringView baseline, StringView origin)
    {
        auto maybe_object = Json::parse_object(contents, origin);
        auto object = maybe_object.get();
        if (!object)
        {
            return std::move(maybe_object).error();
        }

        auto real_baseline = baseline.size() == 0 ? StringView{JsonIdDefault} : baseline;
        auto baseline_value = object->get(real_baseline);
        if (!baseline_value)
        {
            return LocalizedString::from_raw(origin)
                .append_raw(": ")
                .append_raw(ErrorPrefix)
                .append(msgMissingRequiredField,
                        msg::json_field = baseline,
                        msg::json_type = msg::format(msgABaselineObject));
        }

        Json::Reader r(origin);
        Baseline result;
        r.visit_in_key(*baseline_value, real_baseline, result, BaselineDeserializer::instance);
        if (!r.messages().any_errors())
        {
            return std::move(result);
        }

        return msg::format_error(msgFailedToParseBaseline, msg::path = origin)
            .append_raw('\n')
            .append_raw(r.messages().join());
    }

    ExpectedL<Baseline> load_baseline_versions(const ReadOnlyFilesystem& fs,
                                               const Path& baseline_path,
                                               StringView baseline)
    {
        std::error_code ec;
        auto contents = fs.read_contents(baseline_path, ec);
        if (ec)
        {
            if (is_not_found_errc(ec))
            {
                return Baseline{};
            }

            return format_filesystem_call_error(ec, "read_contents", {baseline_path});
        }

        return parse_baseline_versions(contents, baseline, baseline_path);
    }
}

namespace vcpkg
{
    bool is_builtin_git_registry_url(StringView url)
    {
        if (!url.empty() && (url.back() == '/' || url.back() == '\\'))
        {
            url = url.substr(0, url.size() - 1);
        }

        return Strings::case_insensitive_ascii_equals(url, builtin_registry_git_url) ||
               Strings::case_insensitive_ascii_equals(url, builtin_registry_git_url_with_dot_git) ||
               Strings::case_insensitive_ascii_equals(url, builtin_registry_git_url_git_form) ||
               Strings::case_insensitive_ascii_equals(url, builtin_registry_git_url_git_form_with_dot_git);
    }

    ExpectedL<std::string> git_fetch_from_remote_registry(const VcpkgPaths& paths,
                                                          StringView repo,
                                                          StringView reference)
    {
        const auto tracking_ref = RemoteRegistryTrackingRef::from_repo_and_reference(paths.get_filesystem(), repo, reference);
        std::string commit;
        return git_fetch_remote_registry_impl(paths, repo, reference, &tracking_ref, &commit).map([&commit](Unit) {
            return std::move(commit);
        });
    }

    Registry::Registry(std::vector<std::string>&& patterns, std::unique_ptr<RegistryImplementation>&& impl)
        : patterns_(std::move(patterns)), implementation_(std::move(impl))
    {
        Util::sort_unique_erase(patterns_);
        Checks::check_exit(VCPKG_LINE_INFO, implementation_ != nullptr);
    }

    const RegistryImplementation* RegistrySet::registry_for_port(StringView name) const
    {
        auto candidates = registries_for_port(name);
        if (candidates.empty())
        {
            return default_registry();
        }

        return candidates[0];
    }

    size_t package_pattern_match(StringView name, StringView pattern)
    {
        const auto pattern_size = pattern.size();
        const auto maybe_star_index = pattern_size - 1;
        if (pattern_size != 0 && pattern[maybe_star_index] == '*')
        {
            // pattern ends in wildcard
            if (name.size() >= maybe_star_index && std::equal(pattern.begin(), pattern.end() - 1, name.begin()))
            {
                return pattern_size;
            }
        }
        else if (name == pattern)
        {
            // exact match is like matching "infinity" prefix
            return SIZE_MAX;
        }

        return 0;
    }

    std::vector<const RegistryImplementation*> RegistrySet::registries_for_port(StringView name) const
    {
        struct RegistryCandidate
        {
            const RegistryImplementation* impl;
            std::size_t matched_prefix;
        };

        std::vector<RegistryCandidate> candidates;
        for (auto&& registry : registries())
        {
            std::size_t longest_prefix = 0;
            for (auto&& pattern : registry.patterns())
            {
                longest_prefix = std::max(longest_prefix, package_pattern_match(name, pattern));
            }

            if (longest_prefix != 0)
            {
                candidates.push_back({&registry.implementation(), longest_prefix});
            }
        }

        if (candidates.empty())
        {
            return std::vector<const RegistryImplementation*>();
        }

        std::stable_sort(
            candidates.begin(), candidates.end(), [](const RegistryCandidate& lhs, const RegistryCandidate& rhs) {
                return lhs.matched_prefix > rhs.matched_prefix;
            });

        return Util::fmap(std::move(candidates), [](const RegistryCandidate& target) { return target.impl; });
    }

    ExpectedL<Optional<Version>> RegistrySet::baseline_for_port(StringView port_name) const
    {
        auto impl = registry_for_port(port_name);
        if (!impl) return msg::format_error(msgNoRegistryForPort, msg::package_name = port_name);
        return impl->get_baseline_version(port_name);
    }

    void RegistrySet::prefetch_ports(View<VersionSpec> ports) const
    {
        if (ports.size() < 2)
        {
            return;
        }

        std::map<const RegistryImplementation*, std::vector<VersionSpec>> by_registry;
        for (const auto& spec : ports)
        {
            if (const auto* impl = registry_for_port(spec.port_name))
            {
                by_registry[impl].push_back(spec);
            }
        }

        for (const auto& entry : by_registry)
        {
            entry.first->prefetch_ports(entry.second);
        }
    }

    bool RegistrySet::is_default_builtin_registry() const
    {
        return default_registry_ && default_registry_->kind() == JsonIdBuiltinFiles;
    }
    bool RegistrySet::has_modifications() const { return !registries_.empty() || !is_default_builtin_registry(); }
} // namespace vcpkg

namespace
{
    void remove_unreachable_port_names_by_patterns(std::vector<std::string>& result,
                                                   std::size_t start_at,
                                                   View<std::string> patterns)
    {
        // Remove names in result[start_at .. end] which no package pattern matches
        result.erase(std::remove_if(result.begin() + start_at,
                                    result.end(),
                                    [&](const std::string& name) {
                                        return std::none_of(
                                            patterns.begin(), patterns.end(), [&](const std::string& pattern) {
                                                return package_pattern_match(name, pattern) != 0;
                                            });
                                    }),
                     result.end());
    }
} // unnamed namespace

namespace vcpkg
{
    ExpectedL<std::vector<std::string>> RegistrySet::get_all_reachable_port_names() const
    {
        std::vector<std::string> result;
        for (const auto& registry : registries())
        {
            const auto start_at = result.size();
            auto this_append = registry.implementation().append_all_port_names(result);
            if (!this_append)
            {
                return std::move(this_append).error();
            }

            remove_unreachable_port_names_by_patterns(result, start_at, registry.patterns());
        }

        if (auto registry = default_registry())
        {
            auto this_append = registry->append_all_port_names(result);
            if (!this_append)
            {
                return std::move(this_append).error();
            }
        }

        Util::sort_unique_erase(result);
        return result;
    }

    ExpectedL<std::vector<std::string>> RegistrySet::get_all_known_reachable_port_names_no_network() const
    {
        std::vector<std::string> result;
        for (const auto& registry : registries())
        {
            const auto start_at = result.size();
            const auto patterns = registry.patterns();
            auto maybe_append = registry.implementation().try_append_all_port_names_no_network(result);
            auto append = maybe_append.get();
            if (!append)
            {
                return std::move(maybe_append).error();
            }

            if (*append)
            {
                remove_unreachable_port_names_by_patterns(result, start_at, patterns);
            }

            // Include exact match patterns as well, since a cached snapshot may predate
            // a newly configured package or enumeration may have been unavailable.
            std::remove_copy_if(patterns.begin(),
                                patterns.end(),
                                std::back_inserter(result),
                                [&](const std::string& package_pattern) -> bool {
                                    return package_pattern.empty() || package_pattern.back() == '*';
                                });
        }

        if (auto registry = default_registry())
        {
            auto maybe_append = registry->try_append_all_port_names_no_network(result);
            if (!maybe_append)
            {
                return std::move(maybe_append).error();
            }
        }

        Util::sort_unique_erase(result);
        return result;
    }
} // namespace vcpkg

namespace
{
    ExpectedL<Optional<std::vector<GitVersionDbEntry>>> load_git_versions_file_impl(const ReadOnlyFilesystem& fs,
                                                                                    const Path& versions_file_path)
    {
        std::error_code ec;
        auto contents = fs.read_contents(versions_file_path, ec);
        if (ec)
        {
            if (is_not_found_errc(ec))
            {
                return nullopt;
            }

            return format_filesystem_call_error(ec, "read_contents", {versions_file_path});
        }

        return Json::parse_object(contents, versions_file_path)
            .then([&](Json::Object&& versions_json) -> ExpectedL<Optional<std::vector<GitVersionDbEntry>>> {
                auto maybe_versions_array = versions_json.get(JsonIdVersions);
                if (!maybe_versions_array || !maybe_versions_array->is_array())
                {
                    return msg::format_error(msgFailedToParseNoVersionsArray, msg::path = versions_file_path);
                }

                std::vector<GitVersionDbEntry> db_entries;
                GitVersionDbEntryArrayDeserializer deserializer{};
                Json::Reader r(versions_file_path);
                r.visit_in_key(*maybe_versions_array, JsonIdVersions, db_entries, deserializer);
                if (r.messages().any_errors())
                {
                    return r.messages().join();
                }

                return db_entries;
            });
    }

    ExpectedL<Optional<std::vector<FilesystemVersionDbEntry>>> load_filesystem_versions_file_impl(
        const ReadOnlyFilesystem& fs, const Path& versions_file_path, const Path& registry_root)
    {
        std::error_code ec;
        auto contents = fs.read_contents(versions_file_path, ec);
        if (ec)
        {
            if (is_not_found_errc(ec))
            {
                return nullopt;
            }

            return format_filesystem_call_error(ec, "read_contents", {versions_file_path});
        }

        return Json::parse_object(contents, versions_file_path)
            .then([&](Json::Object&& versions_json) -> ExpectedL<Optional<std::vector<FilesystemVersionDbEntry>>> {
                auto maybe_versions_array = versions_json.get(JsonIdVersions);
                if (!maybe_versions_array || !maybe_versions_array->is_array())
                {
                    return msg::format_error(msgFailedToParseNoVersionsArray, msg::path = versions_file_path);
                }

                std::vector<FilesystemVersionDbEntry> db_entries;
                FilesystemVersionDbEntryArrayDeserializer deserializer{registry_root};
                Json::Reader r(versions_file_path);
                r.visit_in_key(*maybe_versions_array, JsonIdVersions, db_entries, deserializer);
                if (r.messages().any_errors())
                {
                    return r.messages().join();
                }

                return db_entries;
            });
    }
} // unnamed namespace

namespace vcpkg
{
    GitVersionsLoadResult load_git_versions_file(const ReadOnlyFilesystem& fs,
                                                 const Path& registry_versions,
                                                 StringView port_name)
    {
        auto versions_file_path = registry_versions / relative_path_to_versions(port_name);
        auto result = load_git_versions_file_impl(fs, versions_file_path);
        if (!result)
        {
            result.error()
                .append_raw('\n')
                .append_raw(NotePrefix)
                .append(msgWhileParsingVersionsForPort, msg::package_name = port_name, msg::path = versions_file_path);
        }

        return {std::move(result), std::move(versions_file_path)};
    }

    FullGitVersionsDatabase::FullGitVersionsDatabase(
        const ReadOnlyFilesystem& fs,
        const Path& registry_versions,
        std::map<std::string, GitVersionsLoadResult, std::less<>>&& initial)
        : m_fs(&fs), m_registry_versions(registry_versions), m_cache(std::move(initial))
    {
    }

    FullGitVersionsDatabase::FullGitVersionsDatabase(FullGitVersionsDatabase&&) = default;
    FullGitVersionsDatabase& FullGitVersionsDatabase::operator=(FullGitVersionsDatabase&&) = default;

    const GitVersionsLoadResult& FullGitVersionsDatabase::lookup(StringView port_name)
    {
        auto it = m_cache.lower_bound(port_name);
        if (it != m_cache.end() && port_name >= it->first)
        {
            return it->second;
        }

        return m_cache.emplace_hint(it, port_name, load_git_versions_file(*m_fs, m_registry_versions, port_name))
            ->second;
    }

    const std::map<std::string, GitVersionsLoadResult, std::less<>>& FullGitVersionsDatabase::cache() const
    {
        return m_cache;
    }

    ExpectedL<FullGitVersionsDatabase> load_all_git_versions_files(const ReadOnlyFilesystem& fs,
                                                                   const Path& registry_versions)
    {
        auto maybe_letter_directories = fs.try_get_directories_non_recursive(registry_versions);
        auto letter_directories = maybe_letter_directories.get();
        if (!letter_directories)
        {
            return std::move(maybe_letter_directories).error();
        }

        std::map<std::string, GitVersionsLoadResult, std::less<>> initial_result;
        for (auto&& letter_directory : *letter_directories)
        {
            auto maybe_versions_files = fs.try_get_files_non_recursive(letter_directory);
            auto versions_files = maybe_versions_files.get();
            if (!versions_files)
            {
                return std::move(maybe_versions_files).error();
            }

            for (auto&& versions_file : *versions_files)
            {
                auto port_name_json = versions_file.filename();
                static constexpr StringLiteral dot_json = ".json";
                if (!port_name_json.ends_with(dot_json))
                {
                    continue;
                }

                StringView port_name{port_name_json.data(), port_name_json.size() - dot_json.size()};
                auto maybe_port_versions = load_git_versions_file_impl(fs, versions_file);
                if (!maybe_port_versions)
                {
                    maybe_port_versions.error()
                        .append_raw('\n')
                        .append_raw(NotePrefix)
                        .append(
                            msgWhileParsingVersionsForPort, msg::package_name = port_name, msg::path = versions_file);
                }

                initial_result.emplace(port_name, GitVersionsLoadResult{std::move(maybe_port_versions), versions_file});
            }
        }

        return FullGitVersionsDatabase{fs, registry_versions, std::move(initial_result)};
    }

    ExpectedL<Optional<std::vector<FilesystemVersionDbEntry>>> load_filesystem_versions_file(
        const ReadOnlyFilesystem& fs, const Path& registry_versions, StringView port_name, const Path& registry_root)
    {
        auto versions_file_path = registry_versions / relative_path_to_versions(port_name);
        auto result = load_filesystem_versions_file_impl(fs, versions_file_path, registry_root);
        if (!result)
        {
            result.error()
                .append_raw('\n')
                .append_raw(NotePrefix)
                .append(msgWhileParsingVersionsForPort, msg::package_name = port_name, msg::path = versions_file_path);
        }

        return result;
    }

    ExpectedL<Baseline> get_builtin_baseline(const VcpkgPaths& paths)
    {
        return load_baseline_versions(paths.get_filesystem(), paths.builtin_registry_versions / FileBaselineDotJson);
    }

    std::unique_ptr<RegistryImplementation> make_builtin_registry(const VcpkgPaths& paths)
    {
        if (paths.use_git_default_registry())
        {
            return std::make_unique<BuiltinErrorRegistry>();
        }
        else
        {
            return std::make_unique<BuiltinFilesRegistry>(paths);
        }
    }
    std::unique_ptr<RegistryImplementation> make_builtin_registry(const VcpkgPaths& paths, std::string baseline)
    {
        if (paths.use_git_default_registry())
        {
            return std::make_unique<GitRegistry>(
                paths, builtin_registry_git_url.to_string(), "HEAD", std::move(baseline));
        }
        else
        {
            return std::make_unique<BuiltinGitRegistry>(paths, std::move(baseline));
        }
    }
    std::unique_ptr<RegistryImplementation> make_git_registry(const VcpkgPaths& paths,
                                                              std::string repo,
                                                              std::string reference,
                                                              std::string baseline)
    {
        return std::make_unique<GitRegistry>(paths, std::move(repo), std::move(reference), std::move(baseline));
    }
    std::unique_ptr<RegistryImplementation> make_filesystem_registry(const ReadOnlyFilesystem& fs,
                                                                     Path path,
                                                                     std::string baseline)
    {
        return std::make_unique<FilesystemRegistry>(fs, std::move(path), std::move(baseline));
    }

    LocalizedString FilesystemVersionDbEntryDeserializer::type_name() const
    {
        return msg::format(msgAVersionDatabaseEntry);
    }
    View<StringLiteral> FilesystemVersionDbEntryDeserializer::valid_fields() const noexcept
    {
        static constexpr StringLiteral fields[] = {VCPKG_SCHEMED_DESERIALIZER_FIELDS, JsonIdPath};
        return fields;
    }

    Optional<FilesystemVersionDbEntry> FilesystemVersionDbEntryDeserializer::visit_object(Json::Reader& r,
                                                                                          const Json::Object& obj) const
    {
        FilesystemVersionDbEntry ret;
        ret.version = visit_required_schemed_version(type_name(), r, obj);

        std::string path_res_storage;
        r.required_object_field(
            type_name(), obj, JsonIdPath, path_res_storage, RegistryPathStringDeserializer::instance);
        StringView path_res{path_res_storage};
        if (!path_res.starts_with("$/"))
        {
            r.add_generic_error(msg::format(msgARegistryPath), msg::format(msgARegistryPathMustStartWithDollar));
            return nullopt;
        }

        if (path_res.contains('\\') || path_res.contains("//"))
        {
            r.add_generic_error(msg::format(msgARegistryPath),
                                msg::format(msgARegistryPathMustBeDelimitedWithForwardSlashes));
            return nullopt;
        }

        auto first = path_res.begin();
        const auto last = path_res.end();
        for (const char* candidate;; first = candidate)
        {
            candidate = std::find(first, last, '/');
            if (candidate == last)
            {
                break;
            }

            ++candidate;
            if (candidate == last)
            {
                break;
            }

            if (*candidate != '.')
            {
                continue;
            }

            ++candidate;
            if (candidate == last || *candidate == '/')
            {
                r.add_generic_error(msg::format(msgARegistryPath), msg::format(msgARegistryPathMustNotHaveDots));
                return nullopt;
            }

            if (*candidate != '.')
            {
                first = candidate;
                continue;
            }

            ++candidate;
            if (candidate == last || *candidate == '/')
            {
                r.add_generic_error(msg::format(msgARegistryPath), msg::format(msgARegistryPathMustNotHaveDots));
                return nullopt;
            }
        }

        ret.p = registry_root / path_res.substr(2);

        return ret;
    }

    LocalizedString FilesystemVersionDbEntryArrayDeserializer::type_name() const
    {
        return msg::format(msgAnArrayOfVersions);
    }

    Optional<std::vector<FilesystemVersionDbEntry>> FilesystemVersionDbEntryArrayDeserializer::visit_array(
        Json::Reader& r, const Json::Array& arr) const
    {
        return r.array_elements(arr, underlying);
    }

    LocalizedString GitVersionDbEntryDeserializer::type_name() const { return msg::format(msgAVersionDatabaseEntry); }
    View<StringLiteral> GitVersionDbEntryDeserializer::valid_fields() const noexcept
    {
        static constexpr StringLiteral fields[] = {VCPKG_SCHEMED_DESERIALIZER_FIELDS, JsonIdGitTree};
        return fields;
    }

    Optional<GitVersionDbEntry> GitVersionDbEntryDeserializer::visit_object(Json::Reader& r,
                                                                            const Json::Object& obj) const
    {
        GitVersionDbEntry ret;
        ret.version = visit_required_schemed_version(type_name(), r, obj);
        r.required_object_field(type_name(), obj, JsonIdGitTree, ret.git_tree, GitTreeStringDeserializer::instance);
        return ret;
    }

    LocalizedString GitVersionDbEntryArrayDeserializer::type_name() const { return msg::format(msgAnArrayOfVersions); }

    Optional<std::vector<GitVersionDbEntry>> GitVersionDbEntryArrayDeserializer::visit_array(
        Json::Reader& r, const Json::Array& arr) const
    {
        return r.array_elements(arr, GitVersionDbEntryDeserializer());
    }
}
