# Feature parity: shinchiro reference builds

## Purpose

Baseline (2026-08-03) for how this project's release build compares to
shinchiro's Windows builds (`mpv-x86_64-20260610-git-304426c` and
`ffmpeg-x86_64-git-2576e0943`, both from
`shinchiro/mpv-winbuild-cmake` release 20260610), and the plan to close the
gaps without WSL2.

## Reference build facts

- shinchiro mpv: vanilla `mpv-player/mpv` at `304426c` (2026-06-09), Meson +
  MinGW GCC, static `mpv.exe`/`mpv.com`, `libplacebo v7.365.0`, `FFmpeg
  N-124930-g2576e0943` (autoconf configure with ~50 `--enable-lib*` flags).
- shinchiro ffmpeg: classic `configure` (see `-buildconf` in the release),
  GPL + version3, LTO thin, static exe; `--disable-ffprobe`.
- Local build: mpv `v0.41.0-dev-g00fcc51c1` (d3d12 branch, 2026-08-03),
  Meson + clang-cl/lld-link, static `/MT`, `libplacebo v7.372.0` (private
  `libplacebo-d3d12`), `FFmpeg ff59522` (GStreamer Meson port, `meson-8.1`
  line, pinned 2026-06-20).
- Reproduce the comparison: download the two 7z assets, extract, dump
  `-buildconf`/`-protocols`/`-demuxers`/`-muxers`/`-decoders`/`-encoders`/
  `-filters`/`-bsfs`/`-hwaccels`/`-devices` and mpv `--*-help`; local data
  comes from `build/subprojects/ffmpeg/config{,_components}.h`,
  `build/config.h` and mpv `--*-help`. Raw dumps live under `build/` only
  (not committed).

## Status (2026-08-03, after Wave 2)

Wave 2 is committed and the release gate is green (`build-release.py
--acceptance`: feature verify, parity allowlist, WARP 30/30, package).
Closed since the baseline below: FFmpeg `srt` protocol (libsrt), `libx265`
encoder, all QSV components via oneVPL (`CONFIG_QSV/QSVENC/QSVDEC/QSVVPP`,
including `vp9_qsv_encoder`), mpv rubberband AF and openal AO. The release
is now fully static: the Vulkan loader is linked into mpv.exe
(`vulkan-static` target + `VK_LOADER_STATIC` patches in
`build-release.py`), so `build/` contains no `vulkan-1.dll` and
`llvm-readobj --coff-imports` shows only Windows system DLLs.

Remaining FFmpeg gaps (current `TOOLS/ref/feature-parity-allowlist.json`):
external codecs/encoders (libvpx, libvorbis, libspeex, libmp3lame, libxvid,
libsvtav1, libdavs2, libuavs3d, libaribcaption, libzvbi, lame), vaapi family,
cuda filters, uspp/mcdeint, zscale (zimg), bs2b, frc_amf/vsrc_amf,
gfxcapture, libmodplug/libopenmpt, avisynth/vapoursynth, bluray/openssl
protocols, webp_anim/psxstr/film_cpk/ahx renames (tool aliases), qsv/amf/
cuda/vaapi mpv hwdec entries. mpv-level: libarchive, angle, dxinterop, sixel,
vaapi hwdec, fingerprint (zimg), vapoursynth, vavpp.

Build fixes worth remembering (all idempotent in `build-release.py`):
SRT's CMake target leaks `srtcore/` + `__CMake_build` include dirs whose
`version.h` shadows consumers' own headers - the dependency shim exposes
only `srt-cmake`, `common/` and `haicrypt/` with pinned forwarding headers.
x265's custom `NASM_FLAGS` are invisible to the Meson CMake converter, so
`ARCH_X86_64`/`HAVE_ALIGNED_STACK`/`BIT_DEPTH` and the `common/x86` include
dir must be real CMake state; its GCC/MSVC `add_definitions` leak into NASM
and must be gated or routed through `CMAKE_C/CXX_FLAGS`. FFmpeg's QSV graph
is wired to `libmfx` only - rewired to `libvpl` in the depgraph patch;
`mfx_codec_vp9` needs a compile probe (enum, not macro) with explicit
include args because probe methods reject subproject deps; `libavutil`
needs its own flattened-deps aggregation for `hwcontext_qsv.c`; oneVPL
headers need bare `mfxvideo.h`/`mfxdispatcher.h`/`mfxjpeg.h`/`mfxvp8.h`/
`mfxstructures.h` forwarding shims under `api/`. PATH order: Git's `usr/bin`
(sed for LuaJIT) also ships coreutils `link.exe`; rustc's `find-msvc-tools`
uses the first `link.exe` on PATH under a vcvars environment, so Git's
`usr/bin` is appended AFTER the MSVC dirs (not prepended) and both build
entry points fail fast if it shadows the MSVC linker (broke the CI subrandr
step).

Test note: `meson test -C build -t 2` is fully green as of 2026-08-05
(264/264). The long-standing libxml2 shell failures were never a Git-bash
path problem: libxml2 passes the tool path to `test()` as a plain string
argument instead of `depends:`, so meson never built `xmllint`/`xmlcatalog`
and the tests could not find them. Both build entry points now build those
two test-only tools - see `DOCS/release-build.md`.

## mpv-level gaps (local missing vs reference)

| Area | Local | Reference | Gap |
| --- | --- | --- | --- |
| GPU contexts | d3d11, d3d12, winvk, win, displayvk | d3d11, winvk, angle, win, dxinterop | angle, dxinterop |
| GPU APIs | d3d11, d3d12, vulkan, opengl | d3d11, vulkan, opengl | none (d3d12 is local extra) |
| HW decode (visible via `--hwdec=help`) | d3d11va, vulkan, d3d12va (+copy) | + dxva2, nvdec/cuda, vaapi, qsv, amf | FFmpeg hwaccels below |
| VO | gpu-next, gpu, direct3d, libmpv, null, image, tct, kitty | + sixel | sixel |
| AO | wasapi, null, pcm | + openal | openal |
| Builtin VF | format, lavfi(-bridge), sub, d3d11vpp, amf_frc, gpu | + fingerprint, vapoursynth, vavpp | zimg, vapoursynth, vaapi |
| Builtin AF | lavfi(-bridge), scaletempo, scaletempo2, lavfi-tempo, format, lavcac3enc, drop | + rubberband | rubberband |
| Demuxers | mkv, lavf, subrandr, ... | + libarchive | libarchive |
| Disc | wrapper only | bluray + dvdnav/dvdread | libbluray, libdvdnav, libdvdread |
| libmpv | not built | `libmpv-2.dll` + dev headers | optional |
| Scripting | LuaJIT + mujs | LuaJIT + mujs | none |

Local extras the reference lacks: native d3d12 GPU context/API, `displayvk`,
zero-copy D3D12VA decode path (project scope), win32-smtc. Shared extras:
uchardet, shaderc, subrandr, spirv-cross.

## FFmpeg-level gaps (normalized counts from 2026-08-03 dumps)

| Category | Local | Ref | True missing (after name/alias normalization) |
| --- | --- | --- | --- |
| decoders | 506 | 548 | ~41: cuvid/qsv/amf HW decoders (av1/h264/hevc/mjpeg/mpeg1/mpeg2/mpeg4/vc1/vp8/vp9/vvc), libopus, libspeex, libvorbis, libvpx(+vp9), libdavs2, libuavs3d, libaribcaption, libzvbi teletext, webp_anim, ahx, several adpcm variants |
| encoders | 190 | 225 | ~36: libx264(+rgb), libx265, libxvid, libsvtav1, libvpx(+vp9), libwebp(+anim), libmp3lame, libopus, libspeex, libvorbis, nvenc, amf, qsv, vaapi, d3d12va, pdv |
| demuxers | 358 | 367 | ~15: avisynth, vapoursynth, libmodplug, libopenmpt, dash (demuxer), imf, psxstr, dvdvideo, bin, film_cpk, webp_anim (rest are renames/aliases) |
| muxers | 183 | 183 | 2: film_cpk, pdv (rest are renames/aliases) |
| protocols | 36 | 42 | sftp (libssh), srt (libsrt), bluray (libbluray), ffrtmpcrypt + rtmpe/rtmpte (openssl), ipfs/ipns (local has `*_gateway` variants) |
| filters | 475 | 527 | ~52: ass, subtitles, drawtext, libplacebo, zscale (zimg), rubberband, bs2b, sofalizer (mysofa), uspp, mcdeint, iccdetect/iccgen, gfxcapture, plus cuda/qsv/vaapi/amf/d3d12 HW filters |
| bsfs | 49 | 51 | 2: ahx_to_mp2, dovi_split (rest are renames) |
| hwaccels | 25 | 8 families | dxva2, nvdec/cuvid, amf, qsv, vaapi (local already has d3d11va(+2), d3d12va, vulkan) |
| devices | dshow/gdigrab/lavfi indevs | + openal capture, vfwcap | openal capture (vfwcap removed upstream) |

External libs enabled in reference FFmpeg but not local: avisynth,
vapoursynth, libass, libbluray, libdvdnav, libdvdread, libfreetype,
libfribidi, libfontconfig, libharfbuzz, libmodplug, libopenmpt, libmp3lame,
lcms2, libopus, libsoxr, libspeex, libvorbis, libbs2b, librubberband,
libvpx, libwebp, libx264, libx265, libsvtav1, libdavs2, libuavs3d, libxvid,
libzimg, openssl, libxml2, libmysofa, libssh, libsrt, libvpl, libzvbi,
libaribcaption, openal, opengl, vaapi, amf, nvdec/nvenc/cuvid, d3d12va
encode (local FFmpeg has `CONFIG_D3D12VA_ENCODE 0`).

## Root causes

1. FFmpeg source/build system: local uses the GStreamer Meson port
   (external libs default-disabled, no wraps for most); shinchiro uses the
   classic autoconf `configure` with the full `--enable-lib*` set.
2. mpv Meson options: the local release config does not enable
   openal/sixel/libarchive/libbluray/dvdnav/rubberband/vapoursynth/zimg/
   sdl2-gamepad/libmpv/angle/dxinterop; shinchiro explicitly enables them.
3. Toolchain: MinGW GCC vs clang-cl/lld-link. Autotools-only dependencies
   (x264, xvid, libzvbi, openssl, dvdread/nav, libbluray, libva) need a
   POSIX-ish shell/make, which is the main "different compilers" friction.
4. Upstream churn: dxva2/vfwcap are being phased out upstream; ipfs was
   renamed to `ipfs_gateway` in newer FFmpeg. Parity should target function,
   not exact names.

## Parity plan (no WSL2)

### Phase 0 - tooling
- Add `TOOLS/feature-parity.py` + a small committed reference dump
  (text dumps only, no binaries): it diffs local
  `config{,_components}.h`/mpv help against the reference snapshot and
  emits a JSON/markdown report; wire it into the release verification.
- Keep this wiki page as the baseline.

### Phase 1 - FFmpeg (prefer the existing Meson port)
1. Reuse deps already in the tree: enable FFmpeg libass/freetype/fribidi/
   fontconfig/harfbuzz/lcms2/libjxl/libaom/libdav1d/libshaderc/libplacebo,
   amf (headers present), nvdec/nvenc (nv-codec-headers present), dxva2,
   d3d12va encode, vulkan encode (already on).
2. Add new dependency wraps (CMake shims following the libjxl pattern, or
   Meson where upstream has it): opus, vorbis(+ogg), speex, lame, soxr,
   bs2b, rubberband(+libsamplerate), zimg(+graphengine), webp, vpx,
   svtav1, x265, davs2, uavs3d, modplug, openmpt, mysofa, aribcaption,
   xml2, ssh, srt, vpl, avisynth, vapoursynth, openal-soft, sixel,
   libarchive, bluray(+udfread), dvdnav/dvdread, ANGLE, optionally libva.
3. Autotools-only deps (x264, xvid, zvbi, openssl, dvdread/nav, libva):
   build them with an MSYS2 shell step (MSYS2, not WSL2) to static COFF
   archives consumed via pkg-config, or maintain minimal local CMake ports;
   commit only build scripts/wrappers, never artifacts.
4. Fallback if the Meson port proves incomplete: build FFmpeg with the
   official `configure` under MSYS2 using shinchiro's exact flag list and
   consume it via pkg-config while mpv/libplacebo stay clang-cl. Only do
   this for the components the port cannot express.

### Phase 2 - mpv
- Enable options/deps: libarchive, libbluray, dvdnav, openal, sixel,
  rubberband, zimg, vapoursynth, sdl2-gamepad, egl-angle(+win32),
  gl-dxinterop(+d3d9), libmpv (shared lib for a dev package), pdf-build
  (docs only, optional).
- Re-verify link hygiene for every new CMake dep: uniform `/MT`
  (`CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`), strip `/guard:cf` /
  `/guard:ehcont` / `/cetcompat` leakage (the LuaJIT fail-fast issue).

### Phase 3 - gates and release
- Extend feature verification to the full parity checklist
  (`--gpu-context=help`, `--vo/--ao/--hwdec/--demuxer=help`, FFmpeg config
  snapshot) and run `TOOLS/feature-parity.py` in the release gate.
- WARP acceptance after every phase; full hardware acceptance (8K AV1,
  `--mode full --extended`) after anything touching sync/timing, zero-copy,
  renderer, swapchain, or hwdec; `meson test -C build -t 2` for unit code.
- Per-phase commits of task-owned paths; no binaries/logs committed.

## Decisions / constraints

- Keep the D3D12 stack untouched: zero-copy D3D12VA decode, `--gpu-api=d3d12`
  / `--gpu-context=d3d12` opt-in, unchanged auto-probe order, single DIRECT
  queue. Enabling FFmpeg d3d12va *encode* is separate from decode and must
  not disturb it.
- Keep fully static `/MT` release; no VCRUNTIME/MSVCP imports.
- Do not chase: vdpau (both disable), videotoolbox (both disable), vfwcap
  (removed upstream), exact ipfs naming (gateway variants are equivalent).

## Open questions / stale-risk

- dxva2 is being phased out upstream; shinchiro's June build still exposes
  it. Decide whether the parity target includes it.
- vaapi on Windows is experimental; libva is the riskiest dependency to
  build natively. Optional.
- cuda/cuvid: nvdec/nvenc need only headers; cuvid filters need clang CUDA
  (`ff_cuda_llvm`) and the CUDA toolkit. Decide if a CUDA toolkit build dep
  is acceptable.
- openssl vs SChannel TLS: openssl is needed for rtmpe/rtmpte/ffrtmpcrypt
  parity; SChannel already covers https/tls.
- ANGLE build effort is high; it only matters for the legacy GL path.
- Reference moves: shinchiro releases are roughly weekly; re-run the parity
  dump when comparing against newer releases.

## Last verified

2026-08-03 (local build from 2026-08-03; reference release 20260610).
