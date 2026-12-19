# Changelog

## Unreleased

### New

- **Local CI simulator:** `TOOLS/simulate-ci.ps1` replicates the tag release workflow against a fresh clone (build, Windows tests, WARP acceptance, packaging) so a tag can be validated locally before pushing. CI/build session anti-patterns (wiki-first, runner verification via the jobs API, `pwsh` not `powershell`, nasm/ccache on PATH for all sim phases, log-file polling) are now recorded in `AGENTS.md` and the wiki to prevent repeated multi-hour detours.

### Improved

- **The compiled-default gate now covers every fork option:** `VANILLA_DEFAULT_EXPECTED` in `TOOLS/d3d12-acceptance.py` gained the remaining 23 fork-only options (adapter/WARP/feature level, output format and color space, `--d3d12-dxil`, the VRR group, all twelve `frame-gen-*` options and `--video-start-prefill-wait`), so a compiled-default regression in any of them fails acceptance instead of passing unnoticed. The `--list-options` parser also handles the trailing `[file]` marker that path-valued options print.
- **Documented defaults are tested:** the new `test/test_doc_defaults.py` (`meson test doc-defaults`) parses `DOCS/man/options.rst` against the same manifest and fails when a fork option documents a value that is not its compiled default - the drift that had left six man entries stale. It skips entries it cannot parse, but fails if fewer than eight claims are found, so a mass rewording cannot silently turn it into a no-op. Verified both ways: it reports nothing on the corrected page and the six mismatches on the previous one.
- **Harness import hygiene:** the `vanilla_default_errors` docstring is a raw string again, so importing `TOOLS/d3d12-acceptance.py` no longer emits a `SyntaxWarning` on the `mpv\mpv.conf` path (it would surface in the new test's output).

### Fixed

- **Documented defaults checked against the binary:** every fork-only option's documented default was verified against `build/mpv.exe --no-config --list-options` and the stale ones corrected - `video-start-prefill` (`auto` -> `no`), `--video-start-prefill-wait` (0.25 -> 0), `perfprofiling` (`yes` -> `no`), `--hdr-peak-rise-rate`/`-fall-rate` (25/10 -> 0/0), `--hdr-scene-cut-spatial` (0.35 -> 0) and `--frame-gen-backend`, which now names its `shader` default. The shipped `mpv.conf` values those replace are documented separately, in `DOCS/d3d12.md`'s "Shipped defaults" list.
- **`--d3d12-dxil` was documented as a working path:** the SM 6.0/DXIL shader path is not implemented in this tree (`pl_d3d12_pass_create` fails with an explicit error instead of silently compiling DXBC), so the option is now documented as a reserved flag that only reproduces the rejected benchmarking comparison, and the README no longer lists it as an improvement.
- **Undocumented fork interfaces:** the five `frame-gen-*` properties and `display-vrr-active` are now documented in `DOCS/man/input.rst`, and `DOCS/interface-changes/d3d12-backend.txt` lists every option and property the fork adds instead of only the first D3D12 batch.

### Changed

- **Fork feature inventory:** the README now enumerates the complete improvement set of both forks instead of a short prose summary - the mpv `d3d12` branch (D3D12 output with Windows HDR auto-detection, zero-copy D3D12VA, managed VRR and pause refresh, `d3d12vpp` deinterlacing, HDR/color pipeline, DXGI pacing fixes shared with `d3d11`, `perfprofiling`, properties/overlay rows, build/test/release tooling) and the libplacebo `d3d12` branch (D3D12 backend and swapchain, split render prepare, peak-detection rework, polar/EWA fixes, tests) - with the fork-only options, their compiled-vs-shipped defaults, and the documented limitations called out; every option name was verified against the built binary's `--list-options` output.
- **Frame generation is not advertised:** the README no longer lists `--frame-gen` (nor the `pl_synth_*` API, its properties or its tooling) while the feature is still being worked on. The options and properties remain documented in `DOCS/man/options.rst` and `DOCS/man/input.rst` because the binary exposes them, and the reference material in `DOCS/d3d12.md` stays accurate; this is a change of what the project claims as a feature, not a removal.
- **Shipped config layout and defaults:** release archives now ship the configuration as `mpv\mpv.conf` (an `mpv` subfolder next to mpv.exe - vanilla mpv's lowest-priority Windows "global" config layer, still auto-loaded, below the user config) instead of `mpv.conf` at the archive root; the shipped defaults change to `dither-depth=auto` and `d3d12-vrr=auto` (compiled-in defaults untouched, acceptance manifest updated in sync). Packaging updated in the tag workflow, `build-release.py` (zip now recurses into subfolders), and `TOOLS/simulate-ci.ps1`.

## 0.42.0-d3d12-0.1 (2026-12-17)

### New

- **Developer tooling and agent instructions:** integrated the standardized baseline from `llm-prompt-templates`, including `TOOLS/discover-debug-tools.ps1`, `tool-paths.example.env`, and guidelines for changelogs, secret leak prevention, and security debugging.

### Improved

- **FFmpeg 9.0.2 upgrade:** upgraded the GStreamer Meson FFmpeg port from 8.1.2 to 9.0.2 (commit `7cb5051831` on `meson-9.0`), bumped AMF headers to 1.5.3 to satisfy the updated AMF version requirement, and verified all native D3D12VA hardware decoding and filtering paths.
- **Upstream synchronization:** rebased the `d3d12` integration branches for mpv and libplacebo onto latest upstream `master` (`mpv-player/mpv` at `3138fc8eea` and `videolan/libplacebo` at `63fdd7db4d`), adapting `vo_gpu_next` and tests to updated libplacebo frame mix APIs while keeping native D3D12/D3D12VA as default.

### Fixed

- **HDR downscaling artifacts:** corrected EWA/Jinc anti-ringing for linear HDR and signed RGB, preventing false fine detail, brightness bias and non-finite pixels without CPU image processing or reducing precision. Normalized SDR retains the existing anti-ringing behavior.

- **D3D12VA MPEG-2 playback:** fixed block corruption in open-GOP videos by preserving the preceding reference picture while decoding I-pictures.
- **D3D12VA AV1 on AMD GPUs:** fixed corrupted pictures and the fallback to software decoding after a few hundred frames on drivers that require reference-only decode allocations (e.g. Radeon RX 9070 XT), by backporting FFmpeg's reference-only slot fix.
- **Windows release build:** fixed parallel builds aborting with `OSError: [Errno 22]` while generating AOM's RTCD headers; AOM sources now always compile after the headers they include.
- **CI Vulkan-Loader pin:** the `vulkan-loader` wrap in `build-release.py` now pins the verified local commit `0683024` instead of tracking `main`; current `main` installs Vulkan-Headers v1.4.372 via its `known_good.json`, which removed `VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME` and broke FFmpeg's `hwcontext_vulkan.c` compile in CI, while local builds keep working on the pinned Vulkan-Headers v1.4.358.

### Changed

- **Stable release engineering:** the tag workflow `windows-release-on-tag` now checks out the private `aufkrawall/libplacebo` through a read-only deploy key (Actions secret `LIBPLACEBO_DEPLOY_KEY`), redirects git `--global` writes into runner-local config on self-hosted runners, and treats only `-merge.` CI tags as prereleases so stable series tags (e.g. `v0.42.0-d3d12-0.1`) publish as full "latest" releases; tag builds run on a self-hosted Windows runner (label `windows-2025-vs2026`).
- **CI toolchain pin:** the tag workflow now installs `LLVM.LLVM` 22.1.8 and Meson 1.11.2 (matching the verified local toolchain) and prepends LLVM to `PATH`; the runner image's older clang-cl fails the VS 18 STL compiler-version check (STL1000) in CMake subproject try_compiles (libjxl FindAtomics), and Meson 1.12's `/clang:-std=c++11` mapping for clang-cl breaks the VS 18 STL in C++11 mode (harfbuzz). The `aom-cmake` wrap also gained `method = cmake` for Meson 1.12's post-download root-file validation.
- **Repository home:** moved the canonical homes of both projects from `Oblivionevil/mpvd3d12va` and `Oblivionevil/libplacebo` to `aufkrawall/mpv-d3d12` and `aufkrawall/libplacebo`; repointed the build script's default libplacebo pin, the release workflow checkout, and docs/wiki references accordingly.
- **Publishing hygiene:** redacted local user-name paths in `AGENTS.md` and `llm-wiki/debug-tools.md` (placeholders, relative links) ahead of publishing; the fork history was then rewritten with git filter-repo (2026-12-17: repo-root paths -> %REPO_ROOT%, other user paths -> %USERPROFILE%, personal folder layout stripped, absolute file:/// links -> relative, tracked TOOLS/fg bytecode purged, upstream SHAs preserved), so no local usernames or machine paths remain in any pushed ref.
- **Vanilla hardcoded defaults:** compiled-in option defaults now match vanilla mpv `master` (vo selection, video-sync, swapchain-depth, hwdec, scalers, deband/dither, interpolation, HDR peak handling, ICC auto-profile, decoder queue); fork-only options (perfprofiling, video-start-prefill, HDR peak rate limits) default to neutral/off, matching vanilla behavior.
- **Shipped mpv.conf and license texts:** release archives now include the customized D3D12 configuration as `mpv.conf` next to mpv.exe (single source: `etc/mpv-d3d12.conf`, which gains `gpu-context=d3d12` and `video-start-prefill=auto`), plus `LICENSE.GPL`, `LICENSE.LGPL` and `THIRD-PARTY-NOTICES.md`; with no config file present the binary behaves like vanilla mpv, and a user config in `%APPDATA%` still overrides the shipped one.
- **Version identifier:** `MPV_VERSION` now reads `0.42.0-d3d12-0.1` (was `0.42.0-UNKNOWN`) so public builds report an identifiable fork version, matching the `v0.42.0-d3d12-0.1` release tag.
- **Profiling opt-in:** the shipped `etc/mpv-d3d12.conf` now sets `perfprofiling=no` (the compiled default was already off); per-frame profiling folders next to the binary are only written when explicitly enabled.
- **Publishing hygiene (2):** untracked the remaining generated `TOOLS/fg/__pycache__` bytecode (missed by the earlier untrack commit; the files embed local absolute source paths) and neutralized the machine-specific cdb symbol path in `AGENTS.md` and `llm-wiki/debug-tools.md` with a `%REPO_ROOT%` placeholder.
- **Hand-off doc:** moved the frame-generation hand-off from repo-root `HANDOFF.md` to `llm-wiki/log/fg-handoff.md` (kept public, indexed in `llm-wiki/index.md`).
- **Developer tooling sync:** borrowed generic shell-discipline and debug-tool rules from the public `aufkrawall/llm-prompt-templates` baseline (`AGENTS.md`, `llm-wiki/debug-tools.md`), added `TOOLS/tests/test-debug-tool-discovery.ps1`, fixed a corrupted template path reference in `llm-wiki/debug-tools-security-audit.md`, and linked the public template repo there.
- **Repo recreate & rename:** both GitHub repos were deleted and recreated as standalone (non-fork) repositories to drop the GitHub fork link to Oblivionevil — mpv as `aufkrawall/mpv-d3d12` (renamed from `mpvd3d12va`), libplacebo as `aufkrawall/libplacebo`; all branches, settings, topics, and collaborator access restored, local checkouts repointed.
- **Binary purge:** removed the tracked RIFE model binaries (`rife425.fgm`, `rife425.safetensors`, ~43 MiB) and early `fx512*.bin` fixtures (~18 MiB) from all history via a bounded filter-repo pass; model files are now untracked local downloads (`.gitignore`), with source and MIT attribution in `THIRD-PARTY-NOTICES.md`.
