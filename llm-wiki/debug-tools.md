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
