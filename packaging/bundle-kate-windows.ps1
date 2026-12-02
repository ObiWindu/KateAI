# SPDX-FileCopyrightText: 2026 ObiWindu <obi.wandu@proton.me>
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# Create a portable Kate ZIP with the plugin built against the same Craft stack.
# -SkipKate reuses a Kate build already installed in CraftRoot.
[CmdletBinding()]
param(
    [string] $Out = "",
    [switch] $SkipKate,
    [string] $CraftRoot = "C:\CraftRoot",
    [string] $SourceDir = (Join-Path $PSScriptRoot "..")
)

$ErrorActionPreference = "Stop"
$Root = (Resolve-Path -LiteralPath $SourceDir).Path
$version = Select-String -LiteralPath (Join-Path $Root "CMakeLists.txt") -Pattern '^project\(kateai VERSION ([^ ]+) ' |
    Select-Object -First 1
if (-not $version) { throw "Could not read the Kate AI version from CMakeLists.txt" }
$version = $version.Matches[0].Groups[1].Value
$arch = $env:PROCESSOR_ARCHITECTURE
if (-not $arch) { $arch = "AMD64" }
if (-not $Out) {
    $Out = Join-Path $PSScriptRoot "dist/kate-bundle-$version-windows-$arch.zip"
}
$Out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out)

$work = Join-Path ([IO.Path]::GetTempPath()) ([IO.Path]::GetRandomFileName())
New-Item -ItemType Directory -Path $work | Out-Null
try {
    $pluginArtifacts = Join-Path $work "plugin"
    & (Join-Path $PSScriptRoot "ci/windows-build.ps1") -BuildType Release `
        -SourceDir $Root -ArtifactsDir $pluginArtifacts -CraftRoot $CraftRoot -WithKate:(-not $SkipKate)

    # Craft collects the Kate runtime dependencies in its archive directory.
    # Use its portable packager so the bundle does not depend on NSIS.
    craft --ci-mode --options '[Packager]PackageType=PortablePackager' --package kate
    if ($LASTEXITCODE -ne 0) { throw "Craft packaging for Kate failed with exit code $LASTEXITCODE" }
    $kateArchive = (craft -q --ci-mode --get 'archiveDir()' kate | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or -not $kateArchive) { throw "Could not locate Craft's Kate package directory" }
    if (-not (Test-Path -LiteralPath (Join-Path $kateArchive "bin/kate.exe") -PathType Leaf) -or
        -not (Test-Path -LiteralPath (Join-Path $kateArchive "bin/platforms/qwindows.dll") -PathType Leaf)) {
        throw "Craft's Kate package is missing Kate or its Qt platform plugin: $kateArchive"
    }

    $stage = Join-Path $work "Kate"
    New-Item -ItemType Directory -Path $stage | Out-Null
    Copy-Item -Path (Join-Path $kateArchive "*") -Destination $stage -Recurse -Force
    $pluginPath = "bin/kf6/ktexteditor/kateai.dll"
    $pluginDest = Join-Path $stage $pluginPath
    New-Item -ItemType Directory -Path (Split-Path -Parent $pluginDest) -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $pluginArtifacts "kateai.dll") -Destination $pluginDest -Force

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = Join-Path $work "bundle.zip"
    [IO.Compression.ZipFile]::CreateFromDirectory($stage, $zip)
    $bundle = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        $entries = $bundle.Entries | ForEach-Object { $_.FullName.Replace('\', '/') }
        if ($entries -notcontains "bin/kate.exe" -or $entries -notcontains $pluginPath) {
            throw "The Windows bundle is missing Kate or Kate AI"
        }
    } finally {
        $bundle.Dispose()
    }

    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Out) | Out-Null
    Move-Item -LiteralPath $zip -Destination $Out -Force
    Get-Item -LiteralPath $Out
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force
}
