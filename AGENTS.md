<!--
SPDX-License-Identifier: MIT
Copyright (c) 2026 aufkrawall
-->

# Agent Instructions

## Critical workflow

- Windows-first project: prefer PowerShell 7, Windows-native paths, and the installed project tools (Visual Studio 18 Developer Shell, LLVM clang-cl, Meson, Ninja, NASM, Rust nightly) unless there is a clear reason not to!
- **Shell discipline:** identify the execution shell once per session and use its syntax, quoting, and path format consistently. Do not pass large or multi-line content through the shell command line (harnesses may silently truncate long commands or strip backslashes) - write files and multi-line scripts with the file-write/edit tools, then run them with a short command; prefer the edit tool over `sed -i` or inline regex for backslash- or quote-heavy text, and verify the resulting file content.
- **Build commands need the project toolchain shell.** A bare `ninja -C build ...` from an arbitrary shell fails without naming the cause (Meson recorded `clang-cl` and `lib` as bare names, so the resource-compile and static-link steps report "The system cannot find the file specified"; Meson regeneration instead dies inside a CMake subproject with `CMAKE_ASM_NASM_COMPILER nasm is not a full path`). Enter it once per session with `& .\TOOLS\enter-dev-shell.ps1`, or wrap a single command with `.\TOOLS\dev-shell.ps1 ninja -C build mpv.exe mpv.com` (the documented `pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "<command line>"` form also works). Both import `python build-release.py --print-env`, so there is one definition of the toolchain environment; never re-detect it by hand or prepend PATH entries ad hoc. Every `ninja`, `meson test`, and acceptance command below assumes that shell.
- **Default development loop:** after editing mpv or libplacebo sources, rebuild incrementally with `ninja -C build mpv.exe mpv.com` (Meson reuses cached objects) and smoke-test the shipped configuration with `build/mpv.com --no-config --include=etc/mpv-d3d12.conf <test-clip>` (the window opens on the working desktop with forced foreground/focus; `--include` files load even under `--no-config`, verified empirically). The compiled-in defaults match vanilla mpv master, so a plain `--no-config` run validates vanilla behavior (`build/mpv.com --no-config --list-options` shows them headlessly). `etc/mpv-d3d12.conf` is the single source of truth for the shipped configuration (release archives include it as `mpv\mpv.conf`, which vanilla mpv on Windows loads as the lowest-priority global config layer below the user config) and is injected into every automatic acceptance case; the harness validates the file against one manifest (`shipped_default_errors`) AND the compiled-in defaults against the vanilla sentinel manifest (`vanilla_default_errors`), so drift fails the gate. Stay in this loop while writing code: getting to a testable result fast matters more than any intermediate gate. Do not re-run the full Meson setup after every small edit.
- **No automated tests after a build. The agent must not spawn mpv-based video/acceptance runs on its own** (no `TOOLS/d3d12-acceptance.py` runs, no timed benchmark profiles, no automated mpv smoke matrices). Playback validation is done by the user manually, or by an acceptance run the user explicitly requests in that instruction. Headless unit tests (`meson test -C build -t 30`) are also not run automatically after a build; run them only when the user asks or when a change explicitly calls for it and say so. The full release pipeline (`python build-release.py --release`) stays an explicitly requested release action, not a post-edit gate.
- **Manual acceptance rule (user-run benchmarks and requested acceptance runs):** after warmup, 0 output drops, 0 vo-delayed, and 0 mistimed frames at sync-interval 1 with audio and the stats overlay active, and GPU P95 below 80 % of the frame budget. The vsync-sensitive cases require a fixed-rate display: never run acceptance while a fullscreen game or VRR application is active on the test monitor (the variable refresh stream prevents the estimator from locking - that is a display-state constraint, not a regression).
- **Manual benchmark invocations (user-run, never automatic):** `TOOLS/d3d12-acceptance.py --mpv build/mpv.com --mode full --extended --input av1=<test video> --benchmark-seconds 60 --warmup-seconds 5 --output build/d3d12-acceptance.json` (timed baseline/quality/startup profiles) or `--benchmark-only`. Hardware functional acceptance on explicit request: `--mode full --extended --no-benchmarks --input av1=<test video>`.
- The CRT runtime must stay uniform: `-Db_vscrt=mt` and `CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded` in every CMake subproject shim. Mixing `/MD` and `/MT` aborts at the final `lld-link` step with a `failifmismatch RuntimeLibrary` error. Meson must be >= 1.11 (1.10 rejects the CMake-converted libjxl files). `OBJC=clang-cl` and `SYSTEM_PROCESSOR=AMD64` are required so the Meson CMake probes and Vulkan-Loader configure correctly.
- If a build fails after it has started, fix the cause and resume with `ninja -C build mpv.exe mpv.com` (or `python build-release.py --skip-setup`). Meson setup is idempotent. Use `meson setup --wipe build` only when a clean slate is really needed; never hand-delete the build directory.
- Always git commit after code changes! Commit only validated, task-owned paths with plain git commands (`git status`, `git add -- <paths>`, `git commit -m "<message>"`). Use `git add -A` only after verifying every worktree change is task-owned and safe to commit. Do not push to cloud unless explicitly requested; generally commit locally only!
- When committing, use a concise title plus a short bullet-point body for non-trivial changes stating what changed and why.
- Split up non-trivial tasks into a series of small, self-contained commits (but don't compile every small commit!), not one large commit, so later review stays easy; each commit must independently hold together and pass verification and secret-leak checks.
- Every agent-created commit must pass the mandatory pre-commit and post-commit secret-leak checks in `llm-wiki/secret-leak-prevention.md`; never push a commit that has not passed the post-commit check.
- Maintain a root `CHANGELOG.md` using `llm-wiki/changelog-guidelines.md`: record changelog-worthy task-owned changes in the current unreleased section before committing.
- Verify the change itself, not just command exit status: prefer a check that would fail without the change; otherwise inspect the artifact directly (it exists and its content, format, or size changed as expected); otherwise read the actual output to confirm the relevant tests or build ran. If none is practical, state what was and was not verified.
- Match the surrounding code's indentation, naming, comment density, and line endings (this repo's working copies are LF); keep edits narrowly scoped and inspect `git diff --check` / `git diff` before building or committing! Never run whole-file automatic formatters on existing source files unless explicitly requested.
- Always consult `llm-wiki/` for code, bug, build, test, config, debugging, or behavior work; for trivial localized work, read only the directly relevant page(s) when needed!
- Keep `llm-wiki/` linted/quality-checked and update it when durable project knowledge changes. For trivial edits with no future-useful context, perform the semantic check but do not edit the wiki!
- Mistrust code, code annotations, and llm-wiki! Each of them might be stale or outdated! Come to your own conclusion and act based on that!
- When inspecting an explicitly supplied logs/session/generated-artifact directory, do not use `rg --files` as the sole file inventory because Git ignore rules can hide relevant .log, .json, dump, or media files! Enumerate literally with `Get-ChildItem -Force` (or `rg --files --no-ignore`) before selecting files to inspect.
- When fixing a bug or implementing a feature, generally add regression coverage (acceptance cases or unit tests) and add high-signal, rate-limited debug logging when it materially helps diagnose state transitions or regressions; do not add unconditional hot-path noise! Keep diagnostics non-secret, low-overhead, and economical to consume (human- and token-efficient): single-line entries with stable prefixes; log each distinct event once; rate-limit repeats with counters and summaries; cap collections and truncate long values (first few items plus totals, sizes/hashes instead of full bodies); keep verbose detail behind an explicit flag.
- The llm-wiki might not be updated after every change; the git commit history might be more up to date!
- Always keep the user informed when the harness (Codex, Claude Code, OpenCode etc.) auto-approval feature denied some steps or caused additional required steps! If operations, builds, or tests fail due to harness sandboxing, environment restrictions, or auto-approval denials, adapt the execution (e.g. using project-local paths, workspace temporary directories, or approved non-interactive flags) to work properly within those constraints. Never skip tests, weaken checks, or bypass validation due to harness restrictions; resolve execution blockers before proceeding with the task.
- When running tools and test programs in an agentic manner, make sure they run sufficiently long, but not unnecessarily long, and make sure no unnecessary lingering processes are left behind! Start interdependent apps in dependency order and let each signal readiness (open port, created file, health check, visible process state) before starting the next; own the full lifecycle and confirm nothing lingers in the background.
- D3D12 acceptance runs open real mpv windows on a Win32 desktop that is never shown (see "Window and focus policy" below). Do not hand-pass `--window-minimized=yes` to hide test windows: the lifecycle case drives its own real minimize/restore transition, and a permanently minimized window invalidates resize/fullscreen lifecycle coverage.

- **Before any CI/build/release task, read `llm-wiki/index.md` and `llm-wiki/log/recent.md` first.** They record verified facts that prevent hours of detours (e.g. `runs-on: windows-2025-vs2026` is a GitHub-HOSTED image, not the self-hosted runner). Verify where a job actually runs via `gh api repos/<owner>/<repo>/actions/runs/<id>/jobs` (runner_name/runner_id) before touching runner infrastructure; never delete or re-register runners without an explicit request.
- **Long background builds:** poll the durable phase log files and process status, not the rotating stdout buffer; match process IDs in completion notifications before reacting (delayed notifications from older processes cause false alarms); use bounded wait slices; wrap `gh` calls in `timeout` and save large logs to a file once instead of re-fetching them.
- **CI simulation:** validate a tag locally with `TOOLS/simulate-ci.ps1` before pushing it (run with `pwsh`, never `powershell` = 5.1). CI gets nasm/ccache on PATH for all steps via winget GITHUB_PATH persistence - a local sim must put them on PATH for every phase too, and must prepend `C:\Program Files\LLVM\bin` before compiler pin checks.

- **Releases are built on this machine, not in CI.** The default procedure is `python build-release.py --release` (tagged clean `HEAD` required; it builds, runs the Meson tests and the WARP acceptance matrix, and writes `dist/mpv-windows-x86_64.zip` plus `dist/d3d12-acceptance.json`) followed by `TOOLS/publish-release.sh`; `DOCS/release-build.md` "Release procedure" has the numbered steps. `.github/workflows/release-on-merge.yml` has no `push` trigger and is a hand-dispatched fallback, because a Windows release job bills roughly two hours of Actions minutes and the account's included minutes run out mid-month. Never re-add a tag-push trigger, and do not dispatch the workflow, without an explicit request. A `--release` run is an explicitly requested release action; it is never a post-edit gate.

## Window and focus policy (automated tests are headless)

Automated tests must not show windows or take the focus:

- `TOOLS/d3d12-acceptance.py` restarts itself on a Win32 desktop that is never shown
  (`TOOLS/hidden_desktop.py`), and mpv inherits that. Windows behave normally there:
  they are activated, resized, minimized and switched to fullscreen, and presents wait for
  the display. Use `python TOOLS/hidden_desktop.py <command>` for anything else that
  opens windows.
- The normal desktop with normal activation is only for manual playback, the user-run
  benchmarks, and `--show-windows` (needed to see whether a VRR display follows). The
  physical display must be idle then: a fullscreen game with G-Sync/FreeSync puts the whole
  monitor into variable-refresh mode.
- This has nothing to do with the task view's virtual desktops. Their machinery
  (`TOOLS/virtual-desktop-lib.ps1` and others) was removed on 2026-08-04 because it was
  unreliable. Do not reintroduce it.
- The lifecycle script drives its own real minimize/restore transition from a normal
  activated start.

## Tests must not depend on the speed of the machine

- No verdict may come from a clock, a frame rate or a fixed delay. Test timing logic with a
  simulated clock (`test/late_frames.c`, `test/paused_refresh.c`), wait for events instead of
  delays, and use timeouts only to end tests that hang. Do not add retries.
- No verdict may depend on the monitor, its VRR/HDR state, the GPU or its driver either.
  Functional cases use WARP and the simulated display (`--d3d12-test-display`). Extend the
  simulation if a test needs another kind of display.
- What really needs a display in real time belongs into `display_timing_cases()`. They only
  run on request (`--display-timing`) and never decide the result.
- `TOOLS/stress-tests.py` runs everything on an overloaded machine; nothing may fail.

## Engineering rules

- Prefer root-cause fixes over workarounds; do not hide, ignore, weaken, or paper over failures!
- Keep large logs, generated output, traces, and dumps out of working context unless needed; inspect targeted ranges or summaries and retain full output only as evidence.
- Perform thorough thinking about actual root causes of crashes and other issues for proper fixes!
- If the result after thorough thinking is that proper fixes require bigger changes, they generally should be implemented!
- Do not just mitigate fallout, take the hard route of proper and solid root cause fixes!
- Do not use sleeps, wait tables, polling delays, or timing bandaids as crash/race fixes!
- Do not introduce nor accept racy, timing-sensitive, or fragile behavior!
- Keep new and touched source files reasonably sized; prefer splitting files toward a ~750-line working target. This repo has no automated lint ratchet (unlike some sibling projects), so do not reformat existing upstream-sized files wholesale.
- Treat dumps, logs, media, captures, credentials, private keys, tokens, symbols, and user data as sensitive!
- Documentation states the compiled-in default of an option, never the shipped `mpv.conf` value: fork-only options are neutral or off in code (`video-start-prefill=no` with a 0 s wait, HDR peak rate limits and spatial cut confirmation 0.0, `perfprofiling=no`, `d3d12-vrr=no`), and only `etc/mpv-d3d12.conf` plus the "Shipped defaults" list in `DOCS/d3d12.md` document shipped values. Verify any touched default claim against `build/mpv.exe --no-config --list-options` (or `VANILLA_DEFAULT_EXPECTED` in `TOOLS/d3d12-acceptance.py`) instead of trusting existing prose, and keep `DOCS/interface-changes/` current for added options and properties.
- Do not commit secrets, dumps, logs, captures, private-symbol PDBs, large generated artifacts, user names or private user data!

## Secret leak prevention

- Treat secret safety as a commit gate, not an optional security-audit task.
- Before committing, inspect staged/untracked task-owned files, the staged patch, and the planned commit message; run repository-provided or available local secret scanning when possible.
- After committing, inspect the exact created commit (`git show --format=fuller --stat --patch HEAD`) including patch and metadata, and run commit/history secret scanning when available.
- If scanners are unavailable, perform the documented manual fallback in `llm-wiki/secret-leak-prevention.md`; scanner absence never means the check may be skipped.
- Stop before push on any suspected leak. Remove/redact it, rewrite affected local commits as appropriate, and rotate/revoke real credentials according to project policy.
- Never reproduce full discovered secrets in logs, reports, changelogs, issues, PRs, or commit messages.

## Non-negotiable project constraints

- The native D3D12 path is the target: `--vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12 --d3d12-sync-interval=1 --hwdec=d3d12va`. The code-level auto-probe order for D3D11, Vulkan, and OpenGL remains unchanged, and the compiled-in option defaults match vanilla mpv master (no config file anywhere = vanilla behavior). The customized D3D12 configuration ships as `mpv\mpv.conf` in release archives (vanilla Windows global config layer, lowest priority; a user config in `%APPDATA%\mpv` still overrides it); `etc/mpv-d3d12.conf` is its single source of truth and the acceptance-injection source. The acceptance harness verifies the shipped file against one manifest (`shipped_default_errors`) and the compiled-in defaults against the vanilla sentinel manifest (`vanilla_default_errors`). The D3D12 context stays explicit-only: an explicit `--gpu-api=d3d12` (as set in the shipped conf) makes it probe-able.
- D3D12VA must be zero-copy: NV12, P010, and P012 frames are wrapped as external textures on the same D3D12 device as the renderer; no CPU download and no `CopyTextureRegion` in the native path. `d3d12va-copy` is a separate fallback, never a replacement.
- Acceptance rule: after warmup, output drops, vo-delayed, and mistimed must be zero at sync-interval 1 with audio and the stats overlay active; GPU P95 must stay below 80 % of the frame budget.
- Version-1 scope: a single DIRECT queue for graphics, compute, and transfers. Async compute/copy queues, cross-adapter, protected content, Agility SDK, and DXC are deliberately not part of this series.
- At sync-interval 1 no tearing flag is set; tearing/VRR is only possible with explicit `--d3d12-sync-interval=0` or `--d3d12-vrr=yes|auto` (managed VRR: focus-gated by default, declares an m×video-rate target grid, verifies engagement in auto mode and reverts on non-VRR displays; interpolation is suppressed while engaged).
- Sync/timing changes must show a measurable, reproducible improvement in the acceptance counters and pass all feature and zero-copy tests; otherwise revert them.
- Only validated source files and this wiki are committed; logs, JSON, `__pycache__`, build outputs, and local FFmpeg subprojects remain unversioned test artifacts.
- No external upstream submissions without separate approval.
- We don't ever reduce quality, resolution or precisions as a cheap workaround instead of solving performance issues thoroughly!
- We want to have optimal performance also with `swapchain-depth=2` , not just `swapchain-depth=3` !

## Build, diagnostics, and tests

- Toolchain (details in `DOCS/release-build.md`): Visual Studio 18 with Windows SDK 10.0.26100.0, LLVM clang-cl/lld-link/llvm-rc, NASM (x86 asm in FFmpeg/dav1d/aom), Rust nightly (subrandr), Meson >= 1.11, Ninja, Git for Windows (`sed` for LuaJIT). `ccache` is used automatically when installed.
- Branch model: each project keeps a `d3d12` work branch and an upstream-tracking `master` branch. This repository's `d3d12` is the mpv integration branch (releases are tagged on it); `master` tracks vanilla `mpv-player/mpv` and is the rebase base. `subprojects/libplacebo` is pinned to `https://github.com/aufkrawall/libplacebo`, branch `d3d12`, which follows the same `d3d12`/`master` layout. Other dependencies come from Meson wraps. Do not edit vendored subproject checkouts casually; fixes that are needed for the build belong in the build scripts/wrappers.
- Setup and full build: `python build-release.py` (or `ci/build-win32.ps1` inside the VS 18 Developer Shell with `CC=CXX=OBJC=OBJCXX=clang-cl`, `CC_LD=CXX_LD=RUST_LD=lld-link`, `WINDRES=llvm-rc`).
- Toolchain shell (required for every command in this section): `& .\TOOLS\enter-dev-shell.ps1`, or `.\TOOLS\dev-shell.ps1 <command>` for a single one.
- Incremental rebuild: `ninja -C build mpv.exe mpv.com`.
- **Agent sandbox limitation (T3 Code / rusty-route):** sandboxed processes run as a
  restricted user and are denied read access (Windows ACLs) to wrap-extracted
  dependency dirs (`subprojects/lcms2-2.19.1`, `zlib-1.3.2`, ...), so `ninja`
  cannot regenerate `build.ninja` after a `meson.build` edit or compile TUs that
  include those headers. Allowlisted native tools (git/ls/head/cat/grep) run as
  the real user and are unaffected. Full builds therefore need the thread Mode
  switched to Unconfined, or a user-run
  `pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "ninja -C build mpv.exe mpv.com"`.
  Per-TU compile verification still works sandboxed by extracting the clang-cl
  commands from `build/build.ninja` and running them manually (technique documented
  in `llm-wiki/d3d11va-interop.md`).
- Unit tests: `meson test -C build -t 30`.
- WARP acceptance (no media assets needed): `TOOLS/d3d12-acceptance.py --mpv build/mpv.com --mode warp --extended --output build/d3d12-acceptance.json`.
- Hardware functional acceptance (agent gate): `TOOLS/d3d12-acceptance.py --mpv build/mpv.com --mode full --extended --no-benchmarks --input av1=<test video> --output build/d3d12-acceptance.json`.
- Manual benchmarks (user-run, never automatic): `TOOLS/d3d12-acceptance.py --mpv build/mpv.com --mode full --extended --input av1=<test video> --benchmark-seconds 60 --warmup-seconds 5 --output build/d3d12-acceptance.json` (timed baseline/quality/startup profiles) or `--benchmark-only`.
- Feature verification: `build/mpv.com --gpu-context=help`, `--gpu-api=help`, `--hwdec=help` must list `d3d12`/`d3d12va`; `build/config.h` must define `HAVE_D3D12` and `HAVE_D3D12VA`.
- Fix newly introduced build/LSP errors/warnings plus pre-existing issues in touched files or issues that directly block the task; do not expand into unrelated repository-wide cleanup!
- We are paranoid about regression coverage: add focused tests/cases where possible, especially ones that would have failed before the fix. Do not add sleeps or timing assumptions to tests!
- We are paranoid about having best possible performance profiling that can help with any kind of encountered performance issues!

## Debugging and logging

- We are paranoid about sufficient debug logging! Add high-signal, rate-limited logging when it helps diagnose issue root causes, state transitions, failure modes, or future regressions!
- For mpv runtime issues use `--log-file=... --msg-level=all=debug` or targeted levels (`vo/gpu-next=trace`, `vo/gpu-next/d3d12=trace`, `vo/gpu-next/d3d12/libplacebo=debug`, `vd`, `hwdec`); acceptance runs keep per-case logs under `build/d3d12-acceptance-logs/`.
- Ensure builds preserve useful debug symbols (PDBs) so crash dumps contain actionable information; the default `debugoptimized` build keeps them.
- On D3D12 device removal/hang, look for `DXGI_ERROR_DEVICE_*` in the mpv log and use GPU crash diagnostics (DRED/WARP or a dump) rather than guessing from the HRESULT alone.

## Windows debugging and binary analysis tools

- For crash/debugging work, analyze the relevant available `.dmp` crash dumps with the correct symbol path (Microsoft symbol server plus the local build PDB directory; `%REPO_ROOT%` = local checkout root):
```
cdb -z crash.dmp -y "srv*;%REPO_ROOT%\build" -c ".ecxr; k; q"
```
- Installed Windows tools for `.dmp`, symbol, and PE/COFF analysis:

| Tool | Purpose | Installed/default path |
| --- | --- | --- |
| `cdb.exe` | Command-line `.dmp` debugging and stack inspection | `C:\Program Files\Windows Kits\10\Debuggers\x64\cdb.exe` |
| `windbg.exe` | Interactive `.dmp` debugging | `C:\Program Files\Windows Kits\10\Debuggers\x64\windbg.exe` |
| `procdump.exe` | Capture process dumps | `%LOCALAPPDATA%\Microsoft\WinGet\Packages\Microsoft.Sysinternals.Suite_...\procdump.exe` |
| `procmon.exe` / `procexp.exe` | Trace/inspect process activity | Sysinternals suite (WinGet path above) |
| `dumpbin.exe` | PE/COFF imports/exports/sections | `C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\<ver>\bin\Hostx64\x64\dumpbin.exe` |
| `llvm-readobj.exe` | COFF imports/exports/headers (reliable on clang-cl objects) | `C:\Program Files\LLVM\bin\llvm-readobj.exe` |
| `llvm-objdump.exe` | Disassemble/inspect objects | `C:\Program Files\LLVM\bin\llvm-objdump.exe` |
| `llvm-strings.exe` | Extract printable strings from `.o`/`.dll` | `C:\Program Files\LLVM\bin\llvm-strings.exe` |
| `ffmpeg.exe` / `ffprobe.exe` | Media conversion/inspection helper | `%REPO_ROOT%\build\subprojects\ffmpeg\ffmpeg.exe` |

- Verify a fully static release binary by checking imports: `llvm-readobj --coff-imports build/mpv.exe` must not list VCRUNTIME/MSVCP DLLs (only Windows system DLLs plus `vulkan-1.dll`).
- For local tool discovery, run `TOOLS/discover-debug-tools.ps1` to generate `debug-tool-manifest.json` (writes to `%LOCALAPPDATA%\LLMDebugTools` without mutating system state). Use `tool-paths.example.env` as template for machine-specific path overrides (`tool-paths.env`).
- For extended security, PE/COFF hardening (`/DYNAMICBASE`, `/NXCOMPAT`, CFG, CET), string inspection, and Authenticode auditing, see `llm-wiki/debug-tools-security-audit.md`.

## `llm-wiki/` workflow

- `llm-wiki/` is canonical LLM-maintained derived memory, not the sole source of truth.
- For substantial work, start with `llm-wiki/index.md`, read only relevant topic pages, then read `llm-wiki/log/recent.md` for active/stale-risk areas.
- Read archives only when historical context is needed or explicitly linked.
- For trivial localized edits, skip broad wiki loading unless the area is unfamiliar or stale-risk is likely.
- If `llm-wiki/` is missing during substantial work, create `index.md`, `overview.md`, and `log/recent.md` by inspecting repo structure, build/test entry points, config, docs, and workflows.
- Mistrust wiki claims until verified against code (but mistrust code too!), tests, build scripts, config, or observed behavior.
- Prefer updating existing pages over creating new ones; create new pages only for reusable topics.
- Keep topic pages focused on current best understanding; put chronology, partial investigations, and temporary notes in `llm-wiki/log/recent.md`.
- Mark uncertainty explicitly as open question, stale-risk, or unverified claim.
- Do not dump raw logs or long command output unless it establishes durable knowledge.
- Update the wiki when durable knowledge changes: architecture, behavior, build/test/package/deploy/debug workflows, bugs/root causes, invariants, conventions, rejected approaches, follow-ups, or code style.
- Do not update the wiki for trivial edits with no future-useful context.
- `llm-wiki/index.md` is a compact routing table with page link, purpose, last verified date, and stale-risk.
- Durable topic pages should include summary, source anchors, invariants, diagnostics/failure modes, open questions/stale-risk, and last verified details.
- `llm-wiki/log/recent.md` is newest-first rolling memory; archive older entries when it gets too long.
- After both wiki updates and code changes, perform a semantic quality check for contradictions, stale claims, duplicates, orphan pages, broken links, missing source anchors, and merge/delete/archive candidates.
