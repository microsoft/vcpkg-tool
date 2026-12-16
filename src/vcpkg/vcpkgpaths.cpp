#include <vcpkg/base/fwd/message_sinks.h>

#include <vcpkg/base/contractual-constants.h>
#include <vcpkg/base/downloads.h>
#include <vcpkg/base/expected.h>
#include <vcpkg/base/files.h>
#include <vcpkg/base/fmt.h>
#include <vcpkg/base/git.h>
#include <vcpkg/base/hash.h>
#include <vcpkg/base/jsonreader.h>
#include <vcpkg/base/lazy.h>
#include <vcpkg/base/messages.h>
#include <vcpkg/base/system.debug.h>
#include <vcpkg/base/system.h>
#include <vcpkg/base/system.process.h>
#include <vcpkg/base/util.h>

#include <vcpkg/archives.h>
#include <vcpkg/binarycaching.h>
#include <vcpkg/binaryparagraph.h>
#include <vcpkg/bundlesettings.h>
#include <vcpkg/commands.build.h>
#include <vcpkg/commands.h>
#include <vcpkg/commands.version.h>
#include <vcpkg/configuration.h>
#include <vcpkg/documentation.h>
#include <vcpkg/installedpaths.h>
#include <vcpkg/metrics.h>
#include <vcpkg/packagespec.h>
#include <vcpkg/registries.h>
#include <vcpkg/sourceparagraph.h>
#include <vcpkg/tools.h>
#include <vcpkg/vcpkgcmdarguments.h>
#include <vcpkg/vcpkgpaths.h>
#include <vcpkg/visualstudio.h>

#include <map>

namespace
{
    using namespace vcpkg;

    Path process_input_directory_impl(const ReadOnlyFilesystem& filesystem,
                                      const Path& root,
                                      const std::string* option,
                                      StringLiteral name,
                                      LineInfo li)
    {
        if (option)
        {
            return filesystem.almost_canonical(*option, li);
        }
        else
        {
            return root / name;
        }
    }

    Path process_input_directory(const ReadOnlyFilesystem& filesystem,
                                 const Path& root,
                                 const std::string* option,
                                 StringLiteral name,
                                 LineInfo li)
    {
        auto result = process_input_directory_impl(filesystem, root, option, name, li);
        Debug::print("Using ", name, "-root: ", result, '\n');
        return result;
    }

    Path process_output_directory(const ReadOnlyFilesystem& fs, const std::string* option, const Path& default_path)
    {
        return fs.almost_canonical(option ? Path(*option) : default_path, VCPKG_LINE_INFO);
    }

    ManifestAndPath load_manifest(const ReadOnlyFilesystem& fs, const Path& manifest_dir)
    {
        std::error_code ec;
        auto manifest_path = manifest_dir / "vcpkg.json";
        auto maybe_manifest_object = fs.try_read_contents(manifest_path).then([](FileContents&& contents) {
            return Json::parse_object(contents.content, contents.origin);
        });

        if (auto manifest_object = maybe_manifest_object.get())
        {
            return ManifestAndPath{std::move(*manifest_object), std::move(manifest_path)};
        }

        Checks::msg_exit_with_message(VCPKG_LINE_INFO,
                                      msg::format(msgFailedToLoadManifest, msg::path = manifest_dir)
                                          .append_raw('\n')
                                          .append(maybe_manifest_object.error()));
    }

    static Optional<ManifestConfiguration> config_from_manifest(const Optional<ManifestAndPath>& manifest_doc)
    {
        if (auto manifest = manifest_doc.get())
        {
            return parse_manifest_configuration(manifest->manifest, manifest->path, out_sink)
                .value_or_exit(VCPKG_LINE_INFO);
        }
        return nullopt;
    }

    static void append_overlays(std::vector<Path>& result,
                                const ReadOnlyFilesystem& fs,
                                const std::vector<std::string>& overlay_entries,
                                const Path& relative_root,
                                const Path& config_directory,
                                bool forbid_dot)
    {
        for (auto&& entry : overlay_entries)
        {
            if (forbid_dot && entry == ".")
            {
                Checks::msg_exit_with_error(VCPKG_LINE_INFO, msgErrorManifestMustDifferFromOverlayDot);
            }

            auto full_entry = relative_root / entry;
            if (forbid_dot && (fs.almost_canonical(full_entry, VCPKG_LINE_INFO) / "") == (config_directory / ""))
            {
                Checks::msg_exit_with_error(
                    VCPKG_LINE_INFO, msgErrorManifestMustDifferFromOverlay, msg::path = config_directory);
            }

            result.push_back(std::move(full_entry));
        }
    }

    // Merges overlay settings from the 3 major sources in the usual priority order, where command line wins first, then
    // manifest, then environment. The parameter order is specifically chosen to group information that comes from the
    // manifest together and make parameter order confusion less likely to compile.
    static std::vector<Path> merge_overlays(const ReadOnlyFilesystem& fs,
                                            const std::vector<std::string>& cli_overlays,
                                            const std::vector<std::string>& env_overlays,
                                            const Path& original_cwd,
                                            bool forbid_config_dot,
                                            const std::vector<std::string>& config_overlays,
                                            const Path& config_directory)
    {
        std::vector<Path> result;
        result.reserve(cli_overlays.size() + config_overlays.size() + env_overlays.size());
        append_overlays(result, fs, cli_overlays, original_cwd, config_directory, false);
        append_overlays(result, fs, config_overlays, config_directory, config_directory, forbid_config_dot);
        append_overlays(result, fs, env_overlays, original_cwd, config_directory, false);
        return result;
    }

    ConfigurationAndSource merge_validate_configs(Optional<ManifestConfiguration>&& manifest_data,
                                                  const Path& manifest_dir,
                                                  Optional<Configuration>&& config_data,
                                                  const Path& config_dir,
                                                  const VcpkgPaths& paths)
    {
        ConfigurationAndSource ret;

        if (auto manifest = manifest_data.get())
        {
            if (auto config = manifest->config.get())
            {
                if (manifest->builtin_baseline && config->default_reg)
                {
                    Checks::msg_exit_with_error(VCPKG_LINE_INFO, msgBaselineConflict);
                }

                config->validate_as_active();
                if (config_data.has_value())
                {
                    DiagnosticLine{DiagKind::Error,
                                   config_dir / FileVcpkgConfigurationDotJson,
                                   msg::format(msgAmbiguousConfig,
                                               msg::json_field = configuration_source_field(manifest->config_source))}
                        .print_to(stderr_sink);
                    DiagnosticLine{DiagKind::Note, manifest_dir / FileVcpkgDotJson, msg::format(msgManifestHere)}
                        .print_to(stderr_sink);
                    Checks::exit_fail(VCPKG_LINE_INFO);
                }

                ret = ConfigurationAndSource{std::move(*config), config_dir, manifest->config_source};
            }
        }

        if (auto config = config_data.get())
        {
            config->validate_as_active();

            ret = ConfigurationAndSource{std::move(*config), config_dir, ConfigurationSource::VcpkgConfigurationFile};
        }

        if (auto manifest = manifest_data.get())
        {
            if (auto p_baseline = manifest->builtin_baseline.get())
            {
                get_global_metrics_collector().track_define(DefineMetric::ManifestBaseline);
                if (!is_git_sha(*p_baseline))
                {
                    get_global_metrics_collector().track_define(DefineMetric::VersioningErrorBaseline);
                    Checks::msg_exit_with_message(VCPKG_LINE_INFO,
                                                  msg::format(msgInvalidBuiltInBaseline, msg::value = *p_baseline)
                                                      .append_raw(paths.get_current_git_sha_baseline_message()));
                }

                if (ret.config.default_reg)
                {
                    msg::write_unlocalized_text_to_stderr(Color::warning,
                                                          LocalizedString::from_raw(WarningPrefix)
                                                              .append(msgAttemptingToSetBuiltInBaseline)
                                                              .append_raw('\n'));
                }
                else
                {
                    auto& default_reg = ret.config.default_reg.emplace();
                    default_reg.kind.emplace(JsonIdBuiltin);
                    default_reg.baseline.emplace(std::move(*p_baseline));
                }
            }
        }

        const auto& final_config = ret.config;
        const bool has_ports_registries =
            Util::any_of(final_config.registries, [](const RegistryConfig& reg) { return reg.kind != JsonIdArtifact; });
        if (has_ports_registries)
        {
            const auto default_registry = final_config.default_reg.get();
            const bool is_null_default = (default_registry) ? !default_registry->kind.has_value() : false;
            const bool has_baseline = (default_registry) ? default_registry->baseline.has_value() : false;
            if (!is_null_default && !has_baseline)
            {
                auto origin = ret.directory / configuration_source_file_name(ret.source);
                msg::write_unlocalized_text_to_stderr(Color::error,
                                                      msg::format(msgConfigurationErrorRegistriesWithoutBaseline,
                                                                  msg::path = origin,
                                                                  msg::url = vcpkg::docs::registries_url));
                Checks::exit_fail(VCPKG_LINE_INFO);
            }
        }

        return ret;
    }

    Optional<Path> maybe_get_tmp_path(const ReadOnlyFilesystem& fs,
                                      const Optional<InstalledPaths>& installed,
                                      const Path& root,
                                      bool root_read_only,
                                      const std::string* arg_path,
                                      StringLiteral root_subpath,
                                      StringLiteral readonly_subpath,
                                      LineInfo li)
    {
        if (arg_path)
        {
            return fs.almost_canonical(*arg_path, li);
        }
        else if (root_read_only)
        {
            if (auto i = installed.get())
            {
                return fs.almost_canonical(i->vcpkg_dir() / readonly_subpath, li);
            }
            else
            {
                return nullopt;
            }
        }
        else
        {
            return fs.almost_canonical(root / root_subpath, li);
        }
    }

    Path compute_manifest_dir(const ReadOnlyFilesystem& fs, const VcpkgCmdArguments& args, const Path& original_cwd)
    {
        if (args.force_classic_mode.value_or(false))
        {
            return Path{};
        }

        if (auto manifest_root_dir = args.manifest_root_dir.get())
        {
            return fs.almost_canonical(*manifest_root_dir, VCPKG_LINE_INFO);
        }

        return fs.find_file_recursively_up(original_cwd, FileVcpkgDotJson, VCPKG_LINE_INFO);
    }

    // This structure holds members for VcpkgPathsImpl that don't require explicit initialization/destruction
    struct VcpkgPathsImplStage0
    {
        Lazy<TripletDatabase> triplets_db;
        Lazy<ToolsetsInformation> toolsets;
        Lazy<std::map<std::string, std::string>> cmake_script_hashes;
        Lazy<std::string> ports_cmake_hash;
    };

    Path compute_registries_cache_root(const ReadOnlyFilesystem& fs, const VcpkgCmdArguments& args)
    {
        Path ret;
        if (auto registries_cache_dir = args.registries_cache_dir.get())
        {
            get_global_metrics_collector().track_define(DefineMetric::X_VcpkgRegistriesCache);
            ret = *registries_cache_dir;
            const auto status = real_filesystem.status(ret, VCPKG_LINE_INFO);

            if (!vcpkg::is_directory(status))
            {
                Checks::msg_exit_with_message(
                    VCPKG_LINE_INFO, msgVcpkgRegistriesCacheIsNotDirectory, msg::path = ret.native());
            }

            if (!ret.is_absolute())
            {
                Checks::msg_exit_with_message(VCPKG_LINE_INFO, msgPathMustBeAbsolute, msg::path = ret.native());
            }
        }
        else
        {
            ret = get_platform_cache_vcpkg().value_or_exit(VCPKG_LINE_INFO) / "registries";
        }

        return fs.almost_canonical(ret, VCPKG_LINE_INFO);
    }

    // This structure holds members that
    // 1. Do not have any inter-member dependencies
    // 2. Are const (and therefore initialized in the initializer list)
    struct VcpkgPathsImplStage1 : VcpkgPathsImplStage0
    {
        VcpkgPathsImplStage1(const Filesystem& fs,
                             const VcpkgCmdArguments& args,
                             const BundleSettings& bundle,
                             const Path& root,
                             const Path& original_cwd)
            : m_fs(fs)
            , m_ff_settings(args.feature_flag_settings())
            , m_manifest_dir(compute_manifest_dir(fs, args, original_cwd))
            , m_bundle(bundle)
            , m_asset_cache_settings(
                  parse_download_configuration(args.asset_sources_template()).value_or_exit(VCPKG_LINE_INFO))
            , m_builtin_ports(process_output_directory(fs, args.builtin_ports_root_dir.get(), root / "ports"))
            , m_default_vs_path(args.default_visual_studio_path
                                    .map([&fs](const std::string& default_visual_studio_path) {
                                        return fs.almost_canonical(default_visual_studio_path, VCPKG_LINE_INFO);
                                    })
                                    .value_or(Path{}))
            , scripts(process_input_directory(fs, root, args.scripts_root_dir.get(), "scripts", VCPKG_LINE_INFO))
            , m_registries_cache(compute_registries_cache_root(fs, args))
        {
            Debug::println("Using builtin-ports: ", m_builtin_ports);
        }

        const Filesystem& m_fs;
        const FeatureFlagSettings m_ff_settings;
        const Path m_manifest_dir;
        const BundleSettings m_bundle;
        const AssetCachingSettings m_asset_cache_settings;
        const Path m_builtin_ports;
        const Path m_default_vs_path;
        const Path scripts;
        const Path m_registries_cache;
    };

    Optional<InstalledPaths> compute_installed(const ReadOnlyFilesystem& fs,
                                               const VcpkgCmdArguments& args,
                                               const Path& root,
                                               bool root_read_only,
                                               const Path& manifest_dir)
    {
        if (manifest_dir.empty())
        {
            if (!root_read_only)
            {
                return InstalledPaths{process_output_directory(fs, args.install_root_dir.get(), root / "installed")};
            }
        }
        else
        {
            return InstalledPaths{
                process_output_directory(fs, args.install_root_dir.get(), manifest_dir / "vcpkg_installed")};
        }
        return nullopt;
    }

    Path compute_downloads_root(const ReadOnlyFilesystem& fs,
                                const VcpkgCmdArguments& args,
                                const Path& root,
                                bool root_read_only)
    {
        Path ret;
        if (auto downloads_root_dir = args.downloads_root_dir.get())
        {
            ret = *downloads_root_dir;
        }
        else if (root_read_only)
        {
            ret = get_platform_cache_vcpkg().value_or_exit(VCPKG_LINE_INFO) / "downloads";
        }
        else
        {
            ret = root / "downloads";
        }

        return fs.almost_canonical(ret, VCPKG_LINE_INFO);
    }

    // Guaranteed to return non-empty
    Path determine_root(const ReadOnlyFilesystem& fs, const Path& original_cwd, const VcpkgCmdArguments& args)
    {
        Path ret;
        if (auto vcpkg_root_dir_arg = args.vcpkg_root_dir_arg.get())
        {
            ret = fs.almost_canonical(*vcpkg_root_dir_arg, VCPKG_LINE_INFO);
        }
        else
        {
            const auto canonical_current_exe = fs.almost_canonical(get_exe_path_of_current_process(), VCPKG_LINE_INFO);
            ret = fs.find_file_recursively_up(original_cwd, ".vcpkg-root", VCPKG_LINE_INFO);
            if (ret.empty())
            {
                ret = fs.find_file_recursively_up(canonical_current_exe, ".vcpkg-root", VCPKG_LINE_INFO);
            }

            if (auto vcpkg_root_dir_env = args.vcpkg_root_dir_env.get())
            {
                auto canonical_root_dir_env = fs.almost_canonical(*vcpkg_root_dir_env, VCPKG_LINE_INFO);
                if (ret.empty())
                {
                    ret = std::move(canonical_root_dir_env);
                }
                else if (ret != canonical_root_dir_env)
                {
                    msg::write_unlocalized_text_to_stderr(Color::warning,
                                                          LocalizedString::from_raw(WarningPrefix)
                                                              .append(msgIgnoringVcpkgRootEnvironment,
                                                                      msg::path = *vcpkg_root_dir_env,
                                                                      msg::actual = ret,
                                                                      msg::value = canonical_current_exe)
                                                              .append_raw('\n'));
                }
            }
        }

        if (ret.empty())
        {
            Checks::msg_exit_with_error(VCPKG_LINE_INFO, msgErrorMissingVcpkgRoot);
        }

        return ret;
    }

    Path preferred_current_path(const ReadOnlyFilesystem& fs)
    {
#if defined(_WIN32)
        return vcpkg::win32_fix_path_case(fs.current_path(VCPKG_LINE_INFO));
#else
        return fs.current_path(VCPKG_LINE_INFO);
#endif
    }
} // unnamed namespace

namespace vcpkg
{
    void InstalledPaths::create_directories(const Filesystem& fs) const
    {
        fs.create_directories(root(), VCPKG_LINE_INFO);
        fs.create_directory(vcpkg_dir(), VCPKG_LINE_INFO);
        fs.create_directory(vcpkg_dir_info(), VCPKG_LINE_INFO);
        fs.create_directory(vcpkg_dir_updates(), VCPKG_LINE_INFO);
    }

    Path InstalledPaths::listfile_path(const BinaryParagraph& pgh) const
    {
        return this->vcpkg_dir_info() / (pgh.fullstem() + ".list");
    }

    struct VcpkgPathsImpl : VcpkgPathsImplStage1
    {
        VcpkgPathsImpl(const Filesystem& fs,
                       const VcpkgCmdArguments& args,
                       const BundleSettings bundle,
                       const Path& root,
                       const Path& original_cwd)
            : VcpkgPathsImplStage1(fs, args, bundle, root, original_cwd)
            , m_global_config(bundle.read_only ? get_user_configuration_home().value_or_exit(VCPKG_LINE_INFO) /
                                                     "vcpkg-configuration.json"
                                               : root / "vcpkg-configuration.json")
            // The legacy "git" cache was initialized without --object-format, so it may be SHA-256.
            , m_registries_work_tree_dir(m_registries_cache / "git-sha1")
            , m_registries_dot_git_dir(m_registries_work_tree_dir / ".git")
            , m_registries_sha256_work_tree_dir(m_registries_cache / "git-sha256")
            , m_registries_sha256_dot_git_dir(m_registries_cache / "git-sha256" / ".git")
            , m_registries_git_trees(m_registries_cache / "git-trees")
            , downloads(compute_downloads_root(fs, args, root, bundle.read_only))
            , tools(downloads / "tools")
            , m_installed(compute_installed(fs, args, root, bundle.read_only, m_manifest_dir))
            , buildtrees(maybe_get_tmp_path(fs,
                                            m_installed,
                                            root,
                                            m_bundle.read_only,
                                            args.buildtrees_root_dir.get(),
                                            "buildtrees",
                                            "blds",
                                            VCPKG_LINE_INFO))
            , packages(maybe_get_tmp_path(fs,
                                          m_installed,
                                          root,
                                          m_bundle.read_only,
                                          args.packages_root_dir.get(),
                                          "packages",
                                          "pkgs",
                                          VCPKG_LINE_INFO))
            , m_tool_cache(get_tool_cache(
                  m_asset_cache_settings,
                  downloads,
                  args.tools_data_file.has_value() ? Path{*args.tools_data_file.get()} : scripts / "vcpkg-tools.json",
                  tools,
                  args.exact_abi_tools_versions.value_or(false) ? RequireExactVersions::YES : RequireExactVersions::NO))
            , m_env_cache(m_ff_settings.compiler_tracking)
            , triplets_dirs()
            , m_artifacts_dir(downloads / "artifacts")
        {
            if (auto i = m_installed.get())
            {
                Debug::print("Using installed-root: ", i->root(), '\n');
            }

            Debug::print("Using buildtrees-root: ", buildtrees.value_or("nullopt"), '\n');
            Debug::print("Using packages-root: ", packages.value_or("nullopt"), '\n');

            if (!m_manifest_dir.empty())
            {
                Debug::print("Using manifest-root: ", m_manifest_dir, '\n');
                m_manifest_doc = load_manifest(fs, m_manifest_dir);
            }
        }

        const Path m_global_config;
        const Path m_registries_work_tree_dir;
        const Path m_registries_dot_git_dir;
        const Path m_registries_sha256_work_tree_dir;
        const Path m_registries_sha256_dot_git_dir;
        const Path m_registries_git_trees;
        const Path downloads;
        const Path tools;
        const Optional<InstalledPaths> m_installed;
        const Optional<Path> buildtrees;
        const Optional<Path> packages;
        const std::unique_ptr<ToolCache> m_tool_cache;
        EnvCache m_env_cache;
        std::vector<Path> triplets_dirs;
        const Path m_artifacts_dir;

        Optional<ManifestAndPath> m_manifest_doc;
        ConfigurationAndSource m_config;
        std::map<RemoteRegistryTrackingRef, ExpectedL<std::string>> m_remote_registry_fetches;
        std::map<std::string, Optional<std::vector<std::string>>> m_remote_registry_cached_tree_files;
    };

    VcpkgPaths::VcpkgPaths(const Filesystem& filesystem, const VcpkgCmdArguments& args, const BundleSettings& bundle)
        : original_cwd(preferred_current_path(filesystem))
        , root(determine_root(filesystem, original_cwd, args))
        // this is used during the initialization of the below public members
        , m_pimpl(std::make_unique<VcpkgPathsImpl>(filesystem, args, bundle, root, original_cwd))
        , scripts(m_pimpl->scripts)
        , downloads(m_pimpl->downloads)
        , builtin_registry_versions(
              process_output_directory(filesystem, args.builtin_registry_versions_dir.get(), root / "versions"))
        , buildsystems(scripts / "buildsystems")
        , buildsystems_msbuild_targets(buildsystems / "msbuild" / "vcpkg.targets")
        , buildsystems_msbuild_props(buildsystems / "msbuild" / "vcpkg.props")
        , ports_cmake(filesystem.almost_canonical(scripts / "ports.cmake", VCPKG_LINE_INFO))
        , triplets(filesystem.almost_canonical(root / "triplets", VCPKG_LINE_INFO))
        , community_triplets(filesystem.almost_canonical(triplets / "community", VCPKG_LINE_INFO))
    {
        Debug::print("Using vcpkg-root: ", root, '\n');
        Debug::print("Using builtin-registry: ", builtin_registry_versions, '\n');
        Debug::print("Using downloads-root: ", downloads, '\n');

        auto config_dir = m_pimpl->m_manifest_dir.empty() ? root : m_pimpl->m_manifest_dir;
        const auto config_path = config_dir / "vcpkg-configuration.json";
        auto maybe_manifest_config = config_from_manifest(m_pimpl->m_manifest_doc);
        auto maybe_json_config =
            filesystem.exists(config_path, IgnoreErrors{})
                ? parse_configuration(filesystem.read_contents(config_path, IgnoreErrors{}), config_path, out_sink)
                : nullopt;

        m_pimpl->m_config = merge_validate_configs(
            std::move(maybe_manifest_config), m_pimpl->m_manifest_dir, std::move(maybe_json_config), config_dir, *this);
        overlay_ports.overlay_ports = merge_overlays(m_pimpl->m_fs,
                                                     args.cli_overlay_ports,
                                                     args.env_overlay_ports,
                                                     original_cwd,
                                                     true,
                                                     m_pimpl->m_config.config.overlay_ports,
                                                     m_pimpl->m_config.directory);
        overlay_triplets = merge_overlays(m_pimpl->m_fs,
                                          args.cli_overlay_triplets,
                                          args.env_overlay_triplets,
                                          original_cwd,
                                          false,
                                          m_pimpl->m_config.config.overlay_triplets,
                                          m_pimpl->m_config.directory);
        for (const auto& triplet : this->overlay_triplets)
        {
            m_pimpl->triplets_dirs.emplace_back(filesystem.almost_canonical(triplet, VCPKG_LINE_INFO));
        }

        m_pimpl->triplets_dirs.emplace_back(triplets);
        m_pimpl->triplets_dirs.emplace_back(community_triplets);
    }

    VcpkgPaths::~VcpkgPaths() = default;

    Path VcpkgPaths::build_dir(StringView package_name) const { return this->buildtrees() / package_name; }

    const TripletDatabase& VcpkgPaths::get_triplet_db() const
    {
        return m_pimpl->triplets_db.get_lazy([this]() -> TripletDatabase {
            std::vector<TripletFile> available_triplets;
            const Filesystem& fs = this->get_filesystem();
            for (auto&& triplets_dir : m_pimpl->triplets_dirs)
            {
                for (auto&& path : fs.get_regular_files_non_recursive(triplets_dir, VCPKG_LINE_INFO))
                {
                    if (Strings::case_insensitive_ascii_equals(path.extension(), ".cmake"))
                    {
                        available_triplets.emplace_back(path.stem(), triplets_dir);
                    }
                }
            }

            return TripletDatabase{triplets, community_triplets, std::move(available_triplets)};
        });
    }

    const std::map<std::string, std::string>& VcpkgPaths::get_cmake_script_hashes() const
    {
        return m_pimpl->cmake_script_hashes.get_lazy([this]() -> std::map<std::string, std::string> {
            auto& fs = this->get_filesystem();
            std::map<std::string, std::string> helpers;
            auto files = fs.get_regular_files_non_recursive(this->scripts / "cmake", VCPKG_LINE_INFO);
            for (auto&& file : files)
            {
                if (file.filename() == FileDotDsStore)
                {
                    continue;
                }
                helpers.emplace(file.stem().to_string(),
                                Hash::get_file_hash(fs, file, Hash::Algorithm::Sha256).value_or_exit(VCPKG_LINE_INFO));
            }
            return helpers;
        });
    }

    StringView VcpkgPaths::get_ports_cmake_hash() const
    {
        return m_pimpl->ports_cmake_hash.get_lazy([this]() -> std::string {
            return Hash::get_file_hash(get_filesystem(), ports_cmake, Hash::Algorithm::Sha256)
                .value_or_exit(VCPKG_LINE_INFO);
        });
    }

    const Optional<InstalledPaths>& VcpkgPaths::maybe_installed() const { return m_pimpl->m_installed; }
    const Optional<Path>& VcpkgPaths::maybe_buildtrees() const { return m_pimpl->buildtrees; }
    const Optional<Path>& VcpkgPaths::maybe_packages() const { return m_pimpl->packages; }

    const Path& VcpkgPaths::global_config() const { return m_pimpl->m_global_config; }

    const InstalledPaths& VcpkgPaths::installed() const
    {
        if (auto i = m_pimpl->m_installed.get())
        {
            return *i;
        }

        Checks::msg_exit_with_error(VCPKG_LINE_INFO,
                                    msg::format(msgVcpkgDisallowedClassicMode)
                                        .append_raw('\n')
                                        .append(msgSeeURL, msg::url = docs::troubleshoot_build_failures_url));
    }

    const Path& VcpkgPaths::buildtrees() const
    {
        if (auto i = m_pimpl->buildtrees.get())
        {
            return *i;
        }

        Checks::msg_exit_with_error(VCPKG_LINE_INFO,
                                    msg::format(msgVcpkgDisallowedClassicMode)
                                        .append_raw('\n')
                                        .append(msgSeeURL, msg::url = docs::troubleshoot_build_failures_url));
    }

    const Path& VcpkgPaths::packages() const
    {
        if (auto i = m_pimpl->packages.get())
        {
            return *i;
        }

        Checks::msg_exit_with_error(VCPKG_LINE_INFO,
                                    msg::format(msgVcpkgDisallowedClassicMode)
                                        .append_raw('\n')
                                        .append(msgSeeURL, msg::url = docs::troubleshoot_build_failures_url));
    }

    Path VcpkgPaths::baselines_output() const { return buildtrees() / "versioning_" / "baselines"; }
    Path VcpkgPaths::versions_output() const { return buildtrees() / "versioning_" / "versions"; }

    ExpectedL<Path> VcpkgPaths::versions_dot_git_dir() const
    {
        return m_pimpl->m_fs.try_find_file_recursively_up(builtin_registry_versions.parent_path(), ".git")
            .map([](Path&& dot_git_parent) { return std::move(dot_git_parent) / ".git"; });
    }

    static Command git_cmd_builder(const Path& git_tool_path, const Path& dot_git_dir, const Path& work_tree)
    {
        Command ret(git_tool_path);
        if (!dot_git_dir.empty())
        {
            ret.string_arg(Strings::concat("--git-dir=", dot_git_dir));
        }
        if (!work_tree.empty())
        {
            ret.string_arg(Strings::concat("--work-tree=", work_tree));
        }
        ret.string_arg("-c").string_arg("core.autocrlf=false");
        return ret;
    }

    enum class RegistriesObjectFormat
    {
        Sha1,
        Sha256
    };

    static RegistriesObjectFormat registries_object_format_from_sha(StringView sha)
    {
        return sha.size() == 64 ? RegistriesObjectFormat::Sha256 : RegistriesObjectFormat::Sha1;
    }

    static StringView git_tree_port_name_path_component(StringView port_name)
    {
        // Leave room for the Git tree hash and port files under Windows' MAX_PATH, including in LOCALAPPDATA.
        return port_name.substr(0, 32);
    }

    static StringView registries_object_format_name(RegistriesObjectFormat format)
    {
        switch (format)
        {
            case RegistriesObjectFormat::Sha1: return "sha1";
            case RegistriesObjectFormat::Sha256: return "sha256";
            default: Checks::unreachable(VCPKG_LINE_INFO);
        }
    }

    static Command git_registries_cache_init_cmd(const Path& git_tool_path,
                                                 const Path& dot_git_dir,
                                                 const Path& work_tree,
                                                 RegistriesObjectFormat object_format,
                                                 bool supports_object_format_option)
    {
        auto cmd = git_cmd_builder(git_tool_path, dot_git_dir, work_tree).string_arg("init");
        if (supports_object_format_option)
        {
            cmd.string_arg(fmt::format("--object-format={}", registries_object_format_name(object_format)));
        }

        return cmd;
    }

    // The tool cache reports version "0" when VCPKG_FORCE_SYSTEM_BINARIES is set; ask git directly in that case.
    static Optional<std::array<int, 3>> get_git_version(DiagnosticContext& context,
                                                        const ToolCache& tool_cache,
                                                        const Filesystem& fs,
                                                        const Path& git_tool_path)
    {
        if (const auto* cached_version = tool_cache.get_tool_version(context, fs, Tools::GIT))
        {
            if (*cached_version != "0")
            {
                if (auto parsed_cached_version = parse_tool_version_string(*cached_version))
                {
                    return parsed_cached_version;
                }
            }
        }

        auto version_cmd = Command{git_tool_path}.string_arg("--version");
        auto maybe_version_output = cmd_execute_and_capture_output(context, version_cmd);
        auto version_output = check_zero_exit_code(context, version_cmd, maybe_version_output);
        if (!version_output)
        {
            return nullopt;
        }

        auto parsed_version = parse_tool_version_string(*version_output);
        if (!parsed_version)
        {
            context.report_error_with_log(
                *version_output, msgGitUnexpectedCommandOutputCmd, msg::command_line = version_cmd.command_line());
        }

        return parsed_version;
    }

    // git 2.29 is the first version where SHA-256 repositories and `git init --object-format` are available.
    static bool git_supports_sha256(const std::array<int, 3>& version)
    {
        return version[0] > 2 || (version[0] == 2 && version[1] >= 29);
    }

    static bool initialize_registries_cache(DiagnosticContext& context,
                                            const ToolCache& tool_cache,
                                            const Filesystem& fs,
                                            const Path& git_tool_path,
                                            const Path& dot_git_dir,
                                            const Path& work_tree,
                                            RegistriesObjectFormat object_format,
                                            StringView repo)
    {
        if (fs.exists(dot_git_dir, IgnoreErrors{}))
        {
            return true;
        }

        const auto maybe_version = get_git_version(context, tool_cache, fs, git_tool_path);
        const auto* version = maybe_version.get();
        if (!version)
        {
            return false;
        }

        const bool supports_object_format_option = git_supports_sha256(*version);
        if (object_format == RegistriesObjectFormat::Sha256 && !supports_object_format_option)
        {
            // A plain `git init` would create a SHA-1 repository in the SHA-256 cache directory, which would then be
            // reused (and fail) even after git is upgraded.
            context.report_error(msg::format(msgGitRegistrySha256RequiresNewerGit,
                                             msg::url = repo,
                                             msg::path = git_tool_path,
                                             msg::version = fmt::join(*version, ".")));
            return false;
        }

        auto init_cmd = git_registries_cache_init_cmd(
            git_tool_path, dot_git_dir, work_tree, object_format, supports_object_format_option);
        RedirectedProcessLaunchSettings launch_settings;
        auto maybe_init_output = cmd_execute_and_capture_output(context, init_cmd, launch_settings);
        return check_zero_exit_code(context, init_cmd, maybe_init_output, launch_settings.echo_in_debug);
    }

    Optional<std::string> VcpkgPaths::get_scripts_version(DiagnosticContext& context) const
    {
        if (auto git_tool_path = get_tool_path(context, Tools::GIT))
        {
            const auto dot_git_dir = root / ".git";
            auto cmd = git_cmd_builder(*git_tool_path, dot_git_dir, dot_git_dir)
                           .string_arg("show")
                           .string_arg("--pretty=format:%h %cd (%cr)")
                           .string_arg("-s")
                           .string_arg("--date=short")
                           .string_arg("HEAD");

            auto maybe_output = cmd_execute_and_capture_output(context, cmd);
            if (auto* output = check_zero_exit_code(context, cmd, maybe_output))
            {
                return std::move(*output);
            }
        }

        return nullopt;
    }

    std::string VcpkgPaths::get_toolver_diagnostics() const
    {
        std::string ret;
        Strings::append(ret, "    vcpkg-tool version: ", vcpkg_executable_version, "\n");
        if (m_pimpl->m_bundle.read_only)
        {
            Strings::append(ret, "    vcpkg-readonly: true\n");
            const auto sha = get_current_git_sha();
            Strings::append(ret, "    vcpkg-scripts version: ", sha ? StringView(*sha.get()) : "unknown", "\n");
        }
        else
        {
            auto maybe_scripts_version = get_scripts_version(null_diagnostic_context);
            if (const auto scripts_version = maybe_scripts_version.get())
            {
                Strings::append(ret, "    vcpkg-scripts version: ", *scripts_version, "\n");
            }
            else
            {
                Strings::append(ret, "    vcpkg-scripts version: unknown\n");
            }
        }

        return ret;
    }

    const Filesystem& VcpkgPaths::get_filesystem() const { return m_pimpl->m_fs; }
    const AssetCachingSettings& VcpkgPaths::get_asset_cache_settings() const { return m_pimpl->m_asset_cache_settings; }
    const ToolCache& VcpkgPaths::get_tool_cache() const { return *m_pimpl->m_tool_cache; }
    const Path* VcpkgPaths::get_tool_path(DiagnosticContext& context, StringView tool) const
    {
        return m_pimpl->m_tool_cache->get_tool_path(context, m_pimpl->m_fs, tool);
    }
    const Path& VcpkgPaths::get_tool_path_required(StringView tool) const
    {
        if (auto tool_path = get_tool_path(console_diagnostic_context, tool))
        {
            return *tool_path;
        }

        Checks::exit_fail(VCPKG_LINE_INFO);
    }
    const std::string& VcpkgPaths::get_tool_version_required(StringView tool) const
    {
        if (const auto* tool_version =
                m_pimpl->m_tool_cache->get_tool_version(console_diagnostic_context, m_pimpl->m_fs, tool))
        {
            return *tool_version;
        }

        Checks::exit_fail(VCPKG_LINE_INFO);
    }

    ExpectedL<std::string> VcpkgPaths::get_current_git_sha() const
    {
        if (auto sha = m_pimpl->m_bundle.embedded_git_sha.get())
        {
            return {*sha, expected_left_tag};
        }

        SinkBufferedDiagnosticContext bdc{stderr_sink};
        if (auto git_tool_path = get_tool_path(bdc, Tools::GIT))
        {
            const auto dot_git_dir = root / ".git";
            auto cmd =
                git_cmd_builder(*git_tool_path, dot_git_dir, dot_git_dir).string_arg("rev-parse").string_arg("HEAD");
            auto maybe_output = cmd_execute_and_capture_output(bdc, cmd);
            if (auto output = check_zero_exit_code(bdc, cmd, maybe_output))
            {
                Strings::inplace_trim(*output);
                return std::move(*output);
            }
        }

        return LocalizedString::from_raw(bdc.to_string());
    }

    LocalizedString VcpkgPaths::get_current_git_sha_baseline_message() const
    {
        if (is_shallow_clone(null_diagnostic_context,
                             get_tool_path_required(Tools::GIT),
                             GitRepoLocator{GitRepoLocatorKind::CurrentDirectory, this->root})
                .value_or(false))
        {
            return LocalizedString::from_raw(
                DiagnosticLine{DiagKind::Note, this->root, msg::format(msgShallowRepositoryDetected)}.to_string());
        }

        auto maybe_cur_sha = get_current_git_sha();
        if (auto p_sha = maybe_cur_sha.get())
        {
            return msg::format(msgCurrentCommitBaseline, msg::commit_sha = *p_sha);
        }
        else
        {
            return msg::format(msgFailedToDetermineCurrentCommit).append_raw('\n').append_raw(maybe_cur_sha.error());
        }
    }

    ExpectedL<Path> VcpkgPaths::git_checkout_port(StringView port_name,
                                                  StringView git_tree,
                                                  const Path& dot_git_dir) const
    {
        // All files are checked out to the root of the work tree, so the port name and hash identify its directory.
        const Filesystem& fs = get_filesystem();
        auto destination = this->versions_output() / git_tree_port_name_path_component(port_name) / git_tree;
        if (fs.exists(destination, IgnoreErrors{}))
        {
            return destination;
        }

        auto maybe_tree = git_read_tree(destination, git_tree, dot_git_dir);
        if (maybe_tree)
        {
            return destination;
        }

        return std::move(maybe_tree)
            .error()
            .append_raw(NotePrefix)
            .append(msgWhileCheckingOutPortTreeIsh, msg::package_name = port_name, msg::git_tree_sha = git_tree);
    }

    ExpectedL<std::string> VcpkgPaths::git_show(StringView treeish, const Path& dot_git_dir) const
    {
        SinkBufferedDiagnosticContext bdc{out_sink};
        if (const auto* git_tool_path = get_tool_path(bdc, Tools::GIT))
        {
            // All git commands are run with: --git-dir={dot_git_dir} --work-tree={work_tree_temp}
            // git clone --no-checkout --local {vcpkg_root} {dot_git_dir}
            auto cmd = git_cmd_builder(*git_tool_path, dot_git_dir, dot_git_dir).string_arg("show").string_arg(treeish);
            auto maybe_output = cmd_execute_and_capture_output(bdc, cmd);
            if (auto output = check_zero_exit_code(bdc, cmd, maybe_output))
            {
                return std::move(*output);
            }
        }

        return LocalizedString::from_raw(bdc.to_string());
    }

    Optional<std::vector<GitLSTreeEntry>> VcpkgPaths::get_builtin_ports_directory_trees(
        DiagnosticContext& context) const
    {
        auto& fs = get_filesystem();
        // this should write to `context` but the tools cache isn't context aware at this time
        const auto* git_exe = get_tool_path(context, Tools::GIT);
        if (!git_exe)
        {
            return nullopt;
        }

        const auto& builtin_ports = this->builtin_ports_directory();
        const auto maybe_prefix = git_prefix(context, *git_exe, builtin_ports);
        if (auto prefix = maybe_prefix.get())
        {
            const auto locator = GitRepoLocator{GitRepoLocatorKind::CurrentDirectory, builtin_ports};
            const auto maybe_index_file = git_index_file(context, fs, *git_exe, locator);
            if (const auto index_file = maybe_index_file.get())
            {
                TempFileDeleter temp_index_file{fs,
                                                fmt::format("{}_vcpkg_{}.tmp", index_file->native(), get_process_id())};
                if (fs.copy_file(context, *index_file, temp_index_file.path, CopyOptions::overwrite_existing) &&
                    git_add_with_index(context, *git_exe, builtin_ports, temp_index_file.path))
                {
                    auto maybe_outer_tree_sha = git_write_index_tree(context, *git_exe, locator, temp_index_file.path);
                    if (const auto outer_tree_sha = maybe_outer_tree_sha.get())
                    {
                        return git_ls_tree(context, *git_exe, locator, fmt::format("{}:{}", *outer_tree_sha, *prefix));
                    }
                }
            }
        }

        context.report(DiagnosticLine{DiagKind::Note, msg::format(msgWhileGettingLocalTreeIshObjectsForPorts)});
        return nullopt;
    }

    static ExpectedL<std::string> git_fetch_remote_registry_ref(const VcpkgPaths& paths,
                                                                const Path& dot_git_dir,
                                                                const Path& work_tree,
                                                                RegistriesObjectFormat object_format,
                                                                StringView repo,
                                                                StringView reference,
                                                                StringView tracking_ref_name)
    {
        SinkBufferedDiagnosticContext bdc{stderr_sink};
        const auto& fs = paths.get_filesystem();

        if (!fs.create_directories(bdc, work_tree))
        {
            return LocalizedString::from_raw(bdc.to_string());
        }

        const auto* git_tool_path = paths.get_tool_path(bdc, Tools::GIT);
        if (!git_tool_path)
        {
            return LocalizedString::from_raw(bdc.to_string());
        }

        const auto base_cmd = git_cmd_builder(*git_tool_path, dot_git_dir, work_tree);

        auto lock_file = work_tree / ".vcpkg-lock";
        auto guard = fs.take_exclusive_file_lock(bdc, lock_file);
        if (!guard)
        {
            return LocalizedString::from_raw(bdc.to_string());
        }

        if (!initialize_registries_cache(
                bdc, paths.get_tool_cache(), fs, *git_tool_path, dot_git_dir, work_tree, object_format, repo))
        {
            return LocalizedString::from_raw(bdc.to_string());
        }

        auto fetch_git_ref = base_cmd;
        fetch_git_ref.string_arg("fetch")
            .string_arg("--no-tags")
            .string_arg("--update-shallow")
            .string_arg("--")
            .string_arg(repo)
            .string_arg(fmt::format("+{}:{}", reference, tracking_ref_name));

        auto maybe_fetch_output = cmd_execute_and_capture_output(bdc, fetch_git_ref);
        if (!check_zero_exit_code(bdc, fetch_git_ref, maybe_fetch_output))
        {
            return LocalizedString::from_raw(bdc.to_string());
        }

        // Note: On Git 2.41+, `git fetch --porcelain` could return the fetched commit SHA directly
        // without this follow-up `git rev-parse`, but vcpkg supports Git >= 2.7.4.
        auto git_rev_parse_cmd = base_cmd;
        git_rev_parse_cmd.string_arg("rev-parse").string_arg(fmt::format("{}^{{commit}}", tracking_ref_name));
        auto maybe_rev_parse_output = cmd_execute_and_capture_output(bdc, git_rev_parse_cmd);
        if (auto* rev_parse_output = check_zero_exit_code(bdc, git_rev_parse_cmd, maybe_rev_parse_output))
        {
            Strings::inplace_trim(*rev_parse_output);
            return std::move(*rev_parse_output);
        }

        return LocalizedString::from_raw(bdc.to_string());
    }

    const ExpectedL<std::string>* VcpkgPaths::git_find_fetched_remote_registry_commit(StringView repo,
                                                                                      StringView reference) const
    {
        const auto tracking_ref = RemoteRegistryTrackingRef::from_repo_and_reference(get_filesystem(), repo, reference);
        return Util::lookup_value(m_pimpl->m_remote_registry_fetches, tracking_ref);
    }

    const ExpectedL<std::string>& VcpkgPaths::git_fetch_from_remote_registry(StringView repo,
                                                                             StringView reference) const
    {
        const auto tracking_ref = RemoteRegistryTrackingRef::from_repo_and_reference(get_filesystem(), repo, reference);
        const auto record = [&](ExpectedL<std::string>&& result) -> const ExpectedL<std::string>& {
            return m_pimpl->m_remote_registry_fetches.insert_or_assign(tracking_ref, std::move(result)).first->second;
        };
        RegistriesObjectFormat object_format;
        if (is_git_sha(reference))
        {
            object_format = registries_object_format_from_sha(reference);
        }
        else if (auto cached = git_find_remote_registry_cached_commit(repo, reference))
        {
            object_format = registries_object_format_from_sha(cached.value_or_exit(VCPKG_LINE_INFO));
        }
        else
        {
            SinkBufferedDiagnosticContext bdc{stderr_sink};
            const auto& fs = get_filesystem();
            const auto* git_tool_path = get_tool_path(bdc, Tools::GIT);
            if (!git_tool_path)
            {
                return record(LocalizedString::from_raw(bdc.to_string()));
            }

            auto ls_remote = Command{*git_tool_path};
            ls_remote.string_arg("ls-remote").string_arg("--").string_arg(repo);
            auto maybe_ls_remote_output = cmd_execute_and_capture_output(bdc, ls_remote);
            auto ls_remote_output = check_zero_exit_code(bdc, ls_remote, maybe_ls_remote_output);
            if (!ls_remote_output)
            {
                // ls-remote also fails for ordinary reasons (wrong URL, credentials, network), so this is only a hint.
                const auto maybe_version =
                    get_git_version(null_diagnostic_context, *m_pimpl->m_tool_cache, fs, *git_tool_path);
                if (const auto* version = maybe_version.get())
                {
                    if (!git_supports_sha256(*version))
                    {
                        bdc.report(DiagnosticLine{DiagKind::Note,
                                                  msg::format(msgGitRegistryMaybeSha256RequiresNewerGit,
                                                              msg::path = *git_tool_path,
                                                              msg::version = fmt::join(*version, "."))});
                    }
                }

                return record(LocalizedString::from_raw(bdc.to_string()));
            }

            const auto maybe_remote_sha = git_ls_remote_first_object_id(*ls_remote_output);
            if (const auto* remote_sha = maybe_remote_sha.get())
            {
                object_format = registries_object_format_from_sha(*remote_sha);
            }
            else
            {
                bdc.report_error_with_log(
                    *ls_remote_output, msgGitUnexpectedCommandOutputCmd, msg::command_line = ls_remote.command_line());
                return record(LocalizedString::from_raw(bdc.to_string()));
            }
        }

        const auto& dot_git_dir = object_format == RegistriesObjectFormat::Sha256
                                      ? m_pimpl->m_registries_sha256_dot_git_dir
                                      : m_pimpl->m_registries_dot_git_dir;
        const auto& work_tree = object_format == RegistriesObjectFormat::Sha256
                                    ? m_pimpl->m_registries_sha256_work_tree_dir
                                    : m_pimpl->m_registries_work_tree_dir;
        return record(git_fetch_remote_registry_ref(
            *this, dot_git_dir, work_tree, object_format, repo, reference, tracking_ref.ref_name));
    }

    Optional<std::string> VcpkgPaths::git_find_remote_registry_cached_commit(StringView repo,
                                                                             StringView reference) const
    {
        const auto& fs = get_filesystem();
        if (is_git_sha(reference))
        {
            const auto& dot_git_dir = registries_object_format_from_sha(reference) == RegistriesObjectFormat::Sha256
                                          ? m_pimpl->m_registries_sha256_dot_git_dir
                                          : m_pimpl->m_registries_dot_git_dir;
            if (!fs.exists(dot_git_dir, IgnoreErrors{}))
            {
                return nullopt;
            }
        }
        else if (!fs.exists(m_pimpl->m_registries_dot_git_dir, IgnoreErrors{}) &&
                 !fs.exists(m_pimpl->m_registries_sha256_dot_git_dir, IgnoreErrors{}))
        {
            return nullopt;
        }

        SinkBufferedDiagnosticContext bdc{stderr_sink};
        const auto* git_tool_path = get_tool_path(bdc, Tools::GIT);
        if (!git_tool_path)
        {
            return nullopt;
        }

        const auto tracking_ref = RemoteRegistryTrackingRef::from_repo_and_reference(fs, repo, reference);
        auto lookup = [&](const Path& dot_git_dir, const Path& work_tree) -> Optional<std::string> {
            if (!fs.exists(dot_git_dir, IgnoreErrors{}))
            {
                return nullopt;
            }

            auto cmd = git_cmd_builder(*git_tool_path, dot_git_dir, work_tree);
            cmd.string_arg("rev-parse")
                .string_arg("--verify")
                .string_arg("--quiet")
                .string_arg(fmt::format("{}^{{commit}}", tracking_ref.ref_name));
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
        };

        if (is_git_sha(reference))
        {
            return registries_object_format_from_sha(reference) == RegistriesObjectFormat::Sha256
                       ? lookup(m_pimpl->m_registries_sha256_dot_git_dir, m_pimpl->m_registries_sha256_work_tree_dir)
                       : lookup(m_pimpl->m_registries_dot_git_dir, m_pimpl->m_registries_work_tree_dir);
        }

        auto result = lookup(m_pimpl->m_registries_dot_git_dir, m_pimpl->m_registries_work_tree_dir);
        if (result)
        {
            return result;
        }

        return lookup(m_pimpl->m_registries_sha256_dot_git_dir, m_pimpl->m_registries_sha256_work_tree_dir);
    }

    const Optional<std::vector<std::string>>& VcpkgPaths::git_list_remote_registry_cached_tree_files(
        StringView repo, StringView reference, const Path& relative_path) const
    {
        const auto& fs = get_filesystem();
        const auto tracking_ref = RemoteRegistryTrackingRef::from_repo_and_reference(fs, repo, reference);
        const auto cache_key = fmt::format("{}:{}", tracking_ref.ref_name, relative_path.generic_u8string());
        if (const auto* cached = Util::lookup_value(m_pimpl->m_remote_registry_cached_tree_files, cache_key))
        {
            return *cached;
        }

        Optional<std::vector<std::string>> result;
        if (fs.exists(m_pimpl->m_registries_dot_git_dir, IgnoreErrors{}) ||
            fs.exists(m_pimpl->m_registries_sha256_dot_git_dir, IgnoreErrors{}))
        {
            SinkBufferedDiagnosticContext bdc{stderr_sink};
            auto maybe_git_tool_path = get_tool_cache().get_installed_git(bdc, fs);
            if (const auto* git_tool_path = maybe_git_tool_path.get())
            {
                auto maybe_commit = git_find_remote_registry_cached_commit(repo, reference);
                if (const auto* commit = maybe_commit.get())
                {
                    const auto object_format = registries_object_format_from_sha(*commit);
                    const auto& dot_git_dir = object_format == RegistriesObjectFormat::Sha256
                                                  ? m_pimpl->m_registries_sha256_dot_git_dir
                                                  : m_pimpl->m_registries_dot_git_dir;
                    const auto& work_tree = object_format == RegistriesObjectFormat::Sha256
                                                ? m_pimpl->m_registries_sha256_work_tree_dir
                                                : m_pimpl->m_registries_work_tree_dir;
                    auto cmd = git_cmd_builder(*git_tool_path, dot_git_dir, work_tree);
                    cmd.string_arg("ls-tree")
                        .string_arg("-r")
                        .string_arg("--name-only")
                        .string_arg("-z")
                        .string_arg("--")
                        .string_arg(fmt::format("{}:{}", *commit, relative_path.generic_u8string()));

                    RedirectedProcessLaunchSettings launch_settings;
                    launch_settings.encoding = Encoding::Utf8WithNulls;
                    auto maybe_output = cmd_execute_and_capture_output(bdc, cmd, launch_settings);
                    if (auto* output = maybe_output.get())
                    {
                        if (output->exit_code == 0)
                        {
                            result = Strings::split(output->output, '\0');
                        }
                    }
                }
            }
        }

        return m_pimpl->m_remote_registry_cached_tree_files.emplace(cache_key, std::move(result)).first->second;
    }

    // returns an error if there was an unexpected error; returns nullopt if the file doesn't exist at the specified
    // hash
    ExpectedL<std::string> VcpkgPaths::git_show_from_remote_registry(StringView hash, const Path& relative_path) const
    {
        SinkBufferedDiagnosticContext bdc{stderr_sink};
        auto revision = fmt::format("{}:{}", hash, relative_path.generic_u8string());
        if (const auto* git_tool_path = get_tool_path(bdc, Tools::GIT))
        {
            const auto object_format = registries_object_format_from_sha(hash);
            const auto& dot_git_dir = object_format == RegistriesObjectFormat::Sha256
                                          ? m_pimpl->m_registries_sha256_dot_git_dir
                                          : m_pimpl->m_registries_dot_git_dir;
            const auto& work_tree = object_format == RegistriesObjectFormat::Sha256
                                        ? m_pimpl->m_registries_sha256_work_tree_dir
                                        : m_pimpl->m_registries_work_tree_dir;
            auto cmd = git_cmd_builder(*git_tool_path, dot_git_dir, work_tree).string_arg("show").string_arg(revision);
            auto maybe_output = cmd_execute_and_capture_output(bdc, cmd);
            if (auto output = check_zero_exit_code(bdc, cmd, maybe_output))
            {
                return std::move(*output);
            }
        }

        return LocalizedString::from_raw(bdc.to_string());
    }
    ExpectedL<std::string> VcpkgPaths::git_find_object_id_for_remote_registry_path(StringView hash,
                                                                                   const Path& relative_path) const
    {
        SinkBufferedDiagnosticContext bdc{stderr_sink};
        auto revision = fmt::format("{}:{}", hash, relative_path.generic_u8string());
        if (const auto* git_tool_path = get_tool_path(bdc, Tools::GIT))
        {
            const auto object_format = registries_object_format_from_sha(hash);
            const auto& dot_git_dir = object_format == RegistriesObjectFormat::Sha256
                                          ? m_pimpl->m_registries_sha256_dot_git_dir
                                          : m_pimpl->m_registries_dot_git_dir;
            const auto& work_tree = object_format == RegistriesObjectFormat::Sha256
                                        ? m_pimpl->m_registries_sha256_work_tree_dir
                                        : m_pimpl->m_registries_work_tree_dir;
            auto cmd =
                git_cmd_builder(*git_tool_path, dot_git_dir, work_tree).string_arg("rev-parse").string_arg(revision);
            auto maybe_output = cmd_execute_and_capture_output(bdc, cmd);
            if (auto output = check_zero_exit_code(bdc, cmd, maybe_output))
            {
                Strings::inplace_trim(*output);
                return std::move(*output);
            }
        }

        return LocalizedString::from_raw(bdc.to_string());
    }

    ExpectedL<Unit> VcpkgPaths::git_read_tree(const Path& destination, StringView tree, const Path& dot_git_dir) const
    {
        SinkBufferedDiagnosticContext bdc{out_sink};
        if (auto git_path = get_tool_path(bdc, Tools::GIT))
        {
            if (vcpkg::git_extract_tree(bdc,
                                        get_filesystem(),
                                        *git_path,
                                        GitRepoLocator{GitRepoLocatorKind::DotGitDir, dot_git_dir},
                                        destination,
                                        tree))
            {
                return Unit{};
            }
        }

        return LocalizedString::from_raw(std::move(bdc).to_string());
    }

    ExpectedL<Path> VcpkgPaths::git_extract_tree_from_remote_registry(StringView tree, StringView port_name) const
    {
        auto git_tree_final = m_pimpl->m_registries_git_trees / tree;
        if (!port_name.empty())
        {
            git_tree_final = m_pimpl->m_registries_git_trees / git_tree_port_name_path_component(port_name) / tree;
        }

        if (get_filesystem().exists(git_tree_final, IgnoreErrors{}))
        {
            return git_tree_final;
        }

        const auto object_format = registries_object_format_from_sha(tree);
        const auto& dot_git_dir = object_format == RegistriesObjectFormat::Sha256
                                      ? m_pimpl->m_registries_sha256_dot_git_dir
                                      : m_pimpl->m_registries_dot_git_dir;
        auto maybe_extraction = git_read_tree(git_tree_final, tree, dot_git_dir);
        if (maybe_extraction)
        {
            return git_tree_final;
        }

        return std::move(maybe_extraction).error();
    }

    const ManifestAndPath* VcpkgPaths::get_manifest() const { return m_pimpl->m_manifest_doc.get(); }

    bool VcpkgPaths::manifest_mode_enabled() const { return m_pimpl->m_manifest_doc.has_value(); }

    const ConfigurationAndSource& VcpkgPaths::get_configuration() const { return m_pimpl->m_config; }

    std::unique_ptr<RegistrySet> VcpkgPaths::make_registry_set() const
    {
        auto registry_set = m_pimpl->m_config.instantiate_registry_set(*this);
        // metrics from configuration
        auto default_registry = registry_set->default_registry();
        auto other_registries = registry_set->registries();
        MetricsSubmission metrics;
        if (default_registry)
        {
            metrics.track_string(StringMetric::RegistriesDefaultRegistryKind, default_registry->kind().to_string());
        }
        else
        {
            metrics.track_string(StringMetric::RegistriesDefaultRegistryKind, "disabled");
        }

        if (other_registries.size() != 0)
        {
            std::vector<StringLiteral> registry_kinds;
            for (const auto& reg : other_registries)
            {
                registry_kinds.push_back(reg.implementation().kind());
            }
            Util::sort_unique_erase(registry_kinds);
            metrics.track_string(StringMetric::RegistriesKindsUsed, Strings::join(",", registry_kinds));
        }

        get_global_metrics_collector().track_submission(std::move(metrics));
        return registry_set;
    }

#if defined(_WIN32)
    static const ToolsetsInformation& get_all_toolsets(VcpkgPathsImpl& impl, const ReadOnlyFilesystem& fs)
    {
        return impl.toolsets.get_lazy(
            [&fs]() -> ToolsetsInformation { return VisualStudio::find_toolset_instances_preferred_first(fs); });
    }

    static bool toolset_matches_full_version(const Toolset& t, StringView fv)
    {
        // User specification can be a prefix. Example:
        // fv = "14.25", t.full_version = "14.25.28610"
        if (!Strings::starts_with(t.full_version, fv))
        {
            return false;
        }
        return fv.size() == t.full_version.size() || t.full_version[fv.size()] == '.';
    }
#endif

    const Toolset& VcpkgPaths::get_toolset(const PreBuildInfo& prebuildinfo) const
    {
        if (!prebuildinfo.using_vcvars())
        {
            static const Toolset external_toolset{
                Path{},
                Path{},
                std::vector<std::string>{},
                "external",
                std::string{},
                std::vector<ToolsetArchOption>{ToolsetArchOption{"", get_host_processor(), get_host_processor()}}};
            return external_toolset;
        }

#if !defined(WIN32)
        Checks::msg_exit_with_error(VCPKG_LINE_INFO, msgErrorVcvarsUnsupported, msg::triplet = prebuildinfo.triplet);
#else
        const auto& toolsets_info = get_all_toolsets(*m_pimpl, get_filesystem());
        View<Toolset> vs_toolsets = toolsets_info.toolsets;

        const auto tsv = prebuildinfo.platform_toolset.get();
        const auto tsvf = prebuildinfo.platform_toolset_version.get();
        auto vsp = prebuildinfo.visual_studio_path.get();
        if (!vsp && !m_pimpl->m_default_vs_path.empty())
        {
            vsp = &m_pimpl->m_default_vs_path;
        }

        auto candidate = Util::find_if(vs_toolsets, [&](const Toolset& t) {
            return (!tsv || *tsv == t.version) && (!vsp || *vsp == t.visual_studio_root_path) &&
                   (!tsvf || toolset_matches_full_version(t, *tsvf));
        });
        if (candidate == vs_toolsets.end())
        {
            auto error_message = msg::format(msgErrorNoVSInstance, msg::triplet = prebuildinfo.triplet);
            if (vsp)
            {
                error_message.append_raw('\n').append_indent().append(msgErrorNoVSInstanceAt, msg::path = *vsp);
            }
            if (tsv)
            {
                error_message.append_raw('\n').append_indent().append(msgErrorNoVSInstanceVersion, msg::version = *tsv);
            }
            if (tsvf)
            {
                error_message.append_raw('\n').append_indent().append(msgErrorNoVSInstanceFullVersion,
                                                                      msg::version = *tsvf);
            }

            error_message.append_raw('\n').append(toolsets_info.get_localized_debug_info());
            Checks::msg_exit_with_error(VCPKG_LINE_INFO, error_message);
        }
        return *candidate;
#endif
    }

    const Environment& VcpkgPaths::get_action_env(const PreBuildInfo& pre_build_info, const Toolset& toolset) const
    {
        return m_pimpl->m_env_cache.get_action_env(*this, pre_build_info, toolset);
    }

    const std::string& VcpkgPaths::get_triplet_info(const PreBuildInfo& pre_build_info, const Toolset& toolset) const
    {
        return m_pimpl->m_env_cache.get_triplet_info(*this, pre_build_info, toolset);
    }

    const CompilerInfo& VcpkgPaths::get_compiler_info(const PreBuildInfo& pre_build_info, const Toolset& toolset) const
    {
        return m_pimpl->m_env_cache.get_compiler_info(*this, pre_build_info, toolset);
    }

    const FeatureFlagSettings& VcpkgPaths::get_feature_flags() const { return m_pimpl->m_ff_settings; }

    const Path& VcpkgPaths::builtin_ports_directory() const { return m_pimpl->m_builtin_ports; }

    bool VcpkgPaths::use_git_default_registry() const { return m_pimpl->m_bundle.use_git_registry; }

    const Path& VcpkgPaths::artifacts() const { return m_pimpl->m_artifacts_dir; }
    const Path& VcpkgPaths::registries_cache() const { return m_pimpl->m_registries_cache; }
} // namespace vcpkg
