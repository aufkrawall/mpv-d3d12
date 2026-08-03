# Recent log

Newest first. Archive old entries when this file grows too long.

## 2026-08-03 — Wave 2 landed + fully static release

- Wave 2 committed (`ef451d06d6`): srt (libsrt protocol), x265 (encoder),
  qsv via oneVPL (decoders/encoders/filters + vp9_qsv), rubberband AF,
  openal AO. FFmpeg `config.h` now has `CONFIG_LIBSRT/LIBX265/LIBVPL=1`,
  `CONFIG_QSV/QSVENC/QSVDEC/QSVVPP=1`, `CONFIG_VP9_QSV_ENCODER=1`.
- Static Vulkan loader committed (`fd4f8341fe`): patched
  `vulkan-loader/loader/CMakeLists.txt` with a `vulkan-static` target,
  guarded out its `DllMain` (collides with mpv's) and moved the
  mutex/settings init to the once-init path under `VK_LOADER_STATIC`.
  `llvm-readobj --coff-imports build/mpv.exe` lists only Windows system
  DLLs; no vulkan-1.dll, no VCRUNTIME/MSVCP; dist contains only
  mpv.exe/mpv.com + register/unregister bats.
- Gates: release gate `python build-release.py --acceptance` green
  (feature verify + parity allowlist + WARP 30/30 + package). WARP also
  green through `TOOLS/d3d12-acceptance-virtual-desktop.ps1` with
  `--mpv build/mpv.exe` (30/30, all windows moved to the test desktop, no
  DLL errors). `meson test -C build -t 2`: 260/262 OK; the 2 failures are
  pre-existing libxml2 shell tests (Git-bash cannot exec `C:\...\xmllint.exe`
  paths) and are unrelated to the parity work.
- Parity tooling: local component names are now normalized with the same
  alias maps as the reference; `libsrt` protocol alias added; allowlist
  regenerated (qsv, libx265, vp9_qsv and srt closed).
- QSV hwaccels stay a gap: FFmpeg 8.1.2 no longer registers `*_qsv_hwaccel`
  in `hwaccels.h` (reference June 2026 still lists them) - allowlisted.

## 2026-08-03 — Hand-off: parity work mid-flight (Wave 2)

- Session paused mid-Wave-2 with an uncommitted, non-green tree. Full
  hand-off in `HANDOFF.md` (repo root). Committed milestones: Phase 0
  tooling (`8ee3e4d17d`), Phase 1A FFmpeg features (`fef583bbc7`), Wave 1
  deps (`93899d5767`).
- Wave 2 in progress (meson setup green): libvpl (qsv), libsrt, x265,
  rubberband. Blockers found: SVT-AV1 incompatible with clang-cl (EB_NEW
  variadic macro), zimg/libsixel are autotools-only, libarchive/SDL2 hit
  Meson internal-dep probe restrictions, stale Meson option caching.
- User requirements added: fully static release (only mpv.exe/mpv.com, no
  vulkan-1.dll), verify imports with llvm-readobj, and smoke-test mpv.exe
  on Windows virtual desktop 2 at the end.

## 2026-08-03 — Feature-parity baseline vs shinchiro builds

- Compared the local release build against shinchiro release 20260610
  (`mpv-x86_64-20260610-git-304426c`, `ffmpeg-x86_64-git-2576e0943`):
  downloaded the 7z assets, dumped FFmpeg `-buildconf`/feature lists and mpv
  `--*-help`, and diffed against `build/subprojects/ffmpeg/config*.h` +
  `build/config.h`. Raw dumps kept in `build/` only (ignored).
- mpv gaps: angle + dxinterop GPU contexts, openal AO, sixel VO, libarchive
  demuxer, bluray/dvdnav disc, rubberband AF, zimg (fingerprint VF),
  vapoursynth bridge, vavpp; libmpv dev artifact optional. Local extras:
  d3d12 context/API, displayvk, zero-copy d3d12va.
- FFmpeg gaps: all external encoder libs (x264/x265/xvid/svtav1/vpx/webp/
  lame/opus/vorbis/speex), nvdec/nvenc/cuvid, amf, qsv, vaapi, dxva2,
  d3d12va encode, openssl-dependent protocols (rtmpe/ffrtmpcrypt), sftp/srt/
  bluray protocols, libarchive/avisynth/vapoursynth/modplug/openmpt demuxers,
  dash demuxer, ass/drawtext/libplacebo/zscale/rubberband/sofalizer filters,
  dovi_split/ahx_to_mp2 bsfs, openal capture. Root cause: GStreamer Meson
  FFmpeg port has the options but the external libs are disabled/unwrapped;
  mpv release options don't enable the non-D3D12 feature set.
- Plan recorded in `feature-parity.md`: Phase 0 parity tool, Phase 1 FFmpeg
  via Meson port + new wraps (MSYS2 shell only for autotools-only deps; no
  WSL2), Phase 2 mpv options, Phase 3 extended gates. Fallback: official
  FFmpeg configure under MSYS2 consumed via pkg-config.

## 2026-08-03 — FFmpeg pinned to a fixed commit

- FFmpeg now comes from the GStreamer Meson port (`meson-8.1` line) pinned to
  commit `ff59522f2ef9058d67925373982c7b674a0f1fe9` ("Update pass for 8.1.2",
  2026-06-20) instead of the moving `meson-8.1` branch.
- Pin location: default `MPV_FFMPEG_REVISION` + allowlist in
  `build-release.py` and `ci/build-win32.ps1`, plus the release workflow env.
  `subprojects/ffmpeg.wrap` is generated/ignored. Existing local checkouts are
  not refreshed, so this mainly guarantees reproducible fresh clones/CI.
- Bumping FFmpeg is an explicit, validated step: set a new full commit id and
  re-run the release/acceptance gates; branch names (`meson-8.1`, …) are still
  accepted by the allowlist for testing.

## 2026-08-03 — Branch restructure (d3d12 + upstream master)

- mpv repository: `main` renamed to `d3d12` (work/integration branch);
  `master` created from vanilla `mpv-player/mpv` (remote `upstream` added).
  `main` is exactly upstream master + 35 local commits, so rebasing stays
  trivial. Release workflow now triggers on `d3d12`.
- libplacebo: dedicated local repository created at
  `%USERPROFILE%\build\libplacebo` with `master` (vanilla
  `videolan/libplacebo`) and `d3d12` (D3D12 work, rebased onto master). The
  mpv build pin (`libplacebo-d3d12` in `subprojects/libplacebo`) stays until
  the libplacebo repository is pushed to GitHub.
- Published state (same day): `d3d12` and `master` pushed to
  `Oblivionevil/mpvd3d12va`; remote `main` still exists at the same commit.
  **Pending owner action (aufkrawall token has no admin rights):** set the
  mpv repo default branch to `d3d12` (and delete `main` afterwards), create
  private `Oblivionevil/libplacebo`, then push its `master` + `d3d12`
  branches and set `d3d12` as default there.
- Future upstream PRs: mpv PR from this repo's `d3d12`; libplacebo PR from the
  libplacebo repo's `d3d12` — both are clean stacks on top of upstream master.

## 2026-08-03 — Worktree hygiene

- `subprojects/*.wrap` files are now ignored (they are generated by
  `meson wrap` and `ci/build-win32.ps1`); `git status` stays clean after
  builds. Tracked project files are never modified by the build scripts.

## 2026-08-02/03 — First successful Windows x64 release build

- Built `mpv v0.41.0-dev-g00fcc51c1` with `libplacebo v7.372.0` (private `libplacebo-d3d12`
  pinned into `subprojects/libplacebo`) on this machine.
- Toolchain: VS 18 Community + Windows SDK 10.0.26100.0, LLVM 22.1.8 (clang-cl/lld-link/llvm-rc),
  NASM 2.16.03 (local `.tools`), Rust nightly 1.99 (per-user rustup), Meson 1.11.2, Ninja,
  Git for Windows (`sed` for LuaJIT).
- Required local fixes (now in `ci/build-win32.ps1` and `build-release.py`):
  - `OBJC=clang-cl` (Meson CMake probe otherwise hangs/fails with the GNU clang driver).
  - Meson >= 1.11 (1.10 rejects CMake-converted libjxl `static_library(version:, soversion:)`).
  - `SYSTEM_PROCESSOR=AMD64` + quoted variable in Vulkan-Loader `loader/CMakeLists.txt`
    (CMake 4.x aborts on the empty expansion).
  - Uniform `/MT` CRT: `-Db_vscrt=mt` and `MultiThreaded` in all CMake subproject shims
    (libjxl was wrongly `MultiThreadedDLL`; final `lld-link` failed with `failifmismatch
    RuntimeLibrary`).
  - Working `python3.exe` shim in `.tools` (the WindowsApps alias is a dead Store stub).
- Result: fully static `build/mpv.exe` (no VCRUNTIME imports), `build/mpv.com`,
  `build/vulkan-1.dll`, feature-verified (`HAVE_D3D12`, `HAVE_D3D12VA`, `--hwdec=help` lists
  `d3d12va`/`d3d12va-copy`), release zip under `dist/`.
- New `build-release.py` automates toolchain detection, subproject pinning, setup, build,
  verification, WARP acceptance, and packaging.

## RESOLVED — WARP acceptance crash with fail-fast (0xC0000409)

- `TOOLS/d3d12-acceptance.py --mode warp --extended` fails all 30 cases; mpv exits
  `0xC0000409` (STATUS_STACK_BUFFER_OVERRUN / fail-fast) about 0.9 s after startup.
- Reproduces standalone:
  `build/mpv.com --no-config --vo=gpu-next --gpu-api=d3d12 --gpu-context=d3d12
  --d3d12-sync-interval=1 --d3d12-warp=yes --frames=12 build/d3d12-acceptance-logs/deterministic-420.y4m`
- Log shows libplacebo v7.372.0 initialized, swapchain created
  (`D3D12 swapchain: format R8G8B8A8_UNORM, color space 0`), then
  `Windows HDR auto-detect: ... mode SDR ...` and immediate fail-fast.
- Hypothesis: assertion/abort in the private d3d12 context or libplacebo d3d12 path after
  swapchain/HDR setup (first present/timing?).
- **Actual root cause (2026-08-03):** LuaJIT's Windows SEH error unwinding, not D3D12.
  Vulkan-Loader's CMake INTERFACE target exports `/guard:cf`; Meson's CMake converter
  duplicates it into the final mpv.exe link, enabling Control Flow Guard for the whole
  image. With CFG active, Windows validates longjmp targets and rejects LuaJIT's
  fake-`_JUMP_BUFFER` SEH mechanism (`RtlUnwindEx` -> fail-fast subcode 0x26
  `FAST_FAIL_INVALID_LONGJUMP_TARGET`). Any Lua script error then crashes mpv, even with
  `--vo=null`.
- **Fix:** strip `/guard:cf`, `/guard:ehcont`, `/cetcompat` from the Vulkan-Loader
  CMakeLists in `ci/build-win32.ps1` / `build-release.py` (and quote
  `"${SYSTEM_PROCESSOR}"`). mpv.exe now has no CFG function table; the `err.lua` repro
  exits 0 and the WARP acceptance passes 30/30.
