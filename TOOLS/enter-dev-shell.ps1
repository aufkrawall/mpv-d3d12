# Enter the validated mpv D3D12 development shell.
#
# Usage:
#   & .\TOOLS\enter-dev-shell.ps1
#   ninja -C build mpv.exe mpv.com
#
# The VS developer shell alone is not enough: Meson regeneration also needs
# LLVM (clang-cl/lld-link/llvm-rc), the local NASM, Rust's cargo, and Git's
# sed (LuaJIT) on PATH, plus OBJC=clang-cl so CMake probes do not fall back
# to MSBuild/cl.exe (which can hang during subproject reconfiguration).
# Git's sed is appended at the END of PATH: its usr\bin also ships a
# coreutils link.exe, and rustc's MSVC tool lookup uses the first link.exe
# on PATH when a vcvars environment is active - it must never shadow the
# MSVC linker (breaks every Rust build script).
$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

$repoRoot = Split-Path -Parent $PSScriptRoot

function Add-PathIfExists([string]$dir) {
    if (Test-Path -LiteralPath $dir) {
        $env:Path = $dir + ';' + $env:Path
    }
}

function Add-PathIfExists-Append([string]$dir) {
    if (Test-Path -LiteralPath $dir) {
        $env:Path = $env:Path + ';' + $dir
    }
}

function Remove-PathEntry([string]$dir) {
    $target = $dir.Trim().Trim('"').TrimEnd('\')
    $env:Path = (($env:Path -split ';') | Where-Object {
        $_.Trim().Trim('"').TrimEnd('\') -ine $target
    }) -join ';'
}

if (-not $env:VSCMD_ARG_TGT_ARCH) {
    $vsShell = 'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\Tools\Launch-VsDevShell.ps1'
    if (-not (Test-Path -LiteralPath $vsShell)) {
        $vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
        if (Test-Path -LiteralPath $vswhere) {
            $vsInstall = & $vswhere -latest -products * `
                -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
                -property installationPath
            if ($vsInstall) {
                $vsShell = Join-Path $vsInstall 'Common7\Tools\Launch-VsDevShell.ps1'
            }
        }
    }
    if (-not (Test-Path -LiteralPath $vsShell)) {
        throw "Visual Studio developer shell not found; open a VS 18 Developer PowerShell first."
    }
    & $vsShell -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
}

Add-PathIfExists 'C:\Program Files\LLVM\bin'
Add-PathIfExists (Join-Path $repoRoot '.tools\nasm\nasm-2.16.03')
Add-PathIfExists (Join-Path $env:USERPROFILE '.cargo\bin')
Remove-PathEntry 'C:\Program Files\Git\usr\bin'
Add-PathIfExists-Append 'C:\Program Files\Git\usr\bin'

$env:CC = 'clang-cl'
$env:CXX = 'clang-cl'
$env:OBJC = 'clang-cl'
$env:OBJCXX = 'clang-cl'
$env:CC_LD = 'lld-link'
$env:CXX_LD = 'lld-link'
$env:RUST_LD = 'lld-link'
$env:WINDRES = 'llvm-rc'
$env:SYSTEM_PROCESSOR = 'AMD64'
$env:PROCESSOR_ARCHITECTURE = 'AMD64'
# Meson switches to @response files above 8192 chars on Windows. NASM's
# response-file parser cannot handle Meson's quoted arguments (e.g. `"-f"
# "win64"` -> empty output format), while ninja runs commands directly, so the
# 8 KiB cmd.exe limit does not apply. Keep RSPs off the NASM path.
$env:MESON_RSP_THRESHOLD = '30000'

$required = @('clang-cl', 'lld-link', 'llvm-rc', 'nasm', 'cargo', 'sed',
              'meson', 'ninja')
$missing = @($required | Where-Object {
    -not (Get-Command $_ -ErrorAction SilentlyContinue)
})
if ($missing.Count) {
    throw "Required toolchain command(s) not on PATH: $($missing -join ', ')"
}

$link = Get-Command link.exe -ErrorAction SilentlyContinue |
    Select-Object -First 1
if (-not $link) {
    throw "MSVC linker link.exe not found on PATH; check the VS C++ tools installation."
}
if ($link.Source -like 'C:\Program Files\Git\*') {
    throw "PATH shadowing detected: link.exe resolves to Git's coreutils " +
        "tool ($($link.Source)). Git's usr\bin is appended at the end of " +
        "PATH and must not precede the MSVC toolset dirs."
}

Write-Host "mpv D3D12 development shell ready (VS $env:VSCMD_ARG_TGT_ARCH)."
