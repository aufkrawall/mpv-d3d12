#requires -Version 7
<#
.SYNOPSIS
    Local simulation of the GitHub Actions "windows-release" workflow.
.DESCRIPTION
    Replicates .github/workflows/release-on-merge.yml step by step against a
    FRESH shallow clone of a release tag, so the steps of the hand-dispatched
    fallback stay honest while it runs rarely - and a tag can be validated
    from a clean clone before it is pushed.

    Simulated steps (workflow step names in parentheses):
      1. fresh clone of the tag + core.autocrlf/eol   (Run actions/checkout)
      1b. preflight simulation (tag vs MPV_VERSION, merge tags against the
         series before -merge.) plus a static lint of the workflow file in
         the clone: publish step order, asset layout and packaging file-set
         parity with this script   (Validate release tag; the lint is local)
      2. tool provisioning equivalent to the workflow's winget/pip/rustup
         steps: NASM + ccache copied from -ToolsSource (default: this repo's
         own gitignored .tools), CI env vars set, meson/clang-cl/rust pin
         checks, build-release.py --print-env preflight
      3. python build-release.py --no-package        (Build mpv for Windows)
         inside Enter-VsDevShell + LLVM PATH prepend, exactly like the workflow
      4. meson test -C build -t 10                   (Run Windows tests)
      5. WARP acceptance with the workflow's exact flags
                                                   (Run D3D12 WARP acceptance)
         NOTE: opens real mpv windows on the desktop for a few minutes.
      6. feature verification (extra local check per AGENTS.md, not in workflow)
      7. packaging zip with the workflow's exact file set (parity with the
         workflow is enforced by the 1b lint)
                                                   (Package Windows release)

    NOT simulated (by design):
      - "Create or update GitHub release" (gh release create/upload): needs
        GH_TOKEN and publishes to GitHub. It is its own short job in the
        workflow now, fed by the release-assets artifact; the 1b lint checks
        its step order and asset layout statically instead.
      - actions/cache restore/save: ccache starts cold locally; cache content
        never changes build output, only speed.
      - the libplacebo actions/checkout step: build-release.py's
        ensure_libplacebo() clones the same repo/branch/depth/submodules
        (https://github.com/aufkrawall/libplacebo.git @ d3d12) itself.

    Known local-vs-runner deviations (accepted, output-neutral):
      - Python 3.15 local vs 3.12 on the runner (meson 1.11.2 runs on both)
      - VS Community local vs runner image edition (same MSVC toolset)
      - ninja -j defaults to the local cpu count vs 2 on the runner
      - ccache from .tools vs winget ccache on the runner

    Bring-up lessons (do not reintroduce): launch with pwsh, never powershell
    (5.1); prepend C:\Program Files\LLVM\bin before compiler pin checks; put
    BOTH the nasm and ccache dirs on PATH for all phases (CI gets them via
    winget GITHUB_PATH persistence; meson test rebuilds test targets and
    invokes bare "nasm").

.EXAMPLE
    pwsh -NoProfile -File TOOLS/simulate-ci.ps1 -Ref v0.42.0-d3d12-0.2
.EXAMPLE
    pwsh -NoProfile -File TOOLS/simulate-ci.ps1 -Ref v0.42.0-d3d12-0.2 -SkipAcceptance
#>
[CmdletBinding()]
param(
    [string]$Ref = '',
    [string]$CloneUrl = 'https://github.com/aufkrawall/mpv-d3d12.git',
    [string]$SimRoot = (Join-Path $env:TEMP 'mpv-ci-sim'),
    [string]$ToolsSource = (Join-Path (Split-Path -Parent $PSScriptRoot) '.tools'),
    [switch]$ReuseRepo,
    [switch]$SkipAcceptance,
    # Tests that CI never runs (program not found on the runner) can still run
    # locally and fail for local reasons; they are allowlisted so a local pass
    # still predicts a remote pass. fontconfig:pytest: a stale pytest.EXE sits
    # in the local Python314 user-scripts dir (no Python 3.14 interpreter
    # installed), so meson registers the test locally; CI runners have no
    # pytest at all (build log: "Program pytest found: NO") and skip it.
    # Reference remote run 50300408452: Ok 392 / Fail 0.
    [string[]]$KnownLocalOnlyTests = @('fontconfig:pytest')
)

$ErrorActionPreference = 'Continue'   # native stderr must not terminate; we check $LASTEXITCODE
Set-StrictMode -Version Latest

if (-not $Ref) {
    throw "usage: pwsh -NoProfile -File TOOLS/simulate-ci.ps1 -Ref <tag> [-SimRoot <dir>] [-ToolsSource <dir>] [-ReuseRepo] [-SkipAcceptance]"
}
if (-not (Test-Path (Join-Path $ToolsSource 'nasm'))) {
    throw "NASM not found under -ToolsSource '$ToolsSource'. Run a local build first (it provisions .tools), or pass -ToolsSource pointing at a checkout's .tools."
}

$Repo = Join-Path $SimRoot 'repo'
$LogDir = Join-Path $SimRoot 'logs'
$ReleaseRoot = Join-Path $SimRoot 'release'
$FFmpegRev = '7cb50518315d038e0f8c585f9ea11195cbea7553'   # workflow MPV_FFMPEG_REVISION
$StartTime = Get-Date

function Write-Step([string]$Name) {
    Write-Host ""
    Write-Host "=== SIM STEP: $Name ===" -ForegroundColor Cyan
}
function Write-Ok([string]$Msg) { Write-Host "  OK: $Msg" -ForegroundColor Green }
function Write-Warn([string]$Msg) { Write-Host "  WARN: $Msg" -ForegroundColor Yellow }

# Path of this script: the lint below checks this file's own packaging section
# against the workflow's, so the two cannot drift apart while the simulator
# still claims to replicate the workflow exactly.
$SimScriptPath = $PSCommandPath

function Assert-WorkflowLint {
    param([string]$WorkflowPath, [string]$SimPath)
    $workflow = Get-Content $WorkflowPath -Raw
    $sim = Get-Content $SimPath -Raw

    # Publish job: the checkout must run BEFORE download-artifact, because
    # actions/checkout removes an existing workspace's contents when .git is
    # absent and would delete the downloaded dist/ assets.
    $parts = $workflow -split '(?m)^  publish:'
    if ($parts.Count -lt 2) { throw "lint: no publish job found in $WorkflowPath" }
    $publish = $parts[-1]
    $checkoutAt = $publish.IndexOf('actions/checkout@')
    $downloadAt = $publish.IndexOf('actions/download-artifact@')
    if ($checkoutAt -lt 0 -or $downloadAt -lt 0) {
        throw "lint: publish job must contain a checkout and a download-artifact step"
    }
    if ($checkoutAt -gt $downloadAt) {
        throw "lint: publish checkout runs after download-artifact; checkout removes workspace contents when .git is absent and would delete the downloaded dist/ assets"
    }
    if ($publish -notmatch 'name:\s*release-assets') {
        throw "lint: publish job must download the release-assets artifact"
    }
    if ($publish -notmatch '(?m)^\s*path:\s*dist\s*$') {
        throw "lint: publish job must download into dist (TOOLS/publish-release.sh default ASSETS_DIR)"
    }

    # Packaging file-set parity: every file both packagers ship must be
    # referenced in the actual packaging code of BOTH files. The checks are
    # scoped to the packaging sections, not the whole files, so comments or
    # this lint's own marker list cannot satisfy them.
    $wparts = $workflow -split '(?m)^      - name: Package Windows release'
    if ($wparts.Count -lt 2) { throw "lint: workflow has no Package Windows release step" }
    $wrest = $wparts[-1]
    $wend = $wrest.IndexOf('      - name:')
    if ($wend -gt 0) { $wrest = $wrest.Substring(0, $wend) }
    $sparts = $sim -split 'Write-Step "Package Windows release \(workflow file set\)"'
    if ($sparts.Count -lt 2) { throw "lint: simulator has no packaging step" }
    $srest = $sparts[-1]
    $send = $srest.IndexOf('# ------')
    if ($send -gt 0) { $srest = $srest.Substring(0, $send) }

    # Command-shaped markers: a removed copy line fails the lint even when a
    # comment or a Test-Path still mentions the file, and the quoted
    # destination markers only match the actual copy commands.
    $markers = @(
        'Copy-Item build/mpv.exe, build/mpv.com',
        'mpv-*.bat',
        'Copy-Item etc/mpv-d3d12.conf',
        'Copy-Item etc/input-d3d12.conf',
        "mpv\mpv.conf'",
        "mpv\input.conf'",
        'LICENSE.GPL,',
        'LICENSE.GPL3',
        'LICENSE.LGPL',
        'THIRD-PARTY-NOTICES.md',
        'Copy-Item build/build-inputs.txt'
    )
    foreach ($marker in $markers) {
        if (-not $wrest.Contains($marker)) { throw "lint: workflow packaging does not reference $marker" }
        if (-not $srest.Contains($marker)) { throw "lint: simulator packaging does not reference $marker" }
    }
    # The release links the Vulkan loader statically; neither packager may
    # copy a Vulkan DLL. The pattern is regex-escaped so this lint's own
    # source does not match itself.
    foreach ($text in @($workflow, $sim)) {
        if ($text -match 'vulkan-\*\.dll') {
            throw "lint: Vulkan DLL copy drifted back; the release ships no Vulkan DLL (static loader)"
        }
    }
    Write-Ok "workflow lint: publish step order, asset layout, packaging parity"
}

function Invoke-Step {
    param([string]$Name, [string]$LogFile, [scriptblock]$Body)
    Write-Step $Name
    $logPath = Join-Path $LogDir $LogFile
    & $Body *>&1 | Tee-Object -FilePath $logPath
    $code = $LASTEXITCODE
    if ($code -ne 0) {
        Write-Host "STEP FAILED: $Name (exit $code) - log: $logPath" -ForegroundColor Red
        throw "step '$Name' failed with exit code $code (see $logPath)"
    }
    Write-Ok $Name
}

try {
    New-Item -ItemType Directory -Force -Path $LogDir, $SimRoot | Out-Null
    Write-Host "CI simulation start: $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')"
    Write-Host "ref=$Ref  simRoot=$SimRoot  toolsSource=$ToolsSource"
    Write-Host "replicating workflow .github/workflows/release-on-merge.yml"

    # ---------------------------------------------------------------
    # Step 1: fresh clone of the tag (workflow: Run actions/checkout@v7)
    # ---------------------------------------------------------------
    Write-Step "fresh clone of $Ref (checkout)"
    if (Test-Path $Repo) {
        if ($ReuseRepo) {
            Write-Warn "reusing existing $Repo (-ReuseRepo)"
        } else {
            & cmd /c "rmdir /s /q `"$Repo`"" 2>&1 | Out-Null
            if (Test-Path $Repo) { throw "could not remove old $Repo" }
        }
    }
    if (-not (Test-Path $Repo)) {
        & git clone --depth 1 --branch $Ref $CloneUrl $Repo 2>&1 | Tee-Object -FilePath (Join-Path $LogDir 'clone.log')
        if ($LASTEXITCODE -ne 0) { throw "git clone failed" }
    }
    Push-Location $Repo
    try {
        # workflow step: Disable autocrlf (runner-local git config). Local
        # equivalent: repo-local config instead of --global.
        & git config core.autocrlf false
        & git config core.eol lf
        $head = (& git rev-parse HEAD).Trim()
        Write-Host "sim repo HEAD: $head"
        Write-Ok "clone + git config"

        # -----------------------------------------------------------
        # Step 1b: preflight simulation + workflow lint (workflow:
        # "Validate release tag"; the lint itself is a local extra)
        # -----------------------------------------------------------
        Write-Step "preflight: tag vs MPV_VERSION + workflow lint"
        $workflowPath = Join-Path $Repo '.github\workflows\release-on-merge.yml'
        if (-not (Test-Path $workflowPath)) { throw "workflow file missing in clone: $workflowPath" }
        Assert-WorkflowLint -WorkflowPath $workflowPath -SimPath $SimScriptPath
        $mpvVersion = (Get-Content (Join-Path $Repo 'MPV_VERSION') -Raw).Trim()
        if ($Ref -notmatch '^v[0-9A-Za-z][0-9A-Za-z._-]*$') { throw "invalid release tag: $Ref" }
        # Merge tags carry a -merge.<date>.<sha> suffix on top of the series
        # they were built from; stable tags are the version itself. Same
        # comparison as the workflow's preflight job.
        $expected = ($Ref.Substring(1) -split '-merge\.')[0]
        if ($mpvVersion -ne $expected) {
            throw "MPV_VERSION is '$mpvVersion' but tag '$Ref' implies '$expected'"
        }
        Write-Ok "tag $Ref publishes version $mpvVersion"

        # -----------------------------------------------------------
        # Step 2: tool provisioning + CI env (workflow: Install dependencies)
        # -----------------------------------------------------------
        Write-Step "tool provisioning + CI env (Install dependencies)"
        $toolsDir = Join-Path $Repo '.tools'
        New-Item -ItemType Directory -Force -Path $toolsDir | Out-Null
        # workflow installs NASM.NASM + Ccache.Ccache via winget; locally they
        # live in the source checkout's gitignored .tools - copy them across.
        # The destination has to exist: otherwise Copy-Item renames the only
        # match of the wildcard (nasm-2.16.03) to it, which drops one level.
        $nasmDir = Join-Path $toolsDir 'nasm'
        New-Item -ItemType Directory -Force -Path $nasmDir | Out-Null
        Copy-Item -Recurse -Force ((Join-Path $ToolsSource 'nasm') + '\*') $nasmDir
        # CI has nasm on PATH for ALL steps via winget (GITHUB_PATH persists
        # across steps); replicate that here so meson test / acceptance find it.
        $env:PATH = (Join-Path $toolsDir 'nasm\nasm-2.16.03') + ';' + $env:PATH
        $ccacheParent = Join-Path $ToolsSource 'ccache'
        if (Test-Path $ccacheParent) {
            $ccacheDir = Join-Path $toolsDir 'ccache'
            New-Item -ItemType Directory -Force -Path $ccacheDir | Out-Null
            Copy-Item -Recurse -Force ($ccacheParent + '\*') $ccacheDir
            $ccacheExe = Get-ChildItem $ccacheDir -Recurse -Filter 'ccache.exe' | Select-Object -First 1
            if ($ccacheExe) {
                $env:PATH = $ccacheExe.DirectoryName + ';' + $env:PATH
                Write-Host "ccache: $(& $ccacheExe.FullName --version 2>&1 | Select-Object -First 1)"
            }
        }
        Write-Host "nasm: $(& (Join-Path $toolsDir 'nasm\nasm-2.16.03\nasm.exe') -v 2>&1 | Select-Object -First 1)"

        # workflow `env:` block (CC/CXX are plain clang-cl there too;
        # build-release.py prepends the absolute ccache path itself)
        $env:CC = 'clang-cl'; $env:CXX = 'clang-cl'
        $env:CC_LD = 'lld-link'; $env:CXX_LD = 'lld-link'; $env:RUST_LD = 'lld-link'
        $env:WINDRES = 'llvm-rc'
        $env:CCACHE_BASEDIR = $Repo
        $env:CCACHE_DIR = Join-Path $Repo '.ccache'
        $env:CCACHE_MAXSIZE = '1G'
        $env:MPV_FFMPEG_REVISION = $FFmpegRev
        $env:GH_REPO = 'aufkrawall/mpv-d3d12'
        # CI gets clang-cl on PATH via the winget LLVM link; locally prepend the
        # same install dir the workflow prepends after Enter-VsDevShell.
        $env:PATH = 'C:\Program Files\LLVM\bin;' + $env:PATH

        # pin checks (workflow pins: meson==1.11.2, LLVM 22.1.8, nightly-2026-08-03)
        $mesonVersion = (& meson --version 2>&1 | Select-Object -First 1).ToString().Trim()
        if ($mesonVersion -ne '1.11.2') { throw "meson $mesonVersion != CI pin 1.11.2" }
        Write-Ok "meson $mesonVersion (CI pin)"
        $clangLine = (& clang-cl --version 2>&1 | Select-Object -First 1).ToString()
        if ($clangLine -notmatch '22\.1\.8') { throw "clang-cl mismatch: $clangLine" }
        Write-Ok "clang-cl 22.1.8 (CI pin)"
        if ((& rustup toolchain list 2>&1 | Out-String) -notmatch 'nightly-2026-08-03') {
            throw 'rust toolchain nightly-2026-08-03 missing (CI pin)'
        }
        Write-Ok "rust nightly-2026-08-03 (CI pin)"

        # preflight: the script's own toolchain detection must succeed here
        & python build-release.py --print-env 2>&1 | Tee-Object -FilePath (Join-Path $LogDir 'print-env.log') | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "build-release.py --print-env preflight failed" }
        Write-Ok "build-release.py --print-env preflight"

        # -----------------------------------------------------------
        # Step 3: build (workflow: Build mpv for Windows)
        # -----------------------------------------------------------
        Write-Step "build: python build-release.py --no-package (Build mpv for Windows)"
        # workflow PATH filter (runner CMake/Strawberry must not leak in)
        $env:PATH = ($env:PATH -split ';' | Where-Object { $_ -ne 'C:\Program Files\CMake\bin' -and $_ -ne 'C:\Strawberry\c\bin' }) -join ';'
        $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
        $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if (-not $vsPath) { throw "Could not find a Visual Studio installation" }
        $env:VS = $vsPath
        Import-Module "$vsPath\Common7\Tools\Microsoft.VisualStudio.DevShell.dll"
        Enter-VsDevShell -VsInstallPath $vsPath -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64 -winsdk=10.0.26100.0'
        $env:PATH = 'C:\Program Files\LLVM\bin;' + $env:PATH
        Write-Host "dev shell entered (VS $vsPath, SDK 10.0.26100.0, LLVM prepended) - build starts, this takes a while"
        & python build-release.py --no-package 2>&1 | Tee-Object -FilePath (Join-Path $LogDir 'build.log')
        if ($LASTEXITCODE -ne 0) { throw "build failed (see logs\build.log)" }
        Write-Ok "build"

        # -----------------------------------------------------------
        # Step 4: tests (workflow: Run Windows tests)
        # -----------------------------------------------------------
        Write-Step "Run Windows tests: meson test -C build -t 10"
        $testLog = Join-Path $LogDir 'tests.log'
        & meson test -C build -t 10 2>&1 | Tee-Object -FilePath $testLog
        $testExit = $LASTEXITCODE
        Get-Content $testLog | Select-String -Pattern '^(Ok|Fail|Skipped|Timeout):\s+\d+' | ForEach-Object { Write-Host "  $($_.Line.Trim())" }
        # Tests CI never runs (program not found on the runner) can still run
        # locally and fail for local reasons; they are allowlisted here so a
        # local pass still predicts a remote pass. Anything else fails hard.
        $failing = @(Get-Content $testLog | Select-String -Pattern '^\s*\d+/\d+\s+(\S+)\s+(FAIL|ERROR|TIMEOUT)' | ForEach-Object { $_.Matches[0].Groups[1].Value })
        $unexpected = @($failing | Where-Object { $KnownLocalOnlyTests -notcontains $_ })
        if ($unexpected.Count -gt 0) { throw "unexpected test failures: $($unexpected -join ', ') (see $testLog)" }
        if ($failing.Count -gt 0) { Write-Warn "known local-only deviations (CI skips these - program not found on runner): $($failing -join ', ')" }
        if ($testExit -ne 0 -and $failing.Count -eq 0) { throw "meson test exited $testExit with no parsed failures (see $testLog)" }
        Write-Ok "tests"

        # -----------------------------------------------------------
        # Step 5: WARP acceptance (workflow: Run D3D12 WARP acceptance)
        # -----------------------------------------------------------
        if ($SkipAcceptance) {
            Write-Warn "acceptance skipped (-SkipAcceptance)"
        } else {
            Write-Step "Run D3D12 WARP acceptance (workflow flags)"
            Write-Warn "mpv test windows will open on the desktop for a few minutes - expected, same cases as CI"
            Invoke-Step 'WARP acceptance' 'acceptance.log' {
                $script = (Resolve-Path ./TOOLS/d3d12-acceptance.py).Path
                $mpv = (Resolve-Path ./build/mpv.com).Path
                $output = Join-Path (Resolve-Path ./build).Path 'd3d12-acceptance.json'
                & meson devenv -C build python $script --mpv $mpv --mode warp --extended --timeout 900 --skip-cases display-fps-override-mismatch --output $output
            }
            $acc = Get-Content (Join-Path $Repo 'build\d3d12-acceptance.json') -Raw | ConvertFrom-Json
            if (-not $acc.passed) { throw "acceptance report says passed=false" }
            Write-Ok "acceptance report passed=$($acc.passed), cases=$($acc.functional_cases.Count)"
        }

        # -----------------------------------------------------------
        # Step 6: feature verification (extra local check per AGENTS.md)
        # -----------------------------------------------------------
        Write-Step "feature verification (extra local check, not in workflow)"
        $ctx = (& ./build/mpv.com --no-config --gpu-context=help 2>&1 | Out-String)
        if ($ctx -notmatch 'd3d12') { throw "gpu-context=help does not list d3d12" }
        $api = (& ./build/mpv.com --no-config --gpu-api=help 2>&1 | Out-String)
        if ($api -notmatch 'd3d12') { throw "gpu-api=help does not list d3d12" }
        $hwdec = (& ./build/mpv.com --no-config --hwdec=help 2>&1 | Out-String)
        if ($hwdec -notmatch 'd3d12va') { throw "hwdec=help does not list d3d12va" }
        $cfg = Get-Content ./build/config.h -Raw
        if ($cfg -notmatch '#define HAVE_D3D12 1') { throw "config.h missing HAVE_D3D12 1" }
        if ($cfg -notmatch '#define HAVE_D3D12VA 1') { throw "config.h missing HAVE_D3D12VA 1" }
        Write-Ok "gpu-context/gpu-api list d3d12, hwdec lists d3d12va, config.h defines HAVE_D3D12+HAVE_D3D12VA"

        # -----------------------------------------------------------
        # Step 7: packaging (workflow: Package Windows release)
        # -----------------------------------------------------------
        Write-Step "Package Windows release (workflow file set)"
        $version = (Get-Content MPV_VERSION -Raw).Trim()
        $shortSha = (& git rev-parse HEAD).Trim().Substring(0, 12)
        $tag = $Ref
        if ($tag -notmatch '^v[0-9A-Za-z][0-9A-Za-z._-]*$') { throw "invalid release tag: $tag" }
        if (Test-Path $ReleaseRoot) { & cmd /c "rmdir /s /q `"$ReleaseRoot`"" 2>&1 | Out-Null }
        $assetRoot = Join-Path $ReleaseRoot 'mpv-windows-x86_64'
        New-Item -ItemType Directory -Force -Path $assetRoot | Out-Null
        Copy-Item build/mpv.exe, build/mpv.com -Destination $assetRoot
        Get-ChildItem build -Filter 'mpv-*.bat' -ErrorAction SilentlyContinue | Copy-Item -Destination $assetRoot
        # No Vulkan DLL copy: the release links the loader statically, so no
        # DLL is produced or shipped - same file set as the workflow and
        # build-release.py's local packaging (parity enforced by the 1b lint).
        New-Item -ItemType Directory -Force -Path (Join-Path $assetRoot 'mpv') | Out-Null
        Copy-Item etc/mpv-d3d12.conf -Destination (Join-Path $assetRoot 'mpv\mpv.conf')
        Copy-Item etc/input-d3d12.conf -Destination (Join-Path $assetRoot 'mpv\input.conf')
        Copy-Item LICENSE.GPL, LICENSE.GPL3, LICENSE.LGPL, THIRD-PARTY-NOTICES.md -Destination $assetRoot
        # Revision record written by build-release.py, as in the workflow.
        if (Test-Path build/build-inputs.txt) {
            Copy-Item build/build-inputs.txt -Destination $assetRoot
        } else {
            Write-Warn "no build-inputs.txt to package (the build did not record one)"
        }
        $archive = Join-Path $ReleaseRoot 'mpv-windows-x86_64.zip'
        Compress-Archive -Path (Join-Path $assetRoot '*') -DestinationPath $archive -Force
        if (Test-Path build/d3d12-acceptance.json) {
            Copy-Item build/d3d12-acceptance.json (Join-Path $ReleaseRoot 'd3d12-acceptance.json')
        } else {
            Write-Warn "no acceptance report to package (acceptance was skipped)"
        }
        Write-Host "version=$version sha=$shortSha tag=$tag"
        Write-Host "release assets:"
        Get-ChildItem $ReleaseRoot -Recurse -File | ForEach-Object {
            Write-Host ("  {0}  ({1:N0} bytes)" -f $_.FullName.Substring($ReleaseRoot.Length + 1), $_.Length)
        }
        Write-Warn "SKIPPED: 'Create or update GitHub release' (gh release create/upload) - local sim"
        Write-Ok "packaging"

        # -----------------------------------------------------------
        Write-Host ""
        Write-Host "==================================================" -ForegroundColor Green
        Write-Host "SIM RESULT: PASS  (all workflow steps simulated green)" -ForegroundColor Green
        Write-Host "duration: $((Get-Date) - $StartTime)" -ForegroundColor Green
        Write-Host "logs: $LogDir   release: $ReleaseRoot" -ForegroundColor Green
        Write-Host "==================================================" -ForegroundColor Green
        Pop-Location
        exit 0
    } finally {
        if ((Get-Location).Path -eq $Repo) { Pop-Location }
    }
} catch {
    Write-Host ""
    Write-Host "==================================================" -ForegroundColor Red
    Write-Host "SIM RESULT: FAIL" -ForegroundColor Red
    Write-Host $_.Exception.Message -ForegroundColor Red
    Write-Host "duration: $((Get-Date) - $StartTime)" -ForegroundColor Red
    Write-Host "logs: $LogDir" -ForegroundColor Red
    Write-Host "==================================================" -ForegroundColor Red
    exit 1
}
