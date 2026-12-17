# Debug tools

## General rules

- Verify that a tool exists and runs before relying on it.
- Prefer discovery (`Get-Command`, `where.exe`, `command -v`, tool manifests, environment variables) over stale hardcoded paths.
- Do not mutate binaries, symbols, global debugger flags, registry/system settings, or persistent runtime configuration unless explicitly requested.
- When a preferred tool is unavailable, use a safe equivalent when practical and record the resulting coverage limitation.

## Tool/path resolution

For local tool discovery and environment configuration:

1. generated `debug-tool-manifest.json` (from `TOOLS/discover-debug-tools.ps1`)
2. local, uncommitted `tool-paths.env` (see [`tool-paths.example.env`](../tool-paths.example.env))
3. repository-local or pinned tool locations
4. shell discovery such as `Get-Command` or `where.exe`
5. documented project-specific known-good paths (table below)
6. safe system defaults/fallbacks

Run `TOOLS/discover-debug-tools.ps1` to detect installed Windows SDK, MSVC, LLVM, Sysinternals, and related tools without mutating environment or system state.
For extended binary-hardening inspection (`/DYNAMICBASE`, `/NXCOMPAT`, CFG, CET), embedded string scans, and Authenticode verification, see [`llm-wiki/debug-tools-security-audit.md`](debug-tools-security-audit.md).

## Crash dumps

- For crash/debugging work, analyze the relevant available `.dmp` crash dumps with the Microsoft symbol server plus the local build PDB directory (`%REPO_ROOT%` = local checkout root):
```
cdb -z crash.dmp -y "srv*;%REPO_ROOT%\build" -c ".ecxr; k; q"
```
The `srv*`-only path misses the local PDBs and produces incomplete stack traces.

A manually captured dump can lack an exception stream even while a thread is
in Windows Error Reporting. If `.ecxr` says there is no exception context,
inspect `~* k`, select the thread below `UnhandledExceptionFilter` /
`KiUserExceptionDispatcher`, then use `kn`, `.frame /r <hex-index>` and
`dv /t` to recover its application frames and locals. The 2026-10-30 range
hook dump showed `pl_dispatch_finish` with `sh == NULL` on the VO thread,
called by `render_frame_cached` PRE; the main thread was only waiting.
Do not infer a deadlock from that main-thread wait or from `!analyze -hang`
when it reports missing/mismatched Windows symbols. Verified with local PDBs
on 2026-10-30; see `display-color.md` for the hook fix and regression coverage.

## Installed tools

| Tool | Purpose | Installed/default path |
| --- | --- | --- |
| `cdb.exe` | Command-line `.dmp` debugging and stack inspection | `C:\Program Files\Windows Kits\10\Debuggers\x64\cdb.exe` |
| `windbg.exe` | Interactive `.dmp` debugging | `C:\Program Files\Windows Kits\10\Debuggers\x64\windbg.exe` |
| `procdump.exe` | Capture process dumps | `%LOCALAPPDATA%\Microsoft\WinGet\Packages\Microsoft.Sysinternals.Suite_*\procdump.exe` |
| `procmon.exe` / `procexp.exe` | Trace/inspect process, registry, file, handle activity | Sysinternals suite (WinGet path above) |
| `dumpbin.exe` | PE/COFF imports/exports/sections/disassembly | `C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.51.36231\bin\Hostx64\x64\dumpbin.exe` |
| `llvm-readobj.exe` | COFF imports/exports/headers (reliable on clang-cl objects) | `C:\Program Files\LLVM\bin\llvm-readobj.exe` |
| `llvm-objdump.exe` | Disassemble/inspect objects and binaries | `C:\Program Files\LLVM\bin\llvm-objdump.exe` |
| `llvm-strings.exe` | Extract printable strings from `.o`/`.dll` | `C:\Program Files\LLVM\bin\llvm-strings.exe` |
| `ffmpeg.exe` / `ffprobe.exe` | Media conversion/inspection helpers | built on demand: `ninja -C build subprojects/ffmpeg/ffmpeg.exe` |

## mpv / D3D12 diagnostics

- Runtime logs: `--log-file=<path> --msg-level=all=debug`, or targeted levels such as
  `vo/gpu-next=trace`, `vo/gpu-next/d3d12=trace`, `vo/gpu-next/d3d12/libplacebo=debug`,
  `vo/gpu/d3d12=debug`, `vd=info`, `hwdec=info`.
- Acceptance runs write per-case logs under `build/d3d12-acceptance-logs/` and a JSON report at
  `build/d3d12-acceptance.json`; check `exit_code`, `missing_required`, and `forbidden_hits` first.
- D3D12 renderer options that change observable behavior: `--d3d12-adapter`, `--d3d12-warp`,
  `--d3d12-feature-level`, `--d3d12-sync-interval` (0-4), `--d3d12-output-format`,
  `--d3d12-output-csp`, `--d3d12-output-mode`.
- Hardware decoding: `--hwdec=d3d12va` (native zero-copy, same device as renderer) versus
  `--hwdec=d3d12va-copy` (separate copy fallback). `--hwdec=help` lists both.
- Device removal/hang: search the log for `DXGI_ERROR_DEVICE_*` / `Device removed`; then use a dump
  (procdump/cdb) and GPU fault diagnostics rather than guessing from the HRESULT alone.
- Verify a fully static release binary: `llvm-readobj --coff-imports build/mpv.exe` must not list
  VCRUNTIME/MSVCP DLLs (only Windows system DLLs plus `vulkan-1.dll`).

## Typical failure signatures

- `lld-link: error: /failifmismatch: mismatch detected for 'RuntimeLibrary'` -> CRT mismatch;
  build with `-Db_vscrt=mt` and `MultiThreaded` CMake shims (see `DOCS/release-build.md`).
- Exit code `0xC0000409` (`STATUS_STACK_BUFFER_OVERRUN` / fail-fast) during D3D12 init -> likely an
  assertion/abort in mpv or libplacebo; reproduce with `--msg-level=vo/gpu-next/d3d12=trace` and
  capture a dump. Inspect the actual assertion and current `log/recent.md` before attributing it
  to a historical startup failure.

## MPEG-2 open-GOP corruption in FFmpeg D3D12VA

Confirmed 2026-10-31 on the supplied 1920x1080 top-first interlaced MPEG-2
Main / 30000/1001 sample and the local NVIDIA GPU. Standalone FFmpeg linked
against the same dependencies as mpv reproduces block corruption without
mpv, libplacebo rendering, or deinterlacing. D3D12VA and D3D11VA downloaded
frame checksums differ on 238 of 1,798 output frames; FFmpeg reports exactly
238 `Could not get surface index. Using 0 instead.` warnings. Initial sparse
sampling missed the affected B pictures; compare the complete stream.

Root cause in the unpatched decoder / source anchors:

- `subprojects/ffmpeg/libavcodec/d3d12va_mpeg2.c:d3d12va_mpeg2_start_frame`
  clears `used_mask` before filling the picture parameters.
- `subprojects/ffmpeg/libavcodec/dxva2_mpeg2.c:ff_dxva2_mpeg2_fill_picture_parameters`
  does not register a forward reference for an I picture.
- `subprojects/ffmpeg/libavcodec/d3d12va_decode.c:ff_d3d12va_get_surface_index`
  allocates a new current surface in the first unmarked table slot. An I
  picture can overwrite the mapping of the preceding anchor, although
  open-GOP B pictures decoded afterward still need that anchor. Their lookup
  falls back to index zero, submitting the wrong motion-compensation reference.
- `subprojects/ffmpeg/libavcodec/mpeg12dec.c:mpeg_decode_gop` reports
  `closed_gop=0 broken_link=0` for this fixture. The upstream FFmpeg master
  versions of the allocator and MPEG-2 start path inspected on 2026-10-31
  retain the same relevant logic; this is not a local renderer change.

Reserving the valid `last_pic` mapping before filling I-picture parameters
eliminated all 238 lookup warnings and made all 1,798 frames byte-identical
to D3D11VA in the isolated diagnostic build. The maintained fix now lives in
`build-release.py:patch_ffmpeg_d3d12_mpeg2`, applied through
`prepare_ffmpeg_d3d12_mpeg2` after FFmpeg download and on `--skip-setup` builds.
`ci/build-win32.ps1` invokes the same helper. It is idempotent and rejects
changed/ambiguous patch anchors rather than silently leaving the bug unfixed.
The generated FFmpeg checkout remains unversioned; the source patch is owned
by the build wrapper. `--print-env` continues to perform no source patching.

The previous picture is reserved only for I pictures and only when it is a
real D3D12 picture, excluding missing/dummy/software references. Shared FFmpeg
surface-index allocation, other codecs, output quality, and the native
zero-copy rendering contract are unchanged.

Focused regression coverage:

- `test/ffmpeg_d3d12_mpeg2.c` includes the actual patched FFmpeg MPEG-2
  translation unit and links the real parameter helper/surface-index allocator.
  Fake COM pointers are compared only; the test creates no device and submits
  no GPU work. It covers every previous-reference slot, consecutive open-GOP
  B pictures, anchor replacement/resource reuse, both field orders, a second
  field referencing its own surface, missing/dummy/software references, and
  decoder picture reset with stale table entries. Registered as
  `ffmpeg-d3d12-mpeg2` when the in-tree FFmpeg dependency is used.
- `test/test_ffmpeg_patches.py` checks repeat application and rejection of
  missing/duplicated anchors or a modified patch; Meson name
  `ffmpeg-source-patches`.

Verified 2026-10-31: mpv.exe/mpv.com incremental build succeeded; both focused
Meson tests passed. Recompiling the CPU regression against the unpatched
MPEG-2 source fails at the old anchor's evicted slot (negative control).
The integrated FFmpeg fix matches D3D11VA byte-for-byte on all 1,798 supplied
clip frames, 90-frame progressive open and closed GOP fixtures, and a 120-frame
decode starting after a seek to 15 seconds. No missing-reference warnings
remain. The CPU field-picture cases establish parameter/reference bookkeeping,
not hardware validation of separately field-coded bitstreams.

Headless isolation recipe (after building both FFmpeg tools in the project
toolchain shell):

```powershell
build/subprojects/ffmpeg/ffmpeg.exe -nostdin -hwaccel d3d12va -hwaccel_output_format d3d12 -i <sample> -map 0:v:0 -an -sn -vf 'hwdownload,format=nv12,format=yuv420p' -fps_mode passthrough -f framemd5 <d3d12.md5>
```

Repeat with `-hwaccel d3d11va -hwaccel_output_format d3d11` and compare every
non-comment record. Downloads here are diagnostic readback only; native mpv
playback must retain its zero-copy contract. The profiling session had zero
drop/delayed/mistimed counters: presentation counters do not validate pixels.
Before the fix, `d3d12va-copy` uses the same faulty decoder and does not address
this cause; the user-confirmed clean comparison is `d3d11va-copy`.

Open / stale-risk: other GPUs and hardware decoding of separately field-coded
MPEG-2 pictures still need validation. Recheck the upstream allocator and
MPEG-2 caller when updating FFmpeg. No mpv playback, benchmark, or acceptance
run was launched for this investigation. Local hashes, readbacks, logs, and
diagnostic binaries are unversioned artifacts under `temp/`.

## AV1 reference-only slot leak in FFmpeg D3D12VA (AMD RDNA4)

Confirmed 2026-10-31 on an AMD Radeon RX 9070 XT (driver 32.0.32015.12012) with
a supplied 3840x2160 120 fps AV1 Main 10-bit full-range capture (single 4K
tile, P-frames only). The driver reports
`D3D12_VIDEO_DECODE_CONFIGURATION_FLAG_REFERENCE_ONLY_ALLOCATIONS_REQUIRED` for
this configuration, so FFmpeg decodes into reference-only copies. Our FFmpeg
(`ff59522`, 8.1.2) produced frames 0-8 correctly, then 218 of 227 frames
differed from software decoding and decoding aborted with
`No space for new Reference frame!` (mpv's software fallback inferred from the
user report, not observed in a log). D3D11VA
on the same GPU matched dav1d byte-for-byte; the bitstream is valid. Upstream
FFmpeg 7.1.1's D3D12VA fails differently on the first frame.

Root cause: `subprojects/ffmpeg/libavcodec/d3d12va_decode.c:get_reference_only_resource`
did not reuse the slot already mapped to a recycled output surface, so the
frame pool's surface reuse created a second slot for the same output resource;
`prepare_reference_only_resources` could then resolve a stale copy (corruption)
and the leaked slots exhausted the pool. The loops also ignored the extra
`max_num_ref + 1` slot that covers the current frame before the previous
frame's slots are released. Fixed upstream in FFmpeg `bcd2c69e08`
(2026-06-26, not on `release/8.1`).

`build-release.py:patch_ffmpeg_d3d12_reference_only` backports exactly that
commit (four hunks, all-or-nothing, rejects drift); `prepare_ffmpeg_d3d12_reference_only`
runs next to the MPEG-2 patch on fresh and `--skip-setup` builds and in
`ci/build-win32.ps1`. Drop it once the FFmpeg pin contains the upstream commit.

Regression coverage: `test/ffmpeg_d3d12_reference_only.c` compiles the real
`d3d12va_decode.c` with a fake device (libavcodec include paths only, so its
symbols are not linked twice) and runs 600 frames of AV1-like references
(8 map slots, rotating refresh, keyframes) with a LIFO-recycled output pool
and a display delay; every reference must resolve to a copy holding its
picture. Against the unpatched source it fails at frame 9 with the pool
exhausted; patched it passes with 9 allocations. `test_ffmpeg_patches.py`
covers the text patch. Meson names `ffmpeg-d3d12-reference-only`,
`ffmpeg-source-patches`.

Verified 2026-10-31 with the patched `build/subprojects/ffmpeg/ffmpeg.exe`
(`-hwaccel d3d12va`, `-pix_fmt yuv420p10le -f framemd5`): 2,400 frames from the
start and 1,200 frames after `-ss 600` are byte-identical to software and
D3D11VA, with no warnings. Open: mpv playback on the AMD system (user-run).
Drivers that do not report reference-only allocations for a configuration
never take this path; which other GPUs/codecs report it is unverified.
