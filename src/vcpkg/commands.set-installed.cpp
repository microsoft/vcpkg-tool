#include <vcpkg/base/contractual-constants.h>
#include <vcpkg/base/downloads.h>
#include <vcpkg/base/json.h>
#include <vcpkg/base/system.debug.h>
#include <vcpkg/base/util.h>

#include <vcpkg/binarycaching.h>
#include <vcpkg/cmakevars.h>
#include <vcpkg/commands.install.h>
#include <vcpkg/commands.set-installed.h>
#include <vcpkg/dependencies.h>
#include <vcpkg/input.h>
#include <vcpkg/installeddatabase.h>
#include <vcpkg/installedpaths.h>
#include <vcpkg/metrics.h>
#include <vcpkg/portfileprovider.h>
#include <vcpkg/registries.h>
#include <vcpkg/vcpkgcmdarguments.h>
#include <vcpkg/vcpkgpaths.h>

using namespace vcpkg;

namespace
{
    constexpr CommandSwitch INSTALL_SWITCHES[] = {
        {SwitchDryRun, msgCmdSetInstalledOptDryRun},
        {SwitchNoPrintUsage, msgCmdSetInstalledOptNoUsage},
        {SwitchOnlyDownloads, msgHelpTxtOptOnlyDownloads},
        {SwitchKeepGoing, msgHelpTxtOptKeepGoing},
        {SwitchEnforcePortChecks, msgHelpTxtOptEnforcePortChecks},
        {SwitchAllowUnsupported, msgHelpTxtOptAllowUnsupportedPort},
        {SwitchSkipInstallIfCached, msgHelpTxtOptSkipInstallIfCached},
    };

    constexpr CommandSetting INSTALL_SETTINGS[] = {
        {SwitchXWriteNuGetPackagesConfig, msgCmdSetInstalledOptWritePkgConfig},
    };
} // unnamed namespace

namespace vcpkg
{
    constexpr CommandMetadata CommandSetInstalledMetadata = {
        "x-set-installed",
        msgCmdSetInstalledSynopsis,
        {msgCmdSetInstalledExample1, "vcpkg x-set-installed zlib:x64-windows boost"},
        Undocumented,
        AutocompletePriority::Public,
        0,
        SIZE_MAX,
        {INSTALL_SWITCHES, INSTALL_SETTINGS},
        nullptr,
    };

    Optional<Json::Object> create_dependency_graph_snapshot(const VcpkgCmdArguments& args,
                                                            const ActionPlan& action_plan,
                                                            Triplet default_triplet,
                                                            Triplet host_triplet)
    {
        const auto github_ref = args.github_ref.get();
        const auto github_sha = args.github_sha.get();
        const auto github_job = args.github_job.get();
        const auto github_workflow = args.github_workflow.get();
        const auto github_run_id = args.github_run_id.get();
        if (github_ref && github_sha && github_job && github_workflow && github_run_id)
        {
            Json::Object snapshot;
            {
                std::string correlator = fmt::format(
                    "{}-{}-target-{}-host-{}", *github_workflow, *github_job, default_triplet, host_triplet);

                Json::Object job;
                job.insert(JsonIdId, Json::Value::string(*github_run_id));
                job.insert(JsonIdCorrelator, Json::Value::string(std::move(correlator)));
                snapshot.insert(JsonIdJob, std::move(job));
            } // destroy job

            snapshot.insert(JsonIdVersion, Json::Value::integer(0));
            snapshot.insert(JsonIdSha, Json::Value::string(*github_sha));
            snapshot.insert(JsonIdRef, Json::Value::string(*github_ref));
            snapshot.insert(JsonIdScanned, Json::Value::string(CTime::now_string()));

            {
                Json::Object detector;
                detector.insert(JsonIdName, Json::Value::string("vcpkg"));
                detector.insert(JsonIdUrl, Json::Value::string("https://github.com/microsoft/vcpkg"));
                detector.insert(JsonIdVersion, Json::Value::string("2.0.0"));
                snapshot.insert(JsonIdDetector, std::move(detector));
            } // destroy detector

            std::unordered_map<std::string, std::string> map;
            for (auto&& action : action_plan.install_actions)
            {
                auto spec = action.spec.to_string();
                map.emplace(spec, make_vcpkg_purl(action));
            }

            Json::Object manifest;
            manifest.insert(JsonIdName, FileVcpkgDotJson);

            Json::Object resolved;
            for (auto&& action : action_plan.install_actions)
            {
                const auto found = map.find(action.spec.to_string());
                if (found == map.end())
                {
                    continue;
                }

                const auto& pkg_url = found->second;
                Json::Object resolved_item;
                resolved_item.insert(JsonIdPackageUnderscoreUrl, pkg_url);
                resolved_item.insert(JsonIdRelationship,
                                     Json::Value::string(action.request_type == RequestType::USER_REQUESTED
                                                             ? JsonIdDirect
                                                             : JsonIdIndirect));

                Json::Array deps_list;
                for (auto&& dep : action.package_dependencies)
                {
                    const auto found_dep = map.find(dep.to_string());
                    if (found_dep != map.end())
                    {
                        deps_list.push_back(found_dep->second);
                    }
                }

                resolved_item.insert(JsonIdDependencies, std::move(deps_list));
                resolved.insert(pkg_url, std::move(resolved_item));
            }

            manifest.insert(JsonIdResolved, std::move(resolved));
            Json::Object manifests;
            manifests.insert(JsonIdVcpkgDotJson, manifest);
            snapshot.insert(JsonIdManifests, manifests);
            Debug::print(Json::stringify(snapshot));
            return snapshot;
        }

        return nullopt;
    }

    std::set<PackageSpec> adjust_action_plan_to_status_db(ActionPlan& action_plan, const StatusParagraphs& status_db)
    {
        std::set<std::string> all_abis;
        for (const auto& action : action_plan.install_actions)
        {
            all_abis.insert(action.abi_info.value_or_exit(VCPKG_LINE_INFO).package_abi);
        }

        std::vector<PackageSpec> specs_to_remove;
        std::set<PackageSpec> specs_installed;
        for (auto&& status_pgh : status_db)
        {
            if (!status_pgh->is_installed()) continue;
            if (status_pgh->package.is_feature()) continue;

            const auto& abi = status_pgh->package.abi;
            if (abi.empty() || !Util::Sets::contains(all_abis, abi))
            {
                specs_to_remove.push_back(status_pgh->package.spec);
            }
            else
            {
                specs_installed.emplace(status_pgh->package.spec);
            }
        }
        action_plan.remove_actions = create_remove_plan(specs_to_remove, status_db).remove;

        for (const auto& action : action_plan.remove_actions)
        {
            // This should not technically be needed, however ensuring that all specs to be removed are not included in
            // `specs_installed` acts as a sanity check
            specs_installed.erase(action.spec);
        }

        Util::erase_remove_if(action_plan.install_actions, [&](InstallPlanAction& ipa) {
            if (Util::Sets::contains(specs_installed, ipa.spec))
            {
                // convert the 'to install' entry to an already installed entry
                action_plan.already_installed.emplace_back(
                    status_db.get_installed_package_view(ipa.spec).value_or_exit(VCPKG_LINE_INFO),
                    ipa.request_type,
                    ipa.use_head_version);
                return true;
            }

            return false;
        });

        return specs_installed;
    }

    void command_set_installed_and_exit_ex(const VcpkgCmdArguments& args,
                                           const VcpkgPaths& paths,
                                           Triplet default_triplet,
                                           Triplet host_triplet,
                                           const BuildPackageOptions& build_options,
                                           const CMakeVars::CMakeVarProvider& cmake_vars,
                                           const InstallAndBuildDatabaseLock& installed_lock,
                                           ActionPlan action_plan,
                                           DryRun dry_run,
                                           PrintUsage print_usage,
                                           const Optional<Path>& maybe_pkgconfig,
                                           const Optional<std::vector<std::string>>& maybe_manifest_features,
                                           bool include_manifest_in_github_issue,
                                           bool skip_install_if_cached)
    {
        auto& fs = paths.get_filesystem();

        cmake_vars.load_tag_vars(action_plan.install_actions, host_triplet);
        compute_all_abis(paths, action_plan, cmake_vars, StatusParagraphs{});

        std::vector<PackageSpec> user_requested_specs;
        for (const auto& action : action_plan.install_actions)
        {
            if (action.request_type == RequestType::USER_REQUESTED)
            {
                // save for reporting usage later
                user_requested_specs.push_back(action.spec);
            }
        }

        if (paths.manifest_mode_enabled() && paths.get_feature_flags().dependency_graph)
        {
            msg::println(msgDependencyGraphCalculation);
            auto maybe_snapshot = create_dependency_graph_snapshot(args, action_plan, default_triplet, host_triplet);
            auto snapshot = maybe_snapshot.get();
            auto github_token = args.github_token.get();
            auto github_repository = args.github_repository.get();
            bool dependency_graph_success = false;
            if (snapshot && github_token && github_repository)
            {
                WarningDiagnosticContext wdc{console_diagnostic_context};
                dependency_graph_success = submit_github_dependency_graph_snapshot(
                    wdc, args.github_api_url, *github_token, *github_repository, *snapshot);
                if (dependency_graph_success)
                {
                    msg::println(msgDependencyGraphSuccess);
                }
                else
                {
                    msg::println(msgDependencyGraphFailure);
                }
            }
            get_global_metrics_collector().track_bool(BoolMetric::DependencyGraphSuccess, dependency_graph_success);
        }

        // currently (or once) installed specifications
        auto status_db = database_sync(fs, paths.installed(), installed_lock);
        adjust_action_plan_to_status_db(action_plan, status_db);

        if (action_plan.install_actions.empty() && action_plan.remove_actions.empty())
        {
            msg::println(msgInstalledRequestedPackages);
        }
        else
        {
            print_plan(action_plan);
        }

        if (auto p_pkgsconfig = maybe_pkgconfig.get())
        {
            auto pkgsconfig_path = paths.original_cwd / *p_pkgsconfig;
            auto pkgsconfig_contents = generate_nuget_packages_config(action_plan, args.nuget_id_prefix.value_or(""));
            fs.write_contents(pkgsconfig_path, pkgsconfig_contents, VCPKG_LINE_INFO);
            msg::println(msgWroteNuGetPkgConfInfo, msg::path = pkgsconfig_path);
        }

        if (dry_run == DryRun::Yes)
        {
            Checks::exit_success(VCPKG_LINE_INFO);
        }

        paths.flush_lockfile();

        track_install_plan(action_plan);

        BinaryCache binary_cache(fs);
        if (build_options.only_downloads == OnlyDownloads::No)
        {
            if (!binary_cache.install_providers(console_diagnostic_context, args, paths))
            {
                Checks::exit_fail(VCPKG_LINE_INFO);
            }
        }

        if (skip_install_if_cached)
        {
            auto install_actions =
                Util::fmap(action_plan.install_actions, [](const InstallPlanAction& action) { return &action; });
            auto availability = binary_cache.precheck(console_diagnostic_context, fs, install_actions);
            if (Util::all_of(availability,
                             [](CacheAvailability state) { return state == CacheAvailability::available; }))
            {
                msg::println(msgPackagesCached);
                Checks::exit_success(VCPKG_LINE_INFO);
            }
        }
        install_preclear_plan_packages(paths, action_plan);
        binary_cache.fetch(console_diagnostic_context, fs, action_plan.install_actions);

        const auto summary = install_execute_plan(args,
                                                  paths,
                                                  host_triplet,
                                                  build_options,
                                                  installed_lock,
                                                  action_plan,
                                                  status_db,
                                                  binary_cache,
                                                  null_build_logs_recorder,
                                                  include_manifest_in_github_issue);

        if (build_options.keep_going == KeepGoing::Yes && summary.failed)
        {
            summary.print_failed();
            if (build_options.only_downloads == OnlyDownloads::No)
            {
                binary_cache.wait_for_async_complete_and_join();
                Checks::exit_fail(VCPKG_LINE_INFO);
            }
        }

        summary.license_report.print_license_report(msgPackageLicenseSpdxThisInstall);

        if (print_usage == PrintUsage::Yes)
        {
            // Note that this differs from the behavior of `vcpkg install` in that it will print usage information for
            // packages named but not installed here
            std::set<std::string> printed_usages;
            for (auto&& ur_spec : user_requested_specs)
            {
                auto it = status_db.find_installed(ur_spec);
                if (it != status_db.end())
                {
                    install_print_usage_information(it->get()->package, printed_usages, fs, paths.installed());
                }
            }
        }

        const auto* manifest = paths.get_manifest();
        const auto installed_paths = paths.maybe_installed().get();
        if (manifest && installed_paths)
        {
            // See docs/manifest-info.schema.json
            Json::Object manifest_info;
            manifest_info.insert("manifest-path", Json::Value::string(manifest->path));
            if (auto manifest_features = maybe_manifest_features.get())
            {
                auto& features = manifest_info.insert(JsonIdFeatures, Json::Array());
                for (auto&& feature : *manifest_features)
                {
                    features.push_back(feature);
                }
            }

            fs.write_contents(installed_paths->manifest_info_path(), Json::stringify(manifest_info), VCPKG_LINE_INFO);
        }

        binary_cache.wait_for_async_complete_and_join();
        summary.print_complete_message();
        Checks::exit_success(VCPKG_LINE_INFO);
    }

    void command_set_installed_and_exit(const VcpkgCmdArguments& args,
                                        const VcpkgPaths& paths,
                                        Triplet default_triplet,
                                        Triplet host_triplet)
    {
        // input sanitization
        const ParsedArguments options = args.parse_arguments(CommandSetInstalledMetadata);
        const std::vector<FullPackageSpec> specs = Util::fmap(options.command_arguments, [&](const std::string& arg) {
            return check_and_get_full_package_spec(arg, default_triplet, paths.get_triplet_db())
                .value_or_exit(VCPKG_LINE_INFO);
        });

        const auto only_downloads = options.switch_on(SwitchOnlyDownloads) ? OnlyDownloads::Yes : OnlyDownloads::No;
        // only-downloads requires keep-going because it runs build commands that intentionally fail.
        const auto keep_going =
            options.switch_on(SwitchKeepGoing) || only_downloads == OnlyDownloads::Yes ? KeepGoing::Yes : KeepGoing::No;
        const auto unsupported_port_action =
            options.switch_on(SwitchAllowUnsupported) ? UnsupportedPortAction::Warn : UnsupportedPortAction::Error;
        const auto prohibit_backcompat_features =
            options.switch_on(SwitchEnforcePortChecks) ? BackcompatFeatures::Prohibit : BackcompatFeatures::Allow;
        const bool skip_install_if_cached = options.switch_on(SwitchSkipInstallIfCached);

        const BuildPackageOptions build_options{
            BuildMissing::Yes,
            AllowDownloads::Yes,
            only_downloads,
            CleanBuildtrees::Yes,
            CleanPackages::Yes,
            CleanDownloads::No,
            prohibit_backcompat_features,
            keep_going,
        };

        auto& fs = paths.get_filesystem();
        auto registry_set = paths.make_registry_set();
        PathsPortFileProvider provider(*registry_set, make_overlay_provider(fs, paths.overlay_ports));

        InstallAndBuildDatabaseLock installed_lock{paths.get_filesystem(),
                                                   paths.installed(),
                                                   paths.buildtrees(),
                                                   paths.packages(),
                                                   args.wait_for_lock,
                                                   args.ignore_lock_failures};
        auto cmake_vars = CMakeVars::make_triplet_cmake_var_provider(paths, installed_lock);

        Optional<Path> pkgsconfig;
        auto it_pkgsconfig = options.settings.find(SwitchXWriteNuGetPackagesConfig);
        if (it_pkgsconfig != options.settings.end())
        {
            get_global_metrics_collector().track_define(DefineMetric::X_WriteNuGetPackagesConfig);
            pkgsconfig = it_pkgsconfig->second;
        }

        PackagesDirAssigner packages_dir_assigner{paths.packages()};

        // We have a set of user-requested specs.
        // We need to know all the specs which are required to fulfill dependencies for those specs.
        // Therefore, we see what we would install into an empty installed tree, so we can use the existing code.
        auto action_plan = create_feature_install_plan(
            provider,
            *cmake_vars,
            specs,
            {},
            packages_dir_assigner,
            {nullptr, host_triplet, unsupported_port_action, UseHeadVersion::No, Editable::No});
        command_set_installed_and_exit_ex(args,
                                          paths,
                                          default_triplet,
                                          host_triplet,
                                          build_options,
                                          *cmake_vars,
                                          installed_lock,
                                          std::move(action_plan),
                                          options.switch_on(SwitchDryRun) ? DryRun::Yes : DryRun::No,
                                          options.switch_on(SwitchNoPrintUsage) ? PrintUsage::No : PrintUsage::Yes,
                                          pkgsconfig,
                                          nullopt,
                                          false,
                                          skip_install_if_cached);
    }
} // namespace vcpkg
