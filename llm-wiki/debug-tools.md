# Debug tools

## Crash dumps

- For crash/debugging work, analyze the relevant available `.dmp` crash dumps with the Microsoft symbol server plus the local build PDB directory:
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

Root cause / source anchors:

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

An isolated diagnostic FFmpeg binary, built from a temporary copy of the
MPEG-2 translation unit, reserves the valid `last_pic` mapping before filling
I-picture parameters. It eliminates all 238 lookup warnings and makes all
1,798 frames byte-identical to D3D11VA. This validates the root cause; the
diagnostic change is **not integrated** into the production dependency or
mpv build. A production fix still needs maintained build-wrapper integration
and regression coverage for open GOPs, field pictures, and decoder resets.

Headless isolation recipe (after building both FFmpeg tools in the project
toolchain shell):

```powershell
build/subprojects/ffmpeg/ffmpeg.exe -nostdin -hwaccel d3d12va -hwaccel_output_format d3d12 -i <sample> -map 0:v:0 -an -sn -vf 'hwdownload,format=nv12,format=yuv420p' -fps_mode passthrough -f framemd5 <d3d12.md5>
```

Repeat with `-hwaccel d3d11va -hwaccel_output_format d3d11` and compare every
non-comment record. Downloads here are diagnostic readback only; native mpv
playback must retain its zero-copy contract. The profiling session had zero
drop/delayed/mistimed counters: presentation counters do not validate pixels.
`d3d12va-copy` uses the same decoder and is not an established workaround;
the user-confirmed workaround is `d3d11va-copy`.

Open / stale-risk: other GPUs and progressive/field-coded MPEG-2 variants
were not tested. Recheck the upstream allocator and MPEG-2 caller when updating
FFmpeg. No mpv playback, benchmark, or acceptance run was launched for this
investigation. Local hashes, readbacks, logs, and the experimental binary are
unversioned artifacts under `temp/`.
