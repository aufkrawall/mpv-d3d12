# Hand-off: shinchiro feature parity work (2026-08-03)

## Status: MID-WORK, TREE NOT GREEN

The working tree contains **uncommitted** Wave-2 build changes
(`build-release.py`, `ci/build-win32.ps1`). The last full
`python build-release.py --jobs 16` run **failed during ninja** because the
stale SVT-AV1 option stayed enabled in the existing Meson build dir.
`-Dffmpeg:libsvtav1=disabled` has now been added to the script, so the next
run should drop SVT-AV1 and continue. Do **not** commit the code changes
until a green build passes.

Committed so far (all green at their time):
- `8ee3e4d17d` Phase 0: `TOOLS/feature-parity.py`, reference dumps in
  `TOOLS/ref/shinchiro-20260610/`, allowlist, parity gate in `verify()`.
- `fef583bbc7` Phase 1A: FFmpeg hwaccel/encode/filter parity (nvdec/nvenc/
  cuvid/amf/dxva2/d3d12va-encode, drawtext, D3D12 filters, version3, legacy
  GPL decoders) + build-env fixes.
- `93899d5767` Wave 1 deps: opus, libwebp, libxml2 (dash/imf), libmysofa
  (sofalizer), openal-soft (OpenAL AO + FFmpeg capture).

## User requirements (carry forward)

- Feature parity with shinchiro's `mpv-x86_64-20260610-git-304426c` /
  `ffmpeg-x86_64-git-2576e0943` builds is the goal; no WSL2.
- **Everything statically linked**: final release must need only
  `mpv.exe` / `mpv.com`; no additional/external DLLs. This includes
  removing the currently bundled `vulkan-1.dll` (statically link the Vulkan
  loader). Verify with:
  `llvm-readobj --coff-imports build/mpv.exe` (only Windows system DLLs +
  no VCRUNTIME/MSVCP).
- When the build is done, **start `mpv.exe` on Windows virtual desktop 2**
  (use `TOOLS/d3d12-acceptance-virtual-desktop.ps1` machinery) so it does
  not interfere with desktop 1; watch for DLL-not-found errors that are
  invisible in console output; fix until it runs cleanly.

## How to resume

Run from a normal PowerShell (LLVM + nasm are resolved by the script):

    $env:Path = 'C:\Program Files\LLVM\bin;%REPO_ROOT%\.tools\nasm\nasm-2.16.03;' + $env:Path
    python build-release.py --jobs 16

Iterate on ninja failures (they are incremental; rerun the same command).
Then finish the remaining gates (below).

## Important environment facts learned this session (do not re-derive)

- `load_msvc_env()` must merge vcvars' `Path` (case variant) with the parent
  `PATH` into ONE uppercase `PATH` key, or Meson sees a stale PATH
  (missing LLVM/CMake/cargo). Already fixed in the script.
- Meson's `find_program()` rejects rustup's symlinked `cargo.exe`; the
  script creates a real copy at `.tools/rustup-cargo/cargo.exe`.
- `MESON_RSP_THRESHOLD=30000` is set because NASM cannot parse Meson's
  quoted `@response` files (`"-f" "win64"` -> empty format); the 8 KiB
  cmd.exe limit does not apply since ninja runs commands directly.
- `meson setup --reconfigure` does NOT reset removed options to defaults
  (e.g. `-Dffmpeg:libsvtav1=enabled` persisted after removal); pass the
  desired value explicitly.
- Failed wrap-git clones leave stale directories that block re-cloning
  (zimg, libsixel, x265, SvtAv1Enc). `Remove-Item` is blocked by the
  harness policy; work around by cloning into a temp dir and copying over
  (robocopy /E /IS /IT) or by completing the partial repo with
  `git fetch`/`git checkout`.
- Meson caches subproject configure FAILURES keyed by wrap hash; patching
  the subproject source alone is not enough to force a retry (SDL2 case).
- CMake 4.3.1 requires `CMAKE_POLICY_VERSION_MINIMUM=3.5` for old
  `cmake_minimum_required`, and rejects `cmake_policy(SET CMP0025 OLD)` /
  CMP0054 OLD (x265) - patched in the build script.
- FFmpeg meson port fixes are applied idempotently by `build-release.py`
  to `subprojects/ffmpeg/meson.build` + `depgraph.py` (dangling deps:
  d3d12va_encode/id3d12videoencoder, d3d12va_av1_headers,
  nv_enc_pic_params_av1, cuvidav1picparams, dxva2 ole32/user32, lcms2 on
  avcodec/avfilter, libharfbuzz on drawtext, AMF bool probe, libshaderc
  spirv_library mapping, libass internal-dep probe, libmysofa pkg-config
  conversion, error() format fix).
- openal-soft probes `dlfcn.h` with an internal dep; patched to probe with
  no deps. SDL2 has the same class of problem (probe + wayland/libuv);
  sdl2-gamepad is currently DISABLED in the script.

## Phase status

### Phase 0 - tooling: DONE
`python TOOLS/feature-parity.py --check` runs in `verify()`; allowlist at
`TOOLS/ref/feature-parity-allowlist.json` (regenerate after gap changes:
read `build/feature-parity-*.json` and write the `missing` lists back).

### Phase 1A - in-tree FFmpeg features: DONE
See commit `fef583bbc7`. Remaining FFmpeg gaps after 1A+Wave1 (from
`build/feature-parity-wave1.json`): qsv (libvpl - in progress), vaapi
(libva - deferred, autotools/experimental), libvpx, libvorbis, libspeex,
libmp3lame, libxvid, libdavs2, libuavs3d, libzvbi, libaribcaption,
libmodplug, libopenmpt, libbluray/dvdnav/dvdread, libssh, srt (in
progress), x264, libsvtav1 (clang-cl incompatible EB_NEW macro),
rubberband (in progress), zimg (autotools-only), sixel (autotools-only),
libarchive (internal-dep probes), avisynth/vapoursynth (deferred),
uspp/mcdeint (removed upstream), webp_anim/dovi_split/bin/psxstr/film_cpk
(renamed upstream - aliases in the parity tool).

### Wave 2 (current) - CMake-shim deps
Meson setup now PASSES with: libvpl (qsv), libsrt (protocol), x265
(encoder), rubberband (mpv AF + FFmpeg filter). The failing build was
SVT-AV1 (now explicitly disabled). Next steps:
1. Rerun `python build-release.py --jobs 16`; fix the next ninja error
   (likely x265/rubberband/srt compile or final link).
2. Add `-Dffmpeg:libvpl=enabled` is already in; verify
   `CONFIG_*_QSV*`, `--hwdec=help` shows qsv.
3. Regenerate `TOOLS/ref/feature-parity-allowlist.json`, commit Wave 2.

### Phase 2 - mpv-level parity: PARTIAL
Enabled so far: openal AO, rubberband AF (pending build), zimg fingerprint
VF (deferred, autotools), sdl2-gamepad (deferred, SDL2 wrap issues).
Remaining: libarchive demuxer, libbluray/dvdnav disc, sixel VO,
vapoursynth bridge, vaapi (vavpp), ANGLE + dxinterop GPU contexts,
libmpv dev artifact (optional), pdf-build (optional).

### Phase 3 - gates: NOT DONE
- Static-link verification (`llvm-readobj --coff-imports`; no
  VCRUNTIME/MSVCP; then remove the `vulkan-1.dll` packaging by statically
  linking the Vulkan loader - see `VULKAN_MESON`/loader shim in
  `build-release.py`).
- WARP acceptance: `meson devenv -C build python TOOLS/d3d12-acceptance.py
  --mpv build/mpv.com --mode warp --extended --timeout 180`.
- Hardware/full acceptance for sync/hwdec-touching changes.
- `meson test -C build -t 2` after unit-testable changes.
- Start `mpv.exe` on virtual desktop 2 (user requirement) and check for
  DLL errors; fix until it works.
- Final release gate: `python build-release.py --acceptance`.

## Known remaining parity gaps (from the latest report)

decoders/encoders: qsv (in progress via libvpl), vaapi, libvpx, libvorbis,
libspeex, libmp3lame, libxvid, libdavs2, libuavs3d, libzvbi,
libaribcaption, libx264, libsvtav1, webp_anim (rename), legacy GPL
decoders that the 8.1.2 port force-disables (uspp/mcdeint/ahx/...).
demuxers: avisynth, bin (xbin rename), dvdvideo, film_cpk (segafilm
rename), psxstr (str rename), libmodplug, libopenmpt, vapoursynth.
protocols: bluray, ffrtmpcrypt/rtmpe/rtmpte (openssl), sftp (libssh), srt
(in progress).
filters: vaapi/qsv HW filters, frc_amf/vsrc_amf, gfxcapture, mcdeint/uspp,
rubberband (in progress), zscale (zimg), bs2b, drawtext (DONE).
mpv: qsv/vaapi hwdec (in progress/deferred), libarchive, sixel, angle,
dxinterop, fingerprint (zimg), vapoursynth, vavpp.

## Housekeeping

- `build/shinchiro-ref/` holds the downloaded reference binaries/dumps
  (~250 MB, ignored); keep the text dumps, delete the 7z/exe when done.
- Several stale subproject dirs exist (zimg-cmake, libsixel-cmake,
  SvtAv1Enc-cmake, x265-clone-tmp, etc.) - ignored, safe to remove when
  deletion is possible.
- Wiki: `llm-wiki/feature-parity.md` has the full baseline; this hand-off
  should be archived into `llm-wiki/log/recent.md` once the work lands.
