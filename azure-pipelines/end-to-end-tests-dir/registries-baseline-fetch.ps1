. "$PSScriptRoot/../end-to-end-tests-prelude.ps1"

# Create a local git registry with:
# - main (HEAD): $mainBaselineCommit (vcpkg-internal-e2e-test-port @ 1.0.0) followed by a commit
#   adding vcpkg-internal-e2e-test-port2 to versions/
# - orphan-branch (unreachable from HEAD): $orphanBaselineCommit (vcpkg-internal-e2e-test-port2 @ 1.0.0)
$gitRegistryUpstream = Join-Path $TestingRoot 'baseline-fetch-upstream'
New-Item -Path $gitRegistryUpstream -ItemType Directory | Out-Null
$gitRegistryUpstream = (Get-Item $gitRegistryUpstream).FullName

Push-Location $gitRegistryUpstream
try
{
    $CurrentTest = 'git init baseline-fetch-upstream'
    git @gitConfigOptions init .
    Throw-IfFailed
    git config uploadpack.allowAnySHA1InWant true
    Throw-IfFailed

    $CurrentTest = 'git switch --orphan main'
    git @gitConfigOptions switch --orphan main
    Throw-IfFailed

    Copy-Item -Recurse -LiteralPath "$PSScriptRoot/../e2e-ports/vcpkg-internal-e2e-test-port" -Destination '.'
    $CurrentTest = 'git commit port1'
    git @gitConfigOptions add -A
    Throw-IfFailed
    git @gitConfigOptions commit -m 'add vcpkg-internal-e2e-test-port'
    Throw-IfFailed

    $port1GitTree = (git rev-parse 'HEAD:vcpkg-internal-e2e-test-port').Trim()
    Throw-IfFailed

    New-Item -Path './versions/v-' -ItemType Directory | Out-Null
    Set-Content -LiteralPath './versions/baseline.json' -Value (ConvertTo-Json -Depth 5 -InputObject @{
        'default' = @{
            'vcpkg-internal-e2e-test-port' = @{ 'baseline' = '1.0.0' }
        }
    })
    Set-Content -LiteralPath './versions/v-/vcpkg-internal-e2e-test-port.json' -Value (ConvertTo-Json -Depth 5 -InputObject @{
        'versions' = @(
            @{ 'version-string' = '1.0.0'; 'git-tree' = $port1GitTree }
        )
    })

    $CurrentTest = 'git commit --amend port1 versions'
    git @gitConfigOptions add -A
    Throw-IfFailed
    git @gitConfigOptions commit --amend --no-edit
    Throw-IfFailed

    $mainBaselineCommit = (git rev-parse HEAD).Trim()
    Throw-IfFailed

    $CurrentTest = 'git switch --orphan orphan-branch'
    git @gitConfigOptions switch --orphan orphan-branch
    Throw-IfFailed

    Copy-Item -Recurse -LiteralPath "$PSScriptRoot/../e2e-ports/vcpkg-internal-e2e-test-port2" -Destination '.'
    $CurrentTest = 'git commit port2'
    git @gitConfigOptions add -A
    Throw-IfFailed
    git @gitConfigOptions commit -m 'add vcpkg-internal-e2e-test-port2'
    Throw-IfFailed

    $port2GitTree = (git rev-parse 'HEAD:vcpkg-internal-e2e-test-port2').Trim()
    Throw-IfFailed

    New-Item -Path './versions/v-' -ItemType Directory | Out-Null
    Set-Content -LiteralPath './versions/baseline.json' -Value (ConvertTo-Json -Depth 5 -InputObject @{
        'default' = @{
            'vcpkg-internal-e2e-test-port2' = @{ 'baseline' = '1.0.0' }
        }
    })
    Set-Content -LiteralPath './versions/v-/vcpkg-internal-e2e-test-port2.json' -Value (ConvertTo-Json -Depth 5 -InputObject @{
        'versions' = @(
            @{ 'version-string' = '1.0.0'; 'git-tree' = $port2GitTree }
        )
    })

    $CurrentTest = 'git commit --amend port2 versions'
    git @gitConfigOptions add -A
    Throw-IfFailed
    git @gitConfigOptions commit --amend --no-edit
    Throw-IfFailed

    $orphanBaselineCommit = (git rev-parse HEAD).Trim()
    Throw-IfFailed

    # Create an orphan commit without versions/baseline.json for Case 4b
    $CurrentTest = 'git switch --orphan no-baseline-branch'
    git @gitConfigOptions switch --orphan no-baseline-branch
    Throw-IfFailed

    Set-Content -LiteralPath './README.txt' -Value 'commit without versions/baseline.json'
    $CurrentTest = 'git commit no-baseline'
    git @gitConfigOptions add -A
    Throw-IfFailed
    git @gitConfigOptions commit -m 'commit without baseline.json'
    Throw-IfFailed

    $noBaselineCommit = (git rev-parse HEAD).Trim()
    Throw-IfFailed

    # Record port2 in HEAD's versions database so HEAD's versions tree can resolve port2@1.0.0
    # while $orphanBaselineCommit remains unreachable from HEAD.
    $CurrentTest = 'git switch main'
    git @gitConfigOptions switch main
    Throw-IfFailed

    Set-Content -LiteralPath './versions/v-/vcpkg-internal-e2e-test-port2.json' -Value (ConvertTo-Json -Depth 5 -InputObject @{
        'versions' = @(
            @{ 'version-string' = '1.0.0'; 'git-tree' = $port2GitTree }
        )
    })

    $CurrentTest = 'git commit port2 versions entry on main'
    git @gitConfigOptions add -A
    Throw-IfFailed
    git @gitConfigOptions commit -m 'record vcpkg-internal-e2e-test-port2 in main versions'
    Throw-IfFailed
}
finally
{
    Pop-Location
}

$fetchHeadLine = "Fetching registry information from $gitRegistryUpstream (HEAD)..."
$fetchBaselineLine = "Fetching baseline information from $gitRegistryUpstream..."

# Case 2: cold cache, baseline reachable from configured reference (HEAD)
Write-Trace 'test git registry baseline reachable from HEAD (case 2)'
$env:X_VCPKG_REGISTRIES_CACHE = Join-Path $TestingRoot 'cache-case2'
New-Item -ItemType Directory -Force $env:X_VCPKG_REGISTRIES_CACHE | Out-Null
$manifestDir = Join-Path $TestingRoot 'manifest-case2'
New-Item -ItemType Directory -Force $manifestDir | Out-Null
Set-Content -LiteralPath "$manifestDir/vcpkg.json" -Value (ConvertTo-Json -Depth 5 -InputObject @{
    'name' = 'case2-test'
    'version-string' = '1.0.0'
    'dependencies' = @('vcpkg-internal-e2e-test-port')
})
Set-Content -LiteralPath "$manifestDir/vcpkg-configuration.json" -Value (ConvertTo-Json -Depth 5 -InputObject @{
    'default-registry' = $null
    'registries' = @(
        @{
            'kind' = 'git'
            'repository' = $gitRegistryUpstream
            'reference' = 'HEAD'
            'baseline' = $mainBaselineCommit
            'packages' = @('vcpkg-internal-e2e-test-port')
        }
    )
})

$out = Run-VcpkgAndCaptureOutput install @commonArgs --dry-run "--x-manifest-root=$manifestDir"
Throw-IfFailed
$headMatches = ([regex]::Matches($out, [regex]::Escape($fetchHeadLine))).Count
if ($headMatches -ne 1) {
    throw "Case 2: expected 1 HEAD fetch, got $headMatches`n$out"
}
Throw-IfContains -Actual $out -Expected $fetchBaselineLine

# Case 1 (after Case 2): warm cache with fresh install root reads directly from local repo without fetching
Write-Trace 'test git registry baseline already in local repo after Case 2 (case 1)'
$freshInstallRoot = Join-Path $TestingRoot 'installed-case1-after-case2'
$out = Run-VcpkgAndCaptureOutput install --triplet $Triplet `
    "--x-buildtrees-root=$buildtreesRoot" "--x-install-root=$freshInstallRoot" "--x-packages-root=$packagesRoot" `
    --dry-run "--x-manifest-root=$manifestDir"
Throw-IfFailed
Throw-IfContains -Actual $out -Expected $fetchHeadLine
Throw-IfContains -Actual $out -Expected $fetchBaselineLine

# Case 3: cold cache, baseline unreachable from HEAD, fetched directly by SHA
Write-Trace 'test git registry baseline unreachable from HEAD, fetched by SHA (case 3)'
$env:X_VCPKG_REGISTRIES_CACHE = Join-Path $TestingRoot 'cache-case3'
New-Item -ItemType Directory -Force $env:X_VCPKG_REGISTRIES_CACHE | Out-Null
$manifestDir = Join-Path $TestingRoot 'manifest-case3'
New-Item -ItemType Directory -Force $manifestDir | Out-Null
Set-Content -LiteralPath "$manifestDir/vcpkg.json" -Value (ConvertTo-Json -Depth 5 -InputObject @{
    'name' = 'case3-test'
    'version-string' = '1.0.0'
    'dependencies' = @('vcpkg-internal-e2e-test-port2')
})
Set-Content -LiteralPath "$manifestDir/vcpkg-configuration.json" -Value (ConvertTo-Json -Depth 5 -InputObject @{
    'default-registry' = $null
    'registries' = @(
        @{
            'kind' = 'git'
            'repository' = $gitRegistryUpstream
            'reference' = 'HEAD'
            'baseline' = $orphanBaselineCommit
            'packages' = @('vcpkg-internal-e2e-test-port2')
        }
    )
})

$out = Run-VcpkgAndCaptureOutput install @commonArgs --dry-run "--x-manifest-root=$manifestDir"
Throw-IfFailed
$headMatches = ([regex]::Matches($out, [regex]::Escape($fetchHeadLine))).Count
if ($headMatches -ne 1) {
    throw "Case 3: expected 1 HEAD fetch, got $headMatches`n$out"
}
$baselineMatches = ([regex]::Matches($out, [regex]::Escape($fetchBaselineLine))).Count
if ($baselineMatches -ne 1) {
    throw "Case 3: expected 1 baseline SHA fetch, got $baselineMatches`n$out"
}

# Verify step 3a created a tracking ref pointing at $orphanBaselineCommit
$objectFormat = if ($orphanBaselineCommit.Length -eq 64) { 'sha256' } else { 'sha1' }
$trackingRefs = git --git-dir "$env:X_VCPKG_REGISTRIES_CACHE/git-$objectFormat/.git" for-each-ref --format='%(objectname)' 'refs/vcpkg/'
Throw-IfFailed
if (-not ($trackingRefs -contains $orphanBaselineCommit)) {
    throw "Case 3: expected a refs/vcpkg/ tracking ref pointing to $orphanBaselineCommit, got:`n$($trackingRefs -join "`n")"
}

# Case 1 (after Case 3): warm cache with fresh install root reads orphan baseline directly without fetching
Write-Trace 'test git registry baseline already in local repo after Case 3 (case 1)'
$freshInstallRoot = Join-Path $TestingRoot 'installed-case1-after-case3'
$out = Run-VcpkgAndCaptureOutput install --triplet $Triplet `
    "--x-buildtrees-root=$buildtreesRoot" "--x-install-root=$freshInstallRoot" "--x-packages-root=$packagesRoot" `
    --dry-run "--x-manifest-root=$manifestDir"
Throw-IfFailed
Throw-IfContains -Actual $out -Expected $fetchHeadLine
Throw-IfContains -Actual $out -Expected $fetchBaselineLine

# Case 4a: cold cache, nonexistent baseline SHA fails after trying HEAD and SHA fetch
Write-Trace 'test git registry nonexistent baseline SHA fails (case 4a)'
$env:X_VCPKG_REGISTRIES_CACHE = Join-Path $TestingRoot 'cache-case4a'
New-Item -ItemType Directory -Force $env:X_VCPKG_REGISTRIES_CACHE | Out-Null
$manifestDir = Join-Path $TestingRoot 'manifest-case4a'
New-Item -ItemType Directory -Force $manifestDir | Out-Null
Set-Content -LiteralPath "$manifestDir/vcpkg.json" -Value (ConvertTo-Json -Depth 5 -InputObject @{
    'name' = 'case4a-test'
    'version-string' = '1.0.0'
    'dependencies' = @('vcpkg-internal-e2e-test-port')
})
Set-Content -LiteralPath "$manifestDir/vcpkg-configuration.json" -Value (ConvertTo-Json -Depth 5 -InputObject @{
    'default-registry' = $null
    'registries' = @(
        @{
            'kind' = 'git'
            'repository' = $gitRegistryUpstream
            'reference' = 'HEAD'
            'baseline' = '1' * $mainBaselineCommit.Length
            'packages' = @('vcpkg-internal-e2e-test-port')
        }
    )
})

$out = Run-VcpkgAndCaptureOutput install @commonArgs --dry-run "--x-manifest-root=$manifestDir"
Throw-IfNotFailed
Throw-IfNonContains -Actual $out -Expected $fetchHeadLine
Throw-IfNonContains -Actual $out -Expected $fetchBaselineLine
Throw-IfNonContains -Actual $out -Expected "Failed to fetch $gitRegistryUpstream"

# Case 4b: cold cache, fetchable commit without versions/baseline.json fails after reading fails
Write-Trace 'test git registry commit without versions/baseline.json fails (case 4b)'
$env:X_VCPKG_REGISTRIES_CACHE = Join-Path $TestingRoot 'cache-case4b'
New-Item -ItemType Directory -Force $env:X_VCPKG_REGISTRIES_CACHE | Out-Null
$manifestDir = Join-Path $TestingRoot 'manifest-case4b'
New-Item -ItemType Directory -Force $manifestDir | Out-Null
Set-Content -LiteralPath "$manifestDir/vcpkg.json" -Value (ConvertTo-Json -Depth 5 -InputObject @{
    'name' = 'case4b-test'
    'version-string' = '1.0.0'
    'dependencies' = @('vcpkg-internal-e2e-test-port')
})
Set-Content -LiteralPath "$manifestDir/vcpkg-configuration.json" -Value (ConvertTo-Json -Depth 5 -InputObject @{
    'default-registry' = $null
    'registries' = @(
        @{
            'kind' = 'git'
            'repository' = $gitRegistryUpstream
            'reference' = 'HEAD'
            'baseline' = $noBaselineCommit
            'packages' = @('vcpkg-internal-e2e-test-port')
        }
    )
})

$out = Run-VcpkgAndCaptureOutput install @commonArgs --dry-run "--x-manifest-root=$manifestDir"
Throw-IfNotFailed
Throw-IfNonContains -Actual $out -Expected $fetchHeadLine
Throw-IfNonContains -Actual $out -Expected $fetchBaselineLine
Throw-IfNonContains -Actual $out -Expected "Couldn't find baseline in $gitRegistryUpstream at $noBaselineCommit for vcpkg-internal-e2e-test-port."

# Two registry declarations sharing (repository, reference="HEAD") with different baselines
# (one reachable from HEAD, one unreachable from HEAD) must only fetch HEAD once.
Write-Trace 'test two git registries sharing repository+reference only fetch HEAD once during install'
$env:X_VCPKG_REGISTRIES_CACHE = Join-Path $TestingRoot 'cache-two-registries'
New-Item -ItemType Directory -Force $env:X_VCPKG_REGISTRIES_CACHE | Out-Null
$manifestDir = Join-Path $TestingRoot 'manifest-two-registries'
New-Item -ItemType Directory -Force $manifestDir | Out-Null
Set-Content -LiteralPath "$manifestDir/vcpkg.json" -Value (ConvertTo-Json -Depth 5 -InputObject @{
    'name' = 'two-registries-test'
    'version-string' = '1.0.0'
    'dependencies' = @(
        'vcpkg-internal-e2e-test-port',
        'vcpkg-internal-e2e-test-port2'
    )
})
Set-Content -LiteralPath "$manifestDir/vcpkg-configuration.json" -Value (ConvertTo-Json -Depth 5 -InputObject @{
    'default-registry' = $null
    'registries' = @(
        @{
            'kind' = 'git'
            'repository' = $gitRegistryUpstream
            'reference' = 'HEAD'
            'baseline' = $mainBaselineCommit
            'packages' = @('vcpkg-internal-e2e-test-port')
        },
        @{
            'kind' = 'git'
            'repository' = $gitRegistryUpstream
            'reference' = 'HEAD'
            'baseline' = $orphanBaselineCommit
            'packages' = @('vcpkg-internal-e2e-test-port2')
        }
    )
})

$out = Run-VcpkgAndCaptureOutput install @commonArgs --dry-run "--x-manifest-root=$manifestDir"
Throw-IfFailed
$headMatches = ([regex]::Matches($out, [regex]::Escape($fetchHeadLine))).Count
if ($headMatches -ne 1) {
    throw "Two-registry install: expected 1 HEAD fetch for $gitRegistryUpstream, got $headMatches`n$out"
}
$baselineMatches = ([regex]::Matches($out, [regex]::Escape($fetchBaselineLine))).Count
if ($baselineMatches -ne 1) {
    throw "Two-registry install: expected 1 baseline SHA fetch for $gitRegistryUpstream, got $baselineMatches`n$out"
}
