# SPDX-License-Identifier: GPL-3.0-or-later
# BL-017: everything a test on a real computer needs, built with one command
# (docs/START_HERE_KO.md). For the person's own use on this computer: nothing
# is installed, uploaded or distributed (docs/LICENSING.md, section 3).
#
#   tools\windows\build.cmd                                   without ASIO
#   tools\windows\build.cmd -AsioSdkZip C:\path\asiosdk.zip   with ASIO
#
# The ASIO SDK is Steinberg's: each person downloads it from steinberg.net.
# Only the reviewed package is accepted (tools\asio\asio_compat.py).
#
# Result: out\JamRoomTest\ with p2win, p2pair, p2bridge, p2rec and the plugin.
# Logs in that folder are never touched. Exit code: 0 ready, 1 no usable build,
# 3 built, but two programs on this computer did not play without a gap.
# The log of the build has paths of this computer in it: not for publishing.
#
# ASCII only: Windows PowerShell 5.1 reads a file without BOM in the local code page.
[CmdletBinding()]
param(
    [string]$AsioSdkZip = '',
    [switch]$NoCheck
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$sonobusCommit = '35f1062dab196b9838a4bb529c4bf6592b7f5987'  # cmake/SonoBus.cmake
$sdkSha256 = 'ef5c3d2d6ce0ee83adfd90dad9fc1c77a7e0e82e46218312ff610919503d8da6'  # tools/asio/asio_compat.py

function Stop-Build([string]$what, [string]$next) {
    Write-Host ''
    Write-Host "BUILD FAILED: $what"
    if ($next) { Write-Host "  -> $next" }
    exit 1
}

# Runs a program; its output goes to the screen and to $log. Returns the exit code.
function Invoke-Logged([string]$program, [string[]]$arguments) {
    # Windows PowerShell makes an error record of each stderr line: not a failure here.
    $ErrorActionPreference = 'Continue'
    $file = New-Object System.IO.StreamWriter($log, $true)  # UTF-8; Tee-Object would write UTF-16
    try { & $program @arguments 2>&1 | ForEach-Object { $file.WriteLine("$_"); Write-Host "$_" } } finally { $file.Close() }
    return $LASTEXITCODE
}

function Find-Program([string]$name) {
    $c = Get-Command $name -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($c) { return $c.Source }
    return $null
}

# ---- what must be there
if (-not [Environment]::Is64BitOperatingSystem) { Stop-Build '64-bit Windows is needed' '' }
$git = Find-Program 'git.exe'
if (-not $git) { Stop-Build 'Git was not found' 'install Git for Windows, open a new window, run this again' }

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = $null
if (Test-Path $vswhere) {
    $vs = & $vswhere -products * -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
}
if (-not $vs) { Stop-Build 'Visual Studio 2022 with C++ was not found' 'install Visual Studio 2022 (or its Build Tools) with "Desktop development with C++"' }

$cmake = Find-Program 'cmake.exe'
if (-not $cmake) {
    $inVs = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    if (Test-Path $inVs) { $cmake = $inVs }
}
if (-not $cmake) { Stop-Build 'CMake was not found' 'add "C++ CMake tools for Windows" in the Visual Studio Installer' }
$ctest = Join-Path (Split-Path $cmake) 'ctest.exe'

$asio = [bool]$AsioSdkZip
$python = $null
if ($asio) {
    if (-not (Test-Path -LiteralPath $AsioSdkZip -PathType Leaf)) { Stop-Build 'the ASIO SDK package is not at the path given' 'check -AsioSdkZip' }
    $AsioSdkZip = (Resolve-Path -LiteralPath $AsioSdkZip).Path
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $AsioSdkZip).Hash.ToLower() -ne $sdkSha256) {
        Stop-Build 'this is not the reviewed ASIO SDK package (SHA-256 differs)' 'use the ASIO 2.3 package from steinberg.net; report it if that is what you have'
    }
    # python.exe can be the Store's placeholder, which only opens the Store: ask it.
    foreach ($name in 'python.exe', 'py.exe') {
        $p = Find-Program $name
        if (-not $p) { continue }
        $said = ''
        try { $ErrorActionPreference = 'Continue'; $said = "$(& $p --version 2>&1)" } catch { } finally { $ErrorActionPreference = 'Stop' }
        if ($said -match '^Python 3\.') { $python = $p; break }
    }
    if (-not $python) { Stop-Build 'Python 3 was not found (needed for ASIO only)' 'install Python 3 from python.org with "Add to PATH", open a new window' }
}

# ---- configure
$name = if ($asio) { 'build-asio' } else { 'build' }
$build = Join-Path $root $name
New-Item -ItemType Directory -Force $build | Out-Null
$log = Join-Path $build 'jamroom-build.log'  # a full path: .NET has a current folder of its own
Set-Content -LiteralPath $log -Value 'JamRoom test build'
$commit = "$(& $git -C $root rev-parse --short=10 HEAD)"
Write-Host "Commit $commit, ASIO $(if ($asio) { 'on' } else { 'off' }). The first time takes 5 to 20 minutes."

$options = @('-S', $root, '-B', $build, '-G', 'Visual Studio 17 2022', '-A', 'x64', '-DJAE_WINDOWS_DEVICE=ON', '-DJAE_BRIDGE_PLUGIN=ON')
if ($asio) {
    $sdk = Join-Path $build '_asiosdk'
    if (-not (Get-ChildItem $sdk -Recurse -Filter iasiodrv.h -ErrorAction SilentlyContinue)) {
        Expand-Archive -LiteralPath $AsioSdkZip -DestinationPath $sdk -Force
    }
    $header = Get-ChildItem $sdk -Recurse -Filter iasiodrv.h | Where-Object { $_.Directory.Name -eq 'common' } | Select-Object -First 1
    if (-not $header) { Stop-Build 'common\iasiodrv.h is missing in the ASIO SDK package' '' }
    $sdkRoot = $header.Directory.Parent.FullName

    # A copy of SonoBus of its own: one of its files is changed for the SDK.
    $sonobus = Join-Path $build '_sonobus'
    if (-not (Test-Path (Join-Path $sonobus 'deps\juce\CMakeLists.txt'))) {
        if (-not (Test-Path (Join-Path $sonobus '.git'))) {
            if (Invoke-Logged $git @('-c', 'core.autocrlf=false', 'init', '-q', $sonobus)) { Stop-Build 'git init' "see $log" }
        }
        $fetch = @('-C', $sonobus, '-c', 'core.autocrlf=false', '-c', 'core.longpaths=true')
        if (Invoke-Logged $git ($fetch + @('fetch', '-q', '--depth', '1', 'https://github.com/sonosaurus/sonobus.git', $sonobusCommit))) {
            Stop-Build 'SonoBus could not be downloaded' 'check the internet connection and run this again'
        }
        if (Invoke-Logged $git ($fetch + @('-c', 'advice.detachedHead=false', 'checkout', '-q', '-f', 'FETCH_HEAD'))) { Stop-Build 'SonoBus checkout' "see $log" }
    }
    if (Invoke-Logged $python @((Join-Path $root 'tools\asio\asio_compat.py'), $sonobus, $sdkRoot, $AsioSdkZip)) { Stop-Build 'the ASIO compatibility step' "see $log" }
    $options += @('-DJAE_ASIO=ON', "-DJAE_ASIO_SDK=$sdkRoot", "-DJAE_SONOBUS_SOURCE=$sonobus")
} else {
    $options += '-DJAE_ASIO=OFF'
}
if (Invoke-Logged $cmake $options) { Stop-Build 'configure' "see $log" }

# ---- build
$programs = @('p2win', 'p2pair', 'p2bridge', 'p2rec', 'jamroom_bridge_VST3')
$checks = @('control_state', 'control_client', 'v1_compat', 'core_pcm', 'device_session', 'device_timeline', 'bridge_test', 'pair_session_test')
if (Invoke-Logged $cmake (@('--build', $build, '--config', 'Release', '--parallel', '--target') + $programs)) { Stop-Build 'compile' "see $log" }

# ---- one folder with everything
$out = Join-Path $root 'out\JamRoomTest'
New-Item -ItemType Directory -Force $out | Out-Null
$from = @{
    'p2win.exe'    = Join-Path $build 'p2win_artefacts\Release\p2win.exe'
    'p2pair.exe'   = Join-Path $build 'Release\p2pair.exe'
    'p2bridge.exe' = Join-Path $build 'Release\p2bridge.exe'
    'p2rec.exe'    = Join-Path $build 'Release\p2rec.exe'
}
$built = Join-Path $build 'jamroom_bridge_artefacts\Release\VST3\JamRoom Bridge.vst3'
foreach ($p in @($from.Values) + $built) { if (-not (Test-Path -LiteralPath $p)) { Stop-Build "$p was not made" "see $log" } }
try {
    foreach ($f in $from.Keys) { Copy-Item -LiteralPath $from[$f] -Destination (Join-Path $out $f) -Force }
    # Inside the folder of the plugin: Copy-Item would otherwise nest a second one in it.
    $plugin = Join-Path $out 'JamRoom Bridge.vst3'
    New-Item -ItemType Directory -Force $plugin | Out-Null
    Copy-Item -Path (Join-Path $built '*') -Destination $plugin -Recurse -Force
} catch {
    Stop-Build "copying to out\JamRoomTest: $($_.Exception.Message)" 'close p2win, p2pair, p2bridge and the DAW, then run this again'
}

# ---- does it work here: rules of the output lock, then two programs on this computer
if (-not $NoCheck) {
    if (Invoke-Logged $cmake (@('--build', $build, '--config', 'Release', '--parallel', '--target') + $checks)) { Stop-Build 'compile of the checks' "see $log" }
    Write-Host 'Checking (about one minute, no sound) ...'
    $bad = Invoke-Logged $ctest @('--test-dir', $build, '-C', 'Release', '-R', '^(control_|core_|session_|timeline_|bridge_|pair_options)', '-LE', 'realtime', '--output-on-failure', '--no-tests=error', '--timeout', '120')
    if ($bad) {
        Write-Host ''
        Write-Host "CHECK FAILED: do not use this build. Keep $log"
        exit 1
    }
    $bad = Invoke-Logged $ctest @('--test-dir', $build, '-C', 'Release', '-R', '^engine_pair_realtime$', '--output-on-failure', '--no-tests=error', '--timeout', '120')
    if ($bad) {
        Write-Host ''
        Write-Host 'CHECK FAILED: two programs on this computer did not play together without a gap.'
        Write-Host "  Close other programs and run this again once. If it fails again, keep $log"
        exit 3
    }
}

Write-Host ''
Write-Host "READY: $out"
Write-Host "Commit $commit. Everybody who plays together needs this same commit."
Write-Host 'Next: docs\START_HERE_KO.md, step 2'
exit 0
