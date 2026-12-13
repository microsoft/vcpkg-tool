. $PSScriptRoot/../end-to-end-tests-prelude.ps1

# Tests that a restore from object storage (x-aws) writes the archives back into the local files cache.
# A fake AWS CLI maps s3://<path> to a local folder.

$commonArgs += @(
    "--host-triplet",
    $Triplet,
    "--overlay-ports=$PSScriptRoot/../e2e-ports"
)

$fakeAwsDir = Join-Path $TestingRoot 'fake-aws'
$fakeS3Root = Join-Path $TestingRoot 'fake-s3'
$localCache = Join-Path $TestingRoot 'local-cache'
New-Item -ItemType Directory -Force $fakeAwsDir, $fakeS3Root, $localCache | Out-Null

# The fake AWS CLI files contain no paths: they find each other and the fake bucket (../fake-s3) from their own folder.
Set-Content -LiteralPath (Join-Path $fakeAwsDir 'fake-aws.ps1') -Encoding utf8 -Value @'
# Usage: fake-aws.ps1 s3 (ls <url> | cp <source> <destination>)
$root = Join-Path $PSScriptRoot '../fake-s3'
function Get-LocalPath([string]$Path) {
    if ($Path.StartsWith('s3://')) {
        return Join-Path $root $Path.Substring('s3://'.Length)
    }

    return $Path
}

if ($args[0] -ne 's3') {
    exit 1
}

switch ($args[1]) {
    'ls' {
        $path = Get-LocalPath $args[2]
        if (Test-Path -LiteralPath $path -PathType Leaf) {
            Write-Output "2026-01-01 00:00:00 1 $(Split-Path -Leaf $path)"
            exit 0
        }

        # Like the real AWS CLI, print nothing and exit with 1 for a missing object.
        exit 1
    }
    'cp' {
        $source = Get-LocalPath $args[2]
        $destination = Get-LocalPath $args[3]
        New-Item -ItemType Directory -Force (Split-Path -Parent $destination) | Out-Null
        Copy-Item -LiteralPath $source -Destination $destination -ErrorAction Stop
        exit 0
    }
}

exit 1
'@

if ($IsWindows) {
    Set-Content -LiteralPath (Join-Path $fakeAwsDir 'aws.cmd') -Encoding Ascii -Value @'
@echo off
if "%~1"=="--version" (
    echo aws-cli/2.99.0 Python/3.0.0 fake/1.0
    exit /b 0
)
pwsh -NoProfile -NonInteractive -File "%~dp0fake-aws.ps1" %*
exit /b %ERRORLEVEL%
'@
} else {
    $fakeAws = Join-Path $fakeAwsDir 'aws'
    Set-Content -LiteralPath $fakeAws -Encoding Ascii -Value @'
#!/bin/sh
if [ "$1" = "--version" ]; then
    echo "aws-cli/2.99.0 Python/3.0.0 fake/1.0"
    exit 0
fi
exec pwsh -NoProfile -NonInteractive -File "$(dirname "$0")/fake-aws.ps1" "$@"
'@
    chmod +x $fakeAws
}

# vcpkg takes the first aws on PATH that is new enough. The test runner restores PATH after this suite.
$env:PATH = $fakeAwsDir + [System.IO.Path]::PathSeparator + $env:PATH

$s3Prefix = 's3://vcpkg-e2e/archives/'
$readFromS3 = "--x-binarysource=clear;files,$localCache,readwrite;x-aws,$s3Prefix,read"
$readFromLocalCacheOnly = "--x-binarysource=clear;files,$localCache,read"
# Two packages in one restore check that each archive is written back under its own ABI.
$installArgs = $commonArgs + @('install', 'vcpkg-empty-port', 'vcpkg-policy-empty-package')

function Reset-Installed {
    Remove-Item -Recurse -Force $installRoot, $buildtreesRoot -ErrorAction SilentlyContinue
}

function Reset-LocalCache {
    Remove-Item -Recurse -Force $localCache -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force $localCache | Out-Null
}

function Get-LocalArchive([string]$Abi) {
    return Join-Path $localCache "$($Abi.Substring(0, 2))/$Abi.zip"
}

function Require-LocalArchivesMatchS3 {
    foreach ($s3Archive in $s3Archives) {
        $localArchive = Get-LocalArchive $s3Archive.BaseName
        Require-FileExists $localArchive
        Throw-IfNonEqual -Actual (Get-FileHash $localArchive).Hash -Expected (Get-FileHash $s3Archive.FullName).Hash
    }
}

function Require-NoDownloadsLeft {
    $downloads = @(Get-ChildItem -LiteralPath $buildtreesRoot -File -ErrorAction SilentlyContinue |
        Where-Object Extension -eq '.zip')
    if ($downloads.Count -ne 0) {
        Write-Stack
        throw "'$Script:CurrentTest' did not remove the downloaded archives: $($downloads.Name -join ', ')"
    }
}

# Build both packages once and upload their archives to the fake S3 bucket.
Run-Vcpkg -TestArgs ($installArgs + @("--x-binarysource=clear;x-aws,$s3Prefix,write"))
Throw-IfFailed
$s3Archives = @(Get-ChildItem -LiteralPath (Join-Path $fakeS3Root 'vcpkg-e2e/archives') -Filter '*.zip')
if ($s3Archives.Count -ne 2) {
    throw "Expected 2 archives in the fake S3 bucket, but found $($s3Archives.Count)"
}

# A restore from object storage writes each archive into the local files cache, removes the downloads and prints no
# warnings.
Reset-Installed
$output = Run-VcpkgAndCaptureOutput -TestArgs ($installArgs + @($readFromS3, '--only-binarycaching'))
Throw-IfFailed
Throw-IfNonContains -Actual $output -Expected 'Restored 2 package(s) from AWS'
Throw-IfContains -Actual $output -Expected 'warning:'
Require-LocalArchivesMatchS3
Require-NoDownloadsLeft

# The next restore needs only the local files cache.
Reset-Installed
Run-Vcpkg -TestArgs ($installArgs + @($readFromLocalCacheOnly, '--only-binarycaching'))
Throw-IfFailed

# A restore from object storage replaces local archives that fail to extract.
foreach ($s3Archive in $s3Archives) {
    Set-Content -LiteralPath (Get-LocalArchive $s3Archive.BaseName) -Value 'not a zip file'
}

Reset-Installed
Run-Vcpkg -TestArgs ($installArgs + @($readFromS3, '--only-binarycaching'))
Throw-IfFailed
Require-LocalArchivesMatchS3
Require-NoDownloadsLeft

# A downloaded archive that fails to extract is not written back, and its download is removed. The other archive is
# still restored and written back.
Reset-LocalCache
$corruptArchive = $s3Archives[0].FullName
$goodArchive = Join-Path $TestingRoot 'good-archive.zip'
Move-Item -LiteralPath $corruptArchive -Destination $goodArchive
Set-Content -LiteralPath $corruptArchive -Value 'not a zip file'
Reset-Installed
$output = Run-VcpkgAndCaptureOutput -TestArgs ($installArgs + @($readFromS3, '--only-binarycaching'))
Throw-IfNotFailed
Throw-IfNonContains -Actual $output -Expected 'Restored 1 package(s) from AWS'
Require-FileNotExists (Get-LocalArchive $s3Archives[0].BaseName)
Require-FileExists (Get-LocalArchive $s3Archives[1].BaseName)
Require-NoDownloadsLeft
Move-Item -LiteralPath $goodArchive -Destination $corruptArchive -Force

# A failed write-back is a warning, not an error. It does not fail the restore, and the downloads are removed.
# A file in place of each shard folder makes the write-back fail.
Reset-LocalCache
foreach ($s3Archive in $s3Archives) {
    Set-Content -LiteralPath (Join-Path $localCache $s3Archive.BaseName.Substring(0, 2)) -Value 'not a folder'
}

Reset-Installed
$output = Run-VcpkgAndCaptureOutput -TestArgs ($installArgs + @($readFromS3, '--only-binarycaching'))
Throw-IfFailed
Throw-IfNonContains -Actual $output -Expected 'warning: create_directories('
Throw-IfContains -Actual $output -Expected 'error:'
foreach ($s3Archive in $s3Archives) {
    Require-FileNotExists (Get-LocalArchive $s3Archive.BaseName)
}

Require-NoDownloadsLeft

# When the move fails, the write-back falls back to a copy. A directory in place of each archive makes both the move
# and the rename of the copy fail on every platform. The downloads and the temporary copies must still be removed.
Reset-LocalCache
foreach ($s3Archive in $s3Archives) {
    $localArchive = Get-LocalArchive $s3Archive.BaseName
    New-Item -ItemType Directory -Force $localArchive | Out-Null
    Set-Content -LiteralPath (Join-Path $localArchive 'placeholder.txt') -Value 'not an archive'
}

Reset-Installed
Run-Vcpkg -TestArgs ($installArgs + @($readFromS3, '--only-binarycaching'))
Throw-IfFailed
Require-NoDownloadsLeft
foreach ($s3Archive in $s3Archives) {
    $abi = $s3Archive.BaseName
    $temporaryCopies = @(Get-ChildItem -LiteralPath (Split-Path -Parent (Get-LocalArchive $abi)) |
        Where-Object Name -like "$abi.zip.*")
    if ($temporaryCopies.Count -ne 0) {
        Write-Stack
        throw "'$Script:CurrentTest' did not remove the temporary copies: $($temporaryCopies.Name -join ', ')"
    }
}

# With two files write folders, the write-back uses only the first one.
Reset-LocalCache
$secondCache = Join-Path $TestingRoot 'second-cache'
New-Item -ItemType Directory -Force $secondCache | Out-Null
Reset-Installed
Run-Vcpkg -TestArgs ($installArgs + @(
    "--x-binarysource=clear;files,$localCache,readwrite;files,$secondCache,write;x-aws,$s3Prefix,read",
    '--only-binarycaching'))
Throw-IfFailed
Require-LocalArchivesMatchS3
$secondCacheFiles = @(Get-ChildItem -LiteralPath $secondCache -Recurse -File)
if ($secondCacheFiles.Count -ne 0) {
    Write-Stack
    throw "'$Script:CurrentTest' wrote to the second write folder: $($secondCacheFiles.Name -join ', ')"
}
