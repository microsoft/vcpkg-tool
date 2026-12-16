. "$PSScriptRoot/../end-to-end-tests-prelude.ps1"

$env:X_VCPKG_REGISTRIES_CACHE = Join-Path $TestingRoot 'registries'
New-Item -ItemType Directory -Force $env:X_VCPKG_REGISTRIES_CACHE | Out-Null

Run-Vcpkg install @commonArgs 'vcpkg-internal-e2e-test-port'
Throw-IfNotFailed

# We should not look into the versions directory unless we have a baseline,
# even if we pass the registries feature flag
Run-Vcpkg install @commonArgs --feature-flags=registries 'vcpkg-internal-e2e-test-port'
Throw-IfNotFailed

Run-Vcpkg install @commonArgs --feature-flags=registries 'vcpkg-cmake'
Throw-IfFailed

Write-Trace "Test git and filesystem registries"
Refresh-TestRoot
New-Item -ItemType Directory -Force $env:X_VCPKG_REGISTRIES_CACHE | Out-Null
$filesystemRegistry = "$TestingRoot/filesystem-registry"
$gitRegistryUpstream = "$TestingRoot/git-registry-upstream"

# build a filesystem registry
Write-Trace "build a filesystem registry"
New-Item -Path $filesystemRegistry -ItemType Directory
$filesystemRegistry = (Get-Item $filesystemRegistry).FullName

Copy-Item -Recurse `
    -LiteralPath "$PSScriptRoot/../e2e-ports/vcpkg-internal-e2e-test-port" `
    -Destination "$filesystemRegistry"
New-Item `
    -Path "$filesystemRegistry/versions" `
    -ItemType Directory
Set-Content -Value @"
{
    "default": {
        "vcpkg-internal-e2e-test-port": { "baseline": "1.0.0" }
    }
}
"@ -LiteralPath "$filesystemRegistry/versions/baseline.json"
New-Item `
    -Path "$filesystemRegistry/versions/v-" `
    -ItemType Directory

$vcpkgInternalE2eTestPortJson = @{
    "versions" = @(
        @{
            "version-string" = "1.0.0";
            "path" = "$/vcpkg-internal-e2e-test-port"
        }
    )
}
New-Item `
    -Path "$filesystemRegistry/versions/v-/vcpkg-internal-e2e-test-port.json" `
    -ItemType File `
    -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgInternalE2eTestPortJson)


# build a git registry
Write-Trace "build a git registry"
New-Item -Path $gitRegistryUpstream -ItemType Directory
$gitRegistryUpstream = (Get-Item $gitRegistryUpstream).FullName

Push-Location $gitRegistryUpstream
try
{
    $gitMainBranch = 'main'
    $gitSecondaryBranch = 'secondary'

    $CurrentTest = 'git init .'
    git @gitConfigOptions init .
    Throw-IfFailed

    # Create git registry with vcpkg-internal-e2e-test-port in the main branch
    $CurrentTest = 'git switch --orphan'
    git @gitConfigOptions switch --orphan $gitMainBranch
    Throw-IfFailed

    Copy-Item -Recurse -LiteralPath "$PSScriptRoot/../e2e-ports/vcpkg-internal-e2e-test-port" -Destination .
    New-Item -Path './vcpkg-internal-e2e-test-port/foobar' -Value 'this is just to get a distinct git tree'

    $CurrentTest = 'git add -A'
    git @gitConfigOptions add -A
    Throw-IfFailed
    $CurrentTest = 'git commit -m'
    git @gitConfigOptions commit -m 'add vcpkg-internal-e2e-test-port'
    Throw-IfFailed

    $vcpkgInternalE2eTestPortGitTree = git rev-parse 'HEAD:vcpkg-internal-e2e-test-port'
    $vcpkgInternalE2eTestPortVersionsJson = @{
        "versions" = @(
            @{
                "version-string" = "1.0.0";
                "git-tree" = $vcpkgInternalE2eTestPortGitTree
            }
        )
    }
    $vcpkgBaseline = @{
        "default" = @{
            "vcpkg-internal-e2e-test-port" = @{
                "baseline" = "1.0.0"
            }
        }
    }

    New-Item -Path './versions' -ItemType Directory
    New-Item -Path './versions/v-' -ItemType Directory

    New-Item -Path './versions/baseline.json' -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgBaseline)
    New-Item -Path './versions/v-/vcpkg-internal-e2e-test-port.json' -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgInternalE2eTestPortVersionsJson)

    $CurrentTest = 'git add -A'
    git @gitConfigOptions add -A
    Throw-IfFailed
    $CurrentTest = 'git commit --amend --no-edit'
    git @gitConfigOptions commit --amend --no-edit
    Throw-IfFailed

    $gitMainBaselineCommit = git rev-parse HEAD
    $gitMainRefVersionsObject = git rev-parse HEAD:versions

    # Create git registry with vcpkg-internal-e2e-test-port2 in the secondary branch

    $CurrentTest = 'git switch --orphan'
    git @gitConfigOptions switch --orphan $gitSecondaryBranch
    Throw-IfFailed

    Copy-Item -Recurse -LiteralPath "$PSScriptRoot/../e2e-ports/vcpkg-internal-e2e-test-port2" -Destination .
    New-Item -Path './vcpkg-internal-e2e-test-port2/foobaz' -Value 'this is just to get a distinct git tree'

    $CurrentTest = 'git add -A'
    git @gitConfigOptions add -A
    Throw-IfFailed
    $CurrentTest = 'git commit -m'
    git @gitConfigOptions commit -m 'add vcpkg-internal-e2e-test-port2'
    Throw-IfFailed

    $vcpkgInternalE2eTestPort2GitTree = git rev-parse 'HEAD:vcpkg-internal-e2e-test-port2'
    $vcpkgInternalE2eTestPortVersionsJson = @{
        "versions" = @(
            @{
                "version-string" = "1.0.0";
                "git-tree" = $vcpkgInternalE2eTestPort2GitTree
            }
        )
    }
    $vcpkgBaseline = @{
        "default" = @{
            "vcpkg-internal-e2e-test-port2" = @{
                "baseline" = "1.0.0"
            }
        }
    }

    New-Item -Path './versions' -ItemType Directory
    New-Item -Path './versions/v-' -ItemType Directory

    New-Item -Path './versions/baseline.json' -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgBaseline)
    New-Item -Path './versions/v-/vcpkg-internal-e2e-test-port2.json' -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgInternalE2eTestPortVersionsJson)

    $CurrentTest = 'git add -A'
    git @gitConfigOptions add -A
    Throw-IfFailed
    $CurrentTest = 'git commit --amend --no-edit'
    git @gitConfigOptions commit --amend --no-edit
    Throw-IfFailed

    $gitSecondaryBaselineCommit = git rev-parse HEAD
    $gitSecondaryRefVersionsObject = git rev-parse HEAD:versions

    $CurrentTest = 'git switch'
    git @gitConfigOptions switch $gitMainBranch
    Throw-IfFailed
}
finally
{
    Pop-Location
}

# actually test the registries
Write-Trace "actually test the registries"

# test the filesystem registry
Write-Trace "test the filesystem registry"
$manifestDir = "$TestingRoot/filesystem-registry-test-manifest-dir"

New-Item -Path $manifestDir -ItemType Directory
$manifestDir = (Get-Item $manifestDir).FullName

Push-Location $manifestDir
try
{
    $vcpkgJson = @{
        "name" = "manifest-test";
        "version-string" = "1.0.0";
        "dependencies" = @(
            "vcpkg-internal-e2e-test-port"
        );
        # Use versioning features without a builtin-baseline
        "overrides" = @(@{
            "name" = "unused";
            "version" = "0";
        })
    }
    $vcpkgConfigurationJson = @{
        "default-registry" = $null;
        "registries" = @(
            @{
                "kind" = "filesystem";
                "path" = $filesystemRegistry;
                "packages" = @( "vcpkg-internal-e2e-test-port" )
            }
        )
    }
    New-Item -Path 'vcpkg.json' -ItemType File `
        -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgJson)
    New-Item -Path 'vcpkg-configuration.json' -ItemType File `
        -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgConfigurationJson)

    Run-Vcpkg install @commonArgs '--feature-flags=registries,manifests'
    Throw-IfFailed
}
finally
{
    Pop-Location
}

# test the filesystem registry with a relative path
Write-Trace "test the filesystem registry with a relative path"
$manifestDir = "$TestingRoot/filesystem-registry-test-manifest-dir"
Remove-Item -Recurse -Force $manifestDir -ErrorAction SilentlyContinue

New-Item -Path $manifestDir -ItemType Directory
$manifestDir = (Get-Item $manifestDir).FullName

Push-Location $manifestDir
try
{
    $vcpkgJson = @{
        "name" = "manifest-test";
        "version-string" = "1.0.0";
        "dependencies" = @(
            "vcpkg-internal-e2e-test-port"
        );
        # Use versioning features without a builtin-baseline
        "overrides" = @(@{
            "name" = "unused";
            "version" = "0";
        })
    }
    $vcpkgConfigurationJson = @{
        "default-registry" = $null;
        "registries" = @(
            @{
                "kind" = "filesystem";
                "path" = "../filesystem-registry";
                "packages" = @( "vcpkg-internal-e2e-test-port" )
            }
        )
    }
    New-Item -Path 'vcpkg.json' -ItemType File `
        -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgJson)
    New-Item -Path 'vcpkg-configuration.json' -ItemType File `
        -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgConfigurationJson)

    Run-Vcpkg install @commonArgs '--feature-flags=registries,manifests'
    Throw-IfFailed
}
finally
{
    Pop-Location
}

# test the git registry
Write-Trace "test the git registry"
$manifestDir = "$TestingRoot/git-registry-test-manifest-dir"

New-Item -Path $manifestDir -ItemType Directory
$manifestDir = (Get-Item $manifestDir).FullName

Push-Location $manifestDir
try
{
    $vcpkgJson = @{
        "name" = "manifest-test";
        "version-string" = "1.0.0";
        "dependencies" = @(
            "vcpkg-internal-e2e-test-port",
            "vcpkg-internal-e2e-test-port2"
        );
        # Use versioning features without a builtin-baseline
        "overrides" = @(@{
            "name" = "unused";
            "version" = "0";
        })
    }

    $vcpkgConfigurationJson = @{
        "default-registry" = $null;
        "registries" = @(
            @{
                "kind" = "git";
                "repository" = $gitRegistryUpstream;
                "baseline" = $gitMainBaselineCommit;
                 "packages" = @( "vcpkg-internal-e2e-test-port" )
            },
            @{
                "kind" = "git";
                "repository" = $gitRegistryUpstream;
                "reference" = $gitSecondaryBranch;
                "baseline" = $gitSecondaryBaselineCommit;
                 "packages" = @( "vcpkg-internal-e2e-test-port2" )
            }
        )
    }

    New-Item -Path 'vcpkg.json' -ItemType File `
        -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgJson)

    New-Item -Path 'vcpkg-configuration.json' -ItemType File `
        -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgConfigurationJson)

    Run-Vcpkg install @commonArgs '--feature-flags=registries,manifests' --dry-run
    Throw-IfFailed
    Require-FileExists $env:X_VCPKG_REGISTRIES_CACHE/git-trees/vcpkg-internal-e2e-test-port/$vcpkgInternalE2eTestPortGitTree
    Require-FileExists $env:X_VCPKG_REGISTRIES_CACHE/git-trees/vcpkg-internal-e2e-test-port2/$vcpkgInternalE2eTestPort2GitTree
    # This is both the selected baseline as well as the current HEAD
    Require-FileExists $env:X_VCPKG_REGISTRIES_CACHE/git-trees/$gitMainRefVersionsObject
    Require-FileExists $env:X_VCPKG_REGISTRIES_CACHE/git-trees/$gitSecondaryRefVersionsObject
    Require-FileNotExists $installRoot/vcpkg/vcpkg-lock.json

    Run-Vcpkg install @commonArgs '--feature-flags=registries,manifests'
    Throw-IfFailed
    Require-FileNotExists $installRoot/vcpkg/vcpkg-lock.json

    # Using the cached refs in the registries git repo means we can reinstall without pulling from the upstream registry,
    # even after deleting both the installed tree and the upstream repository.
    Remove-Item -Recurse -Force $installRoot -ErrorAction SilentlyContinue
    Require-FileNotExists $installRoot
    Remove-Item -Recurse -Force $gitRegistryUpstream -ErrorAction SilentlyContinue
    Require-FileNotExists $gitRegistryUpstream

    Run-Vcpkg install @commonArgs '--feature-flags=registries,manifests'
    Throw-IfFailed

    # Autocomplete should list cached git registry ports via default-registry and wildcard patterns without needing the upstream repo.
    $autocompleteConfig = @{
        "default-registry" = @{
            "kind" = "git";
            "repository" = $gitRegistryUpstream;
            "baseline" = $gitMainBaselineCommit;
        };
        "registries" = @(
            @{
                "kind" = "git";
                "repository" = $gitRegistryUpstream;
                "reference" = $gitSecondaryBranch;
                "baseline" = $gitSecondaryBaselineCommit;
                "packages" = @( "vcpkg-internal-e2e-test-port2*" )
            }
        )
    }
    Set-Content -Path 'vcpkg-configuration.json' `
        -Value (ConvertTo-Json -Depth 5 -InputObject $autocompleteConfig)
    $autocompleteOut = Run-VcpkgAndCaptureOutput autocomplete install vcpkg-internal-e2e-test-
    Throw-IfFailed
    Throw-IfNonContains -Actual $autocompleteOut -Expected 'vcpkg-internal-e2e-test-port'
    Throw-IfNonContains -Actual $autocompleteOut -Expected 'vcpkg-internal-e2e-test-port2'

    # Portable Git is only available on Windows; elsewhere forcing downloads still permits system Git.
    if ($IsWindows) {
        $oldDownloads = $env:VCPKG_DOWNLOADS
        $oldForceDownloaded = $env:VCPKG_FORCE_DOWNLOADED_BINARIES
        $oldAssetSources = $env:X_VCPKG_ASSET_SOURCES
        try {
            $env:VCPKG_DOWNLOADS = Join-Path $TestingRoot 'autocomplete-empty-downloads'
            $env:VCPKG_FORCE_DOWNLOADED_BINARIES = '1'
            $env:X_VCPKG_ASSET_SOURCES = 'clear;x-block-origin'
            $autocompleteOut = Run-VcpkgAndCaptureBoth autocomplete install vcpkg-internal-e2e-test-
            Throw-IfFailed
            Throw-IfContains -Actual $autocompleteOut -Expected 'A suitable version of git was not found'
            Throw-IfContains -Actual $autocompleteOut -Expected 'vcpkg-internal-e2e-test-port'
        } finally {
            $env:VCPKG_DOWNLOADS = $oldDownloads
            $env:VCPKG_FORCE_DOWNLOADED_BINARIES = $oldForceDownloaded
            $env:X_VCPKG_ASSET_SOURCES = $oldAssetSources
        }
    }

    Set-Content -Path 'vcpkg-configuration.json' `
        -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgConfigurationJson)

    # Requesting a version absent from the cached versions database must fall back to fetching from the upstream,
    # which fails now that the upstream repository has been deleted. (That is, this is showing what happens if the
    # cached refs mechanism above failed: attempting a re-fetch fails)
    $vcpkgJson["overrides"] = @(
        @{
            "name" = "vcpkg-internal-e2e-test-port";
            "version-string" = "99.0.0";
        }
    )
    Set-Content -Path 'vcpkg.json' `
        -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgJson)
    $out = Run-VcpkgAndCaptureOutput install @commonArgs '--feature-flags=registries,manifests' --dry-run
    Throw-IfNotFailed
    Throw-IfNonContains -Actual $out -Expected "Fetching registry information from $gitRegistryUpstream (HEAD)..."
    Throw-IfNonContains -Actual $out -Expected 'does not appear to be a git repository'
}
finally
{
    Pop-Location
}

# test builtin registry
Write-Trace "test builtin registry with baseline"
$manifestDir = "$TestingRoot/manifest-builtin"

New-Item -Path $manifestDir -ItemType Directory
$manifestDir = (Get-Item $manifestDir).FullName

Push-Location $manifestDir
try
{
    $vcpkgJson = @{
        "name" = "manifest-test";
        "version-string" = "1.0.0";
        "builtin-baseline" = "a4b5cde7f504c1bbbbc455f4a6ee60efd9034772";
    }

    New-Item -Path 'vcpkg.json' -ItemType File `
        -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgJson)

    Run-Vcpkg search @commonArgs zlib
    Throw-IfFailed
}
finally
{
    Pop-Location
}


# test nonexistent overrides regression (https://github.com/microsoft/vcpkg/issues/36994)
Write-Trace "test nonexistent overrides regression"
$manifestDir = "$TestingRoot/manifest-nonexistent-override"

New-Item -Path $manifestDir -ItemType Directory
$manifestDir = (Get-Item $manifestDir).FullName

Push-Location $manifestDir
try
{
    $vcpkgJson = @{
        "name" = "manifest-test";
        "version" = "1.0.0";
        "dependencies" = @(
            "nonexistent"
        );
        "overrides" = @(@{
            "name" = "nonexistent";
            "version" = "0";
        });
        "vcpkg-configuration" = @{
            "default-registry" = @{
                "kind" = "git";
                "repository" = "https://github.com/microsoft/vcpkg";
                "baseline" = "a4b5cde7f504c1bbbbc455f4a6ee60efd9034772";
            };
        };
    }

    New-Item -Path 'vcpkg.json' -ItemType File `
        -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgJson)

    $out = Run-VcpkgAndCaptureOutput install @commonArgs
    Throw-IfNotFailed
    if (-not $out.Contains("error: nonexistent does not exist")) {
        throw "Expected nonexistent package to be mentioned in the output"
    }
}
finally
{
    Pop-Location
}

# test x-update-baseline reference in registry
Write-Trace "test x-update-baseline reference in registry"
$manifestDir = "$TestingRoot/update-baseline-registry-reference"

New-Item -Path $manifestDir -ItemType Directory
$manifestDir = (Get-Item $manifestDir).FullName

Push-Location $manifestDir
try
{
    $gitMainBranch = 'master'
    $gitSecondaryBranch = 'secondary'

    $CurrentTest = 'git init .'
    git @gitConfigOptions init . --initial-branch=$gitMainBranch
    Throw-IfFailed

    $vcpkgBaseline = @{
        "default" = @{
        }
    }

    New-Item -Path './ports' -ItemType Directory
    New-Item -Path './versions' -ItemType Directory

    New-Item -Path './versions/baseline.json' -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgBaseline)

    $CurrentTest = 'git add versions/baseline.json'
    git @gitConfigOptions add versions/baseline.json
    Throw-IfFailed

    $CurrentTest = 'git commit initial commit'
    git @gitConfigOptions commit -m "initial commit"
    Throw-IfFailed

    $vcpkgConfigurationJson = @{
        "default-registry"= @{
            "kind" = "git";
            "baseline" = "";
            "repository" = $manifestDir;
        }
    }

    $vcpkgJson = @{}
    New-Item -Path './vcpkg-configuration.json' -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgConfigurationJson)
    New-Item -Path './vcpkg.json' -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgJson)

    $CurrentTest = 'vcpkg x-update-baseline'
    $out = Run-VcpkgAndCaptureOutput x-update-baseline
    Throw-IfFailed

    $CurrentTest = 'git rev-parse HEAD'
    $registryBaseline = git rev-parse HEAD
    Throw-IfFailed

    $configurationBefore = Get-Content "$manifestDir/vcpkg-configuration.json" | ConvertFrom-Json -AsHashTable
    if ($configurationBefore["default-registry"]["baseline"] -ne $registryBaseline) {
        throw "x-update-baseline baseline mismatch"
    }

    $CurrentTest = 'git checkout secondary branch'
    git @gitConfigOptions checkout -b $gitSecondaryBranch
    Throw-IfFailed

    $CurrentTest = 'git commit empty commit'
    git @gitConfigOptions commit --allow-empty -m "empty commit"
    Throw-IfFailed

    $CurrentTest = 'git checkout main branch'
    git @gitConfigOptions checkout $gitMainBranch
    Throw-IfFailed

    $vcpkgConfigurationJson = @{
        "default-registry"= @{
            "kind" = "git";
            "baseline" = "";
            "repository" = $manifestDir;
            "reference" = "secondary";
        }
    }

    New-Item -Path './vcpkg-configuration.json' -Value (ConvertTo-Json -Depth 5 -InputObject $vcpkgConfigurationJson) -Force

    $CurrentTest = 'git rev-parse branch'
    $refBaseline = git rev-parse $gitSecondaryBranch
    Throw-IfFailed

    $CurrentTest = 'vcpkg x-update-baseline on reference'
    $out = Run-VcpkgAndCaptureOutput x-update-baseline
    Throw-IfFailed

    $configurationBefore = Get-Content "$manifestDir/vcpkg-configuration.json" | ConvertFrom-Json -AsHashTable

    if ($configurationBefore["default-registry"]["baseline"] -ne $refBaseline) {
        throw "Unexpected baseline mismatch on reference branch"
    }
}
finally
{
    Pop-Location
}

# test historical multi-file tree extraction from a --filter=tree:0 partial clone
Write-Trace "test historical multi-file tree extraction from a --filter=tree:0 clone"
Refresh-TestRoot
New-Item -ItemType Directory -Force $env:X_VCPKG_REGISTRIES_CACHE | Out-Null
$tree0Upstream = "$TestingRoot/tree0-registry-upstream"
$tree0Clone = "$TestingRoot/tree0-registry-clone"
$tree0ManifestDir = "$TestingRoot/tree0-manifest"

New-Item -Path $tree0Upstream -ItemType Directory | Out-Null
$tree0Upstream = (Get-Item $tree0Upstream).FullName

$extraFileCount = 12
$expectedFiles = @{}

Push-Location $tree0Upstream
try
{
    $CurrentTest = 'git init tree0 upstream'
    git @gitConfigOptions init .
    Throw-IfFailed
    git config uploadpack.allowFilter true
    Throw-IfFailed
    git config uploadpack.allowAnySHA1InWant true
    Throw-IfFailed

    # Commit 1: historical multi-file port (v1.0.0)
    New-Item -Path './ports/tree0-test-port/nested' -ItemType Directory | Out-Null
    $v1Manifest = '{"name":"tree0-test-port","version":"1.0.0"}'
    $v1Portfile = "# historical portfile v1.0.0`nset(VCPKG_POLICY_EMPTY_PACKAGE enabled)`n"
    Set-Content -LiteralPath './ports/tree0-test-port/vcpkg.json' -Value $v1Manifest -Encoding Ascii -NoNewline
    Set-Content -LiteralPath './ports/tree0-test-port/portfile.cmake' -Value $v1Portfile -Encoding Ascii -NoNewline
    $expectedFiles['vcpkg.json'] = $v1Manifest
    $expectedFiles['portfile.cmake'] = $v1Portfile

    for ($i = 1; $i -le $extraFileCount; $i++) {
        $rel = "file-$i.txt"
        $content = "historical content $i"
        Set-Content -LiteralPath "./ports/tree0-test-port/$rel" -Value $content -Encoding Ascii -NoNewline
        $expectedFiles[$rel] = $content
    }
    $nestedContent = "historical nested content"
    Set-Content -LiteralPath './ports/tree0-test-port/nested/subfile.txt' -Value $nestedContent -Encoding Ascii -NoNewline
    $expectedFiles['nested/subfile.txt'] = $nestedContent

    $CurrentTest = 'git commit tree0 v1'
    git @gitConfigOptions add -A
    Throw-IfFailed
    git @gitConfigOptions commit -m 'add tree0-test-port 1.0.0'
    Throw-IfFailed

    $v1GitTree = (git rev-parse 'HEAD:ports/tree0-test-port').Trim()
    Throw-IfFailed

    # Commit 2: update all port files (v2.0.0) and record both versions in the versions database
    $v2Manifest = '{"name":"tree0-test-port","version":"2.0.0"}'
    Set-Content -LiteralPath './ports/tree0-test-port/vcpkg.json' -Value $v2Manifest -Encoding Ascii -NoNewline
    Set-Content -LiteralPath './ports/tree0-test-port/portfile.cmake' -Value "# updated portfile v2.0.0`nset(VCPKG_POLICY_EMPTY_PACKAGE enabled)`n" -Encoding Ascii -NoNewline
    for ($i = 1; $i -le $extraFileCount; $i++) {
        Set-Content -LiteralPath "./ports/tree0-test-port/file-$i.txt" -Value "updated content $i" -Encoding Ascii -NoNewline
    }
    Set-Content -LiteralPath './ports/tree0-test-port/nested/subfile.txt' -Value "updated nested content" -Encoding Ascii -NoNewline

    $CurrentTest = 'git commit tree0 v2'
    git @gitConfigOptions add -A
    Throw-IfFailed
    git @gitConfigOptions commit -m 'update tree0-test-port to 2.0.0'
    Throw-IfFailed

    $v2GitTree = (git rev-parse 'HEAD:ports/tree0-test-port').Trim()
    Throw-IfFailed

    New-Item -Path './versions/t-' -ItemType Directory | Out-Null
    $versionsJson = @{
        "versions" = @(
            @{
                "version" = "2.0.0";
                "git-tree" = $v2GitTree
            },
            @{
                "version" = "1.0.0";
                "git-tree" = $v1GitTree
            }
        )
    }
    $baselineJson = @{
        "default" = @{
            "tree0-test-port" = @{
                "baseline" = "2.0.0"
            }
        }
    }
    Set-Content -LiteralPath './versions/t-/tree0-test-port.json' -Value (ConvertTo-Json -Depth 5 -InputObject $versionsJson) -Encoding Ascii
    Set-Content -LiteralPath './versions/baseline.json' -Value (ConvertTo-Json -Depth 5 -InputObject $baselineJson) -Encoding Ascii

    $CurrentTest = 'git commit tree0 versions'
    git @gitConfigOptions add -A
    Throw-IfFailed
    git @gitConfigOptions commit --amend --no-edit
    Throw-IfFailed

    $tree0BaselineCommit = (git rev-parse HEAD).Trim()
    Throw-IfFailed
}
finally
{
    Pop-Location
}

$CurrentTest = 'git clone --no-local --filter=tree:0'
git @gitConfigOptions clone --no-local --filter=tree:0 $tree0Upstream $tree0Clone
Throw-IfFailed

$packDir = Join-Path $tree0Clone '.git/objects/pack'
$promisorBefore = (Get-ChildItem -LiteralPath $packDir -Filter '*.promisor').Count
if ($promisorBefore -lt 1) {
    throw "Expected at least one promisor packfile in --filter=tree:0 clone, got $promisorBefore"
}

# Request historical 1.0.0 via override against the HEAD baseline so baseline.json is already local
# and only the historical multi-file port tree requires promisor fetches.
New-Item -Path $tree0ManifestDir -ItemType Directory | Out-Null
$tree0Manifest = @{
    "name" = "tree0-consumer";
    "version" = "1.0.0";
    "builtin-baseline" = $tree0BaselineCommit;
    "dependencies" = @("tree0-test-port");
    "overrides" = @(
        @{
            "name" = "tree0-test-port";
            "version" = "1.0.0"
        }
    )
}
Set-Content -LiteralPath "$tree0ManifestDir/vcpkg.json" -Value (ConvertTo-Json -Depth 5 -InputObject $tree0Manifest) -Encoding Ascii

Run-Vcpkg install @commonArgs --dry-run `
    "--x-builtin-ports-root=$tree0Clone/ports" `
    "--x-builtin-registry-versions-dir=$tree0Clone/versions" `
    "--x-manifest-root=$tree0ManifestDir"
Throw-IfFailed

$promisorAfter = (Get-ChildItem -LiteralPath $packDir -Filter '*.promisor').Count
$promisorDelta = $promisorAfter - $promisorBefore
Write-Host "Promisor packfiles before=$promisorBefore after=$promisorAfter delta=$promisorDelta (expected files=$($expectedFiles.Count))"
if ($promisorDelta -lt 1) {
    throw "Expected promisor fetch(es) for historical tree extraction, but promisor packfile count did not increase (before=$promisorBefore, after=$promisorAfter)"
}
# Batched read-tree --reset -u performs O(1) promisor fetches (typically 2: trees + blobs),
# whereas per-blob checkout-index performs 1 + N fetches (16 for 15 files).
if ($promisorDelta -gt 4) {
    throw "Promisor fetches grew with file count: delta=$promisorDelta for $($expectedFiles.Count) files"
}

$extractedTreeDir = Join-Path $buildtreesRoot "versioning_/versions/tree0-test-port/$v1GitTree"
foreach ($entry in $expectedFiles.GetEnumerator()) {
    $extractedFile = Join-Path $extractedTreeDir $entry.Key
    Require-FileExists $extractedFile
    $actual = Get-Content -LiteralPath $extractedFile -Raw
    if ($actual -ne $entry.Value) {
        throw "Extracted file '$($entry.Key)' mismatch.`nExpected: $($entry.Value)`nActual: $actual"
    }
}

Write-Trace "test SHA-1 and SHA-256 Git registries with hash-like references sharing a fresh cache"
Refresh-TestRoot
New-Item -ItemType Directory -Path $env:X_VCPKG_REGISTRIES_CACHE | Out-Null
$CurrentTest = 'create legacy registry cache with a SHA-256 default'
$legacyCache = Join-Path $env:X_VCPKG_REGISTRIES_CACHE 'git'
git @gitConfigOptions init --object-format=sha256 $legacyCache
Throw-IfFailed

$mixedRegistries = @()
$mixedPortTrees = @{}
$mixedBaselines = @{}
$mixedPortNames = @{}
foreach ($objectFormat in 'sha1', 'sha256') {
    $registry = Join-Path $TestingRoot "registry-$objectFormat"
    $portName = 'mixed-registry-' + ('a' * 32) + "-$objectFormat"
    $mixedPortNames[$objectFormat] = $portName
    # A branch name can look like an object ID of the other format.
    $reference = if ($objectFormat -eq 'sha1') { 'a' * 64 } else { 'a' * 40 }
    $CurrentTest = "create $objectFormat registry"
    git @gitConfigOptions init "--object-format=$objectFormat" "--initial-branch=$reference" $registry
    Throw-IfFailed

    Push-Location $registry
    try {
        New-Item -ItemType Directory -Path "ports/$portName", 'versions/m-' -Force | Out-Null
        @{ name = $portName; version = '1.0.0' } | ConvertTo-Json | Set-Content "ports/$portName/vcpkg.json"
        'set(VCPKG_POLICY_EMPTY_PACKAGE enabled)' | Set-Content "ports/$portName/portfile.cmake"
        git @gitConfigOptions add ports
        Throw-IfFailed
        git @gitConfigOptions commit -m 'Add port'
        Throw-IfFailed
        $portTree = git rev-parse "HEAD:ports/$portName"
        Throw-IfFailed

        @{ versions = @(@{ version = '1.0.0'; 'git-tree' = $portTree }) } |
            ConvertTo-Json -Depth 5 | Set-Content "versions/m-/$portName.json"
        @{ default = @{ $portName = @{ baseline = '1.0.0'; 'port-version' = 0 } } } |
            ConvertTo-Json -Depth 5 | Set-Content 'versions/baseline.json'
        git @gitConfigOptions add versions
        Throw-IfFailed
        git @gitConfigOptions commit -m 'Add versions database'
        Throw-IfFailed
        $baseline = git rev-parse HEAD
        Throw-IfFailed
    }
    finally {
        Pop-Location
    }

    $mixedRegistries += @{
        kind = 'git'
        repository = $registry
        reference = $reference
        baseline = $baseline
        packages = @($portName)
    }
    $mixedPortTrees[$objectFormat] = $portTree
    $mixedBaselines[$objectFormat] = $baseline
}

$mixedManifestDir = Join-Path $TestingRoot 'mixed-registry-manifest'
New-Item -ItemType Directory -Path $mixedManifestDir | Out-Null
@{ dependencies = @($mixedPortNames['sha1'], $mixedPortNames['sha256']) } |
    ConvertTo-Json | Set-Content "$mixedManifestDir/vcpkg.json"
@{ 'default-registry' = $null; registries = $mixedRegistries } |
    ConvertTo-Json -Depth 5 | Set-Content "$mixedManifestDir/vcpkg-configuration.json"

$savedGitDefaultHash = $env:GIT_DEFAULT_HASH
try {
    $env:GIT_DEFAULT_HASH = 'sha256'
    Run-Vcpkg install @commonArgs "--x-manifest-root=$mixedManifestDir" --dry-run
    Throw-IfFailed
}
finally {
    $env:GIT_DEFAULT_HASH = $savedGitDefaultHash
}

foreach ($objectFormat in 'sha1', 'sha256') {
    $CurrentTest = "verify $objectFormat registry cache"
    $cacheGitDir = Join-Path $env:X_VCPKG_REGISTRIES_CACHE "git-$objectFormat/.git"
    $actualObjectFormat = git "--git-dir=$cacheGitDir" rev-parse --show-object-format
    Throw-IfFailed
    if ($actualObjectFormat -ne $objectFormat) {
        throw "Expected cache '$cacheGitDir' to use $objectFormat, got '$actualObjectFormat'"
    }
    $trackingRefs = @(git "--git-dir=$cacheGitDir" for-each-ref --format='%(objectname)' 'refs/vcpkg/')
    Throw-IfFailed
    if ($trackingRefs -notcontains $mixedBaselines[$objectFormat]) {
        throw "Expected a tracking ref in '$cacheGitDir', got: $($trackingRefs -join ', ')"
    }
    $portPathComponent = $mixedPortNames[$objectFormat].Substring(0, 32)
    Require-FileExists "$env:X_VCPKG_REGISTRIES_CACHE/git-trees/$portPathComponent/$($mixedPortTrees[$objectFormat])/portfile.cmake"
    Require-FileNotExists "$env:X_VCPKG_REGISTRIES_CACHE/git-trees/$($mixedPortNames[$objectFormat])"
}

$CurrentTest = 'reuse mixed-format registry tracking refs offline'
foreach ($objectFormat in 'sha1', 'sha256') {
    Remove-Item -Recurse -Force (Join-Path $TestingRoot "registry-$objectFormat")
}
$out = Run-VcpkgAndCaptureOutput install @commonArgs "--x-manifest-root=$mixedManifestDir" --dry-run
Throw-IfFailed
foreach ($registry in $mixedRegistries) {
    Throw-IfContains -Actual $out -Expected "Fetching registry information from $($registry.repository)"
    Throw-IfContains -Actual $out -Expected "Fetching baseline information from $($registry.repository)"
}

# test that git registry fetches do not auto-follow tags into the shared registries cache
Write-Trace "test git registry fetches do not import tags"
Refresh-TestRoot
New-Item -ItemType Directory -Force $env:X_VCPKG_REGISTRIES_CACHE | Out-Null
$tagRegistryDir = "$TestingRoot/tag-conflict-registry"
New-Item -Path $tagRegistryDir -ItemType Directory | Out-Null
$tagRegistryDir = (Get-Item $tagRegistryDir).FullName

Push-Location $tagRegistryDir
try
{
    $CurrentTest = 'git init tag-conflict-registry'
    git @gitConfigOptions init . --initial-branch=main
    Throw-IfFailed

    New-Item -Path './versions' -ItemType Directory | Out-Null
    Set-Content -LiteralPath './versions/baseline.json' -Value '{"default":{}}'

    $CurrentTest = 'git commit initial tagged commit'
    git @gitConfigOptions add versions/baseline.json
    Throw-IfFailed
    git @gitConfigOptions commit -m 'initial commit'
    Throw-IfFailed
    git @gitConfigOptions -c tag.gpgSign=false tag rel
    Throw-IfFailed

    $firstBaseline = (git rev-parse HEAD).Trim()
    Throw-IfFailed

    Set-Content -LiteralPath './vcpkg.json' -Value '{}'
    Set-Content -LiteralPath './vcpkg-configuration.json' -Value (ConvertTo-Json -Depth 5 -InputObject @{
        'default-registry' = @{
            'kind' = 'git'
            'baseline' = ''
            'repository' = $tagRegistryDir
        }
    })

    $CurrentTest = 'vcpkg x-update-baseline with rel tag'
    Run-Vcpkg x-update-baseline
    Throw-IfFailed

    $configAfterFirst = Get-Content -LiteralPath './vcpkg-configuration.json' | ConvertFrom-Json -AsHashTable
    if ($configAfterFirst['default-registry']['baseline'] -ne $firstBaseline) {
        throw "Expected baseline '$firstBaseline', got '$($configAfterFirst['default-registry']['baseline'])'"
    }

    $objectFormat = if ($firstBaseline.Length -eq 64) { 'sha256' } else { 'sha1' }
    $cacheGitDir = Join-Path $env:X_VCPKG_REGISTRIES_CACHE "git-$objectFormat/.git"
    $importedTags = @(git "--git-dir=$cacheGitDir" tag)
    Throw-IfFailed
    if ($importedTags.Count -ne 0) {
        throw "Expected no tags imported into registries cache, found: $($importedTags -join ', ')"
    }

    # Replace tag `rel` with `rel/2025` (a directory/file conflict if tags were imported)
    $CurrentTest = 'git replace tag rel with rel/2025'
    git @gitConfigOptions tag -d rel
    Throw-IfFailed
    git @gitConfigOptions commit --allow-empty -m 'second commit'
    Throw-IfFailed
    git @gitConfigOptions -c tag.gpgSign=false tag -a -m 'release' rel/2025
    Throw-IfFailed

    $secondBaseline = (git rev-parse HEAD).Trim()
    Throw-IfFailed

    $CurrentTest = 'vcpkg x-update-baseline with rel/2025 tag'
    Run-Vcpkg x-update-baseline
    Throw-IfFailed

    $configAfterSecond = Get-Content -LiteralPath './vcpkg-configuration.json' | ConvertFrom-Json -AsHashTable
    if ($configAfterSecond['default-registry']['baseline'] -ne $secondBaseline) {
        throw "Expected baseline '$secondBaseline', got '$($configAfterSecond['default-registry']['baseline'])'"
    }

    # Also verify an explicit tag reference still fetches without importing tags into refs/tags/
    Set-Content -LiteralPath './vcpkg-configuration.json' -Value (ConvertTo-Json -Depth 5 -InputObject @{
        'default-registry' = @{
            'kind' = 'git'
            'baseline' = ''
            'repository' = $tagRegistryDir
            'reference' = 'rel/2025'
        }
    })

    $CurrentTest = 'vcpkg x-update-baseline with explicit tag reference'
    Run-Vcpkg x-update-baseline
    Throw-IfFailed

    $configAfterTagRef = Get-Content -LiteralPath './vcpkg-configuration.json' | ConvertFrom-Json -AsHashTable
    if ($configAfterTagRef['default-registry']['baseline'] -ne $secondBaseline) {
        throw "Expected baseline '$secondBaseline' for tag reference, got '$($configAfterTagRef['default-registry']['baseline'])'"
    }

    $importedTagsAfter = @(git "--git-dir=$cacheGitDir" tag)
    Throw-IfFailed
    if ($importedTagsAfter.Count -ne 0) {
        throw "Expected no tags imported into registries cache after tag ref fetch, found: $($importedTagsAfter -join ', ')"
    }
}
finally
{
    Pop-Location
}
