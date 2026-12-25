# Run a command in the toolchain environment `build-release.py` constructs.
#
#   pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "ninja -C build mpv.exe mpv.com"
#   pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "meson test -C build -t 30"
#
# or, from an interactive shell, without the quoting round trip:
#
#   .\TOOLS\dev-shell.ps1 ninja -C build mpv.exe mpv.com
#   . .\TOOLS\dev-shell.ps1        # set the session up, then run what you like
#
# Why this exists: an incomplete PATH does not fail in an obvious place. Meson
# regeneration dies deep inside a CMake subproject ("CMAKE_ASM_NASM_COMPILER
# nasm is not a full path and was not found in the PATH", from aom), which
# reads like a CMake or Meson problem and was recorded in the project notes for
# a while as "Meson regeneration hangs on this machine". It does not hang. It
# is missing NASM, and the rest of the project tool PATH, on the shell. A bare
# `ninja -C build` fails just as opaquely: Meson recorded the compiler and the
# librarian as bare names (`clang-cl`, `lib`), so the resource-compile and
# static-link steps report "The system cannot find the file specified".
#
# The environment comes from `build-release.py --print-env`, i.e. from the same
# code the release build runs in. This script deliberately detects nothing
# itself: a second copy of the toolchain detection is how the development loop
# and the release build drift apart.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$repo = Split-Path -Parent $PSScriptRoot
$builder = Join-Path $repo 'build-release.py'
if (-not (Test-Path -LiteralPath $builder)) {
    throw "build-release.py not found next to TOOLS/ (looked in $repo)"
}

# `python` first (what the rest of the project tooling uses), the launcher as
# a fallback for installs that only register `py`.
if (Get-Command python -ErrorAction SilentlyContinue) {
    $pythonExe = 'python'
    $pythonArgs = @($builder, '--print-env')
} elseif (Get-Command py -ErrorAction SilentlyContinue) {
    $pythonExe = 'py'
    $pythonArgs = @('-3', $builder, '--print-env')
} else {
    throw 'No Python interpreter found (need "python" or "py" on PATH).'
}

# --print-env writes KEY=VALUE to stdout and its progress log to stderr, so
# stdout can be imported verbatim. stderr is left alone: a missing toolchain
# component reports itself there with an actionable message.
$dump = & $pythonExe @pythonArgs
if ($LASTEXITCODE -ne 0) {
    throw "build-release.py --print-env failed with exit code $LASTEXITCODE"
}

$imported = 0
foreach ($line in $dump) {
    # Values contain '=' themselves (the VSCMD_* ones do), so split on the
    # first separator only.
    $split = $line.IndexOf('=')
    if ($split -lt 1) { continue }
    Set-Item -LiteralPath "Env:$($line.Substring(0, $split))" `
        -Value $line.Substring($split + 1)
    $imported++
}
if ($imported -eq 0) {
    throw 'build-release.py --print-env produced no environment variables'
}

if ($args.Count -eq 0) {
    # Dot-sourced, or run for its side effect: the environment is the point.
    Write-Host "mpv D3D12 toolchain environment ready ($imported variables)."
    return
}

Set-Location $repo
# Not $args[1..($args.Count - 1)]: that is 1..0 for a single argument, which
# counts down instead of being empty.
$rest = @($args | Select-Object -Skip 1)
if ($args[0] -eq '--') {
    # Documented form: one quoted command line, run through cmd.exe.
    $cmdline = ($rest -join ' ')
    if (-not $cmdline) { throw 'usage: dev-shell.ps1 -- <command line>' }
    & cmd.exe /d /s /c $cmdline
} else {
    # Direct form: argv passed through untouched, no quoting round trip.
    & $args[0] @rest
}
# `pwsh -File` returns 0 without this, even if the command has failed. Dot-sourced,
# `exit` would end the whole session, but $LASTEXITCODE is global there anyway.
if ($MyInvocation.InvocationName -ne '.') { exit $LASTEXITCODE }
