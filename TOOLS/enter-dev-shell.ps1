# Enter the validated mpv D3D12 development shell.
#
# Usage:
#   & .\TOOLS\enter-dev-shell.ps1
#   ninja -C build mpv.exe mpv.com
#   meson test -C build -t 30
#
# The VS developer shell alone is not enough: Meson regeneration also needs
# LLVM (clang-cl/lld-link/llvm-rc), the local NASM, Rust's cargo, and Git's
# sed (LuaJIT) on PATH, plus OBJC=clang-cl so CMake probes do not fall back
# to MSBuild/cl.exe (which can hang during subproject reconfiguration). Even a
# plain `ninja -C build` needs it: Meson recorded the compiler and librarian as
# bare names (`clang-cl`, `lib`), so without them on PATH the resource-compile
# and static-link steps die with "The system cannot find the file specified".
#
# The environment is imported from `build-release.py --print-env` - the same
# code the release build runs in - rather than assembled here a second time.
# `TOOLS/dev-shell.ps1` is the non-interactive counterpart (runs one command);
# this script sets the current session up and validates it.
$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

& (Join-Path $PSScriptRoot 'dev-shell.ps1')

# The environment is only useful if the tools it points at are really there,
# and each missing one fails much later in a misleading place.
$required = @('clang-cl', 'lld-link', 'llvm-rc', 'nasm', 'cargo', 'sed',
              'meson', 'ninja', 'lib')
$missing = @($required | Where-Object {
    -not (Get-Command $_ -ErrorAction SilentlyContinue)
})
if ($missing.Count) {
    throw "Required toolchain command(s) not on PATH: $($missing -join ', ')"
}

# Git's usr\bin provides sed for LuaJIT but also ships a coreutils link.exe.
# rustc's MSVC tool lookup takes the first link.exe on PATH while a vcvars
# environment is active, so it must never shadow the MSVC linker (that breaks
# every Rust build script). build-release.py appends Git's usr\bin after the
# MSVC directories; verify the result rather than trusting it.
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
