# Run a command in the toolchain environment `build-release.py` constructs.
#
#   pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "ninja -C build mpv.exe mpv.com"
#   pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "meson test -C build -t 2"
#
# Why this exists: an incomplete PATH does not fail in an obvious place. Meson
# regeneration dies deep inside a CMake subproject ("CMAKE_ASM_NASM_COMPILER
# nasm is not a full path and was not found in the PATH", from aom), which
# reads like a CMake or Meson problem and was recorded in the project notes for
# a while as "Meson regeneration hangs on this machine". It does not hang. It
# is missing NASM, and the rest of the project tool PATH, on the shell.
$ErrorActionPreference = 'Stop'

$repo = Split-Path -Parent $PSScriptRoot
$vs = 'C:\Program Files\Microsoft Visual Studio\18\Community'
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvarsall.bat'
$sdk = '10.0.26100.0'

$rest = $args
if ($rest.Count -gt 0 -and $rest[0] -eq '--') { $rest = $rest[1..($rest.Count - 1)] }
$cmdline = ($rest -join ' ')
if (-not $cmdline) { throw 'usage: dev-shell.ps1 -- <command line>' }
if (-not (Test-Path $vcvars)) { throw "vcvarsall.bat not found at $vcvars" }

# Import vcvars. It emits PATH under a case variant; keeping both a "Path" and
# a "PATH" key makes the child's effective PATH ambiguous, so collapse them.
$envDump = & cmd.exe /d /s /c "`"$vcvars`" x64 $sdk >nul && set"
$vcPath = ''
foreach ($line in $envDump) {
    if ($line -match '^([^=]+)=(.*)$') {
        $k = $matches[1]; $v = $matches[2]
        if ($k -ieq 'PATH') { $vcPath = $v; continue }
        if ($k -in @('_', 'PROMPT')) { continue }
        Set-Item -Path "Env:$k" -Value $v -ErrorAction SilentlyContinue
    }
}
$env:PATH = ($vcPath, $env:PATH | Where-Object { $_ }) -join ';'

$tools = Join-Path $repo '.tools'
$prepend = @(
    $tools                                   # python3.exe shim
    Join-Path $tools 'rustup-cargo'          # real cargo.exe (not the symlink)
    Join-Path $tools 'nasm\nasm-2.16.03'     # FFmpeg/dav1d/aom assembly
    'C:\Program Files\LLVM\bin'
    Join-Path $env:USERPROFILE '.cargo\bin'
) | Where-Object { Test-Path $_ }
$env:PATH = (($prepend + $env:PATH) -join ';')

# Git's usr\bin provides sh (LuaJIT, and the libxml2 shell tests) but also
# ships a coreutils link.exe. rustc takes the first link.exe on PATH while a
# vcvars environment is active, so it must come last, never first.
$gitUsr = 'C:\Program Files\Git\usr\bin'
if (Test-Path $gitUsr) {
    $gitUsrNormalized = $gitUsr.TrimEnd('\')
    $env:PATH = (($env:PATH -split ';') | Where-Object {
        $_.Trim().Trim('"').TrimEnd('\') -ine $gitUsrNormalized
    }) -join ';'
}
if (Test-Path $gitUsr) { $env:PATH = ($env:PATH, $gitUsr) -join ';' }

$env:CC = 'clang-cl'; $env:CXX = 'clang-cl'
$env:OBJC = 'clang-cl'; $env:OBJCXX = 'clang-cl'
$env:CC_LD = 'lld-link'; $env:CXX_LD = 'lld-link'; $env:RUST_LD = 'lld-link'
$env:WINDRES = 'llvm-rc'
if (-not $env:SYSTEM_PROCESSOR) { $env:SYSTEM_PROCESSOR = 'AMD64' }
if (-not $env:PROCESSOR_ARCHITECTURE) { $env:PROCESSOR_ARCHITECTURE = 'AMD64' }
# NASM's response-file parser cannot read Meson's GCC-style quoted arguments,
# so keep Meson under its @rsp threshold. ninja runs commands directly, so the
# cmd.exe length limit does not apply.
if (-not $env:MESON_RSP_THRESHOLD) { $env:MESON_RSP_THRESHOLD = '30000' }

foreach ($t in @('clang-cl.exe', 'lld-link.exe', 'nasm.exe', 'cargo.exe')) {
    if (-not (Get-Command $t -ErrorAction SilentlyContinue)) {
        throw "$t is not on PATH - the build will fail in a misleading place"
    }
}
$link = (Get-Command link.exe -ErrorAction SilentlyContinue).Source
if ($link -and $link -like '*\usr\bin\*') {
    throw "Git's coreutils link.exe shadows the MSVC linker: $link"
}

Set-Location $repo
& cmd.exe /d /s /c $cmdline
exit $LASTEXITCODE
