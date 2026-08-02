# Recent log

Newest first. Archive old entries when this file grows too long.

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
