# Windows x64 release build (D3D12 / D3D12VA)

This is the validated recipe for producing a portable Windows x64 mpv build
with native D3D12 video output (`vo=gpu-next --gpu-api=d3d12
--gpu-context=d3d12`) and D3D12VA hardware decoding (`--hwdec=d3d12va`).
Releases are built with it on this machine by default; the workflow
`.github/workflows/release-on-merge.yml` is the hand-dispatched fallback and
runs the same steps on a GitHub-hosted Windows runner.

## Source pinning

| Component | Source | Branch / revision |
| --- | --- | --- |
| mpv | `https://github.com/aufkrawall/mpv-d3d12` | `d3d12` (work), `master` (vanilla upstream) |
| libplacebo | `https://github.com/aufkrawall/libplacebo` | `d3d12`, checked out into `subprojects/libplacebo` (recursive submodules) |
| FFmpeg | GStreamer Meson port (`https://gitlab.freedesktop.org/gstreamer/meson-ports/ffmpeg.git`) | pinned `7cb50518315d038e0f8c585f9ea11195cbea7553` (`meson-9.0` @ 9.0.2) |
| libass | upstream | `master` |
| dav1d | upstream | `master` |
| shaderc | upstream | git-sync-deps, patched for Meson |
| spirv-cross, libjxl, aom | upstream | `main` |
| Vulkan-Loader | upstream | pinned `06830240f7a70599053f47b5f10af543e8c3daf6` (its `known_good.json` pins Vulkan-Headers `v1.4.358`; `main` now pins v1.4.372, which removed `VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME` and breaks FFmpeg's `hwcontext_vulkan.c`) |
| subrandr | `https://github.com/afishhh/subrandr` | `master` (Rust nightly) |
| expat, harfbuzz, libpng, zlib | Meson WrapDB | installed by `meson wrap install` |

Each project follows the same branch model: a `d3d12` work branch plus an
upstream-tracking `master` branch. In this repository, `d3d12` is the mpv
integration/release branch (rebased onto `master`, which tracks
`mpv-player/mpv`); libplacebo is pinned through `subprojects/libplacebo` from
`https://github.com/aufkrawall/libplacebo`, branch `d3d12`, which follows the
same `d3d12`/`master` layout. Private dev branches
(`private/*`) may be ahead; only changes merged into the release branches are
release candidates. When upstream moves, rebase the `d3d12` branch onto the
updated `master` (`git rebase master`); keeping the D3D12 changes on top of a
clean upstream base is what makes future upstream PRs small and reviewable.
The branch is rebased in batches rather than continuously: at the time of
writing it sits on mpv master `3138fc8eea` (2026-11-03) with a rebase onto
current upstream master pending, so a release build is not vanilla mpv from
today.

## Subproject checkouts

`subprojects/` holds independent git checkouts. The mpv tree ignores the whole
directory - only `subprojects/packagefiles/` is tracked - so a commit made
inside one of them is not part of this repository, and every checkout has its
own remotes:

| Checkout | Relationship |
| --- | --- |
| `libplacebo` | our fork: `origin` = `aufkrawall/libplacebo`, `upstream` = `videolan/libplacebo`; commit and push there normally |
| every other clone | upstream project only; there is no fork |

Rules:

- **A build refreshes branch-following checkouts for you.** `build-release.py`
  fast-forwards only checkouts whose effective revision follows a branch before
  configuring Meson, because CI clones from scratch and builds current branch
  heads. WRAP_FILES template pins are authoritative over stale on-disk drift;
  pinned checkouts such as vulkan-loader are not refreshed. Unknown manual edits
  refuse the update with a file list; only content-verified script-owned patches
  are reverted, and diverged local commits are left alone and named in the log.
  `--no-refresh-subprojects` keeps everything exactly as checked out. Fetching
  in an editor only moves remote-tracking refs - it does not update the working
  tree, which is why the build does the update.
  `.\TOOLS\dev-shell.ps1 ninja -C build ...` does not refresh anything.
- **Manual control stays available through `TOOLS/subproject-git.py`**, which knows every
  checkout: `status` (describe, dirty state, ahead/behind, push target),
  `fetch [name]`, `update [name]` (fast-forward only, refuses a dirty tree or a
  detached HEAD). A plain `git pull` inside the wrap-extracted directories does
  not work: those are not repositories at all - `git` there resolves to the mpv
  tree.
- **Pushes are guarded.** `guard` points every upstream clone's push URL at
  `subprojects/.local-forks/<name>.git`, a local bare mirror created on first
  push, so a stray `git push` - including the VS Code push button - lands in our
  own copy instead of `github.com/libass/libass`. Mirrors accept shallow pushes,
  so they hold the branch as pushed rather than full history.
- **Local-only edits** such as a `.gitignore` line go to the mirror with
  `TOOLS/subproject-git.py push <name>`. That push uses `--force-with-lease`
  against a dedicated `mirror` remote, because a rebase rewrites the branch and
  the mirror's old tip is no longer an ancestor; the VS Code push button cannot
  force, so it will refuse after a sync - use the helper for that step. A real
  upstream patch needs a fork you add yourself; never point `origin`'s push URL
  at an upstream project.
- **Do not sync a checkout that has local commits.** `guard` sets
  `pull.rebase=true` (the Windows system gitconfig defaults it to `false`, which
  would merge upstream into a local commit), but the VS Code sync ran a
  `pull --rebase` that finished without replaying the local commit at all while
  an explicit `git rebase <upstream>` on the same pair replayed it correctly.
  `update <name>` refuses a diverged branch instead, which is the safe path: it
  only ever fast-forwards.
- **Toggle editor noise cheaply:** the Meson wrap hash file, this fork's shims
  and generated headers are excluded through `.git/info/exclude`, which `guard`
  maintains as a marked block - never through a tracked `.gitignore`, because a
  `.gitignore` edit inside a clone is a patch against someone else's repository.
  Tracked modifications still show up on purpose: `ffmpeg`, `rubberband` and the
  `libjxl` submodules are patched by the build, so looking modified is their
  normal state.
- Most wrap declarations in `build-release.py` track branch heads
  (`revision = master`/`main`), so updating a checkout changes what the next
  build compiles; template-pinned revisions stay fixed. `build-inputs.txt`
  records immediate checkout revisions from root paths in `build.ninja` plus
  effective wrap hashes. Checkouts not referenced there and configure-time-only
  inputs are listed separately, and nested submodule revisions are not
  recursively recorded.

## Host requirements

* Visual Studio 18 Community/Build Tools with the C++ workload
  (`Microsoft.VisualStudio.Component.VC.Tools.x86.x64`) and Windows SDK
  `10.0.26100.0` (the script falls back to the newest installed SDK).
* LLVM with `clang-cl`, `lld-link`, `llvm-rc` (standalone `C:\Program Files\LLVM`
  or the VS Clang component).
* NASM (x86 assembly in FFmpeg, dav1d, aom).
* Rust **nightly** via rustup; the exact nightly is pinned in
  `rust-toolchain.toml` (subrandr uses the unstable `-Z unstable-options`
  Cargo flag). `rustup toolchain install` / `cargo` pick the pin up
  automatically.
* Python 3 (also needed by `TOOLS/publish-release.sh`, which reads the verdict
  of the acceptance report with it) with Meson >= 1.11 and Ninja. Meson 1.10 rejects the CMake-converted
  libjxl build files (`static_library(version:, soversion:)`), so pin Meson to
  the current release.
* Git for Windows (`sed` is needed by LuaJIT's configure step).
* Optional: `ccache` for faster incremental builds.

No admin rights are needed: NASM can be unpacked into `.tools\nasm`, Rust
installs per-user, and everything else lives inside the repository.

## Optimal toolchain per component

One clang-cl/lld-link toolchain is used for every C/C++ component; CMake and
Meson are only build-system drivers on top of it. This gives MSVC ABI
compatibility (needed for the Windows SDK, D3D12, and DXGI headers) while
keeping mpv's build system happy (`cl.exe` itself is not supported by mpv).

| Component | Build system | C/C++ compiler | Assembler | Linker | Notes |
| --- | --- | --- | --- | --- | --- |
| mpv | Meson | clang-cl | – | lld-link | `OBJC=clang-cl` required so Meson's CMake probes do not fall back to the GNU `clang` driver |
| libplacebo (D3D12 fork) | Meson | clang-cl | – | lld-link | `-Dlibplacebo:d3d12=enabled`; pinned branch |
| FFmpeg (Meson port) | Meson | clang-cl | NASM | lld-link | pinned `7cb5051…` (`meson-9.0` @ 9.0.2); GPL enabled |
| dav1d | Meson | clang-cl | NASM | lld-link | |
| aom | CMake (Meson cmake module) | clang-cl | NASM | lld-link | `BUILD_SHARED_LIBS=OFF` |
| shaderc / glslang / SPIRV-Tools | CMake | clang-cl | – | lld-link | patched generator expression; git-sync-deps |
| spirv-cross | CMake | clang-cl | – | lld-link | |
| Vulkan-Loader | CMake | clang-cl | – | lld-link | `UPDATE_DEPS=ON`; CMake linker flags normalized for Meson |
| libjxl | CMake | clang-cl | – | lld-link | `/MD` runtime to match Meson |
| libass | Meson | clang-cl | – | lld-link | |
| harfbuzz / freetype | Meson | clang-cl | – | lld-link | |
| LuaJIT | own build | clang-cl | – | lld-link | amalgam; needs `sed` |
| subrandr | Cargo (nightly, pinned in `rust-toolchain.toml`) | rustc | – | lld-link (`RUST_LD`) | `-Z unstable-options` |
| expat, libpng, zlib, lcms2, xxhash, libpsl, … | Meson wraps | clang-cl | – | lld-link | |

FFmpeg is pinned to a fixed commit of the GStreamer Meson port, not to a
moving branch. The existing `subprojects/ffmpeg` checkout is never refreshed
automatically, so incremental rebuilds do not recompile FFmpeg; the commit pin
keeps fresh clones and CI builds identical to the validated state. To bump
FFmpeg deliberately, set `MPV_FFMPEG_REVISION` to a new full commit id on
`meson-9.0` (or update the defaults in `build-release.py` and
`ci/build-win32.ps1`), re-validate, and commit the pin.

Assembly-heavy projects (FFmpeg, dav1d, aom) are significantly faster with
NASM; the build fails without it because hand-written x86 SIMD is enabled.

## Build pipeline

1. Detect and validate the toolchain (VS, SDK, LLVM, NASM, Rust, Meson, Ninja).
2. Load the MSVC environment via `vcvarsall.bat x64 -winsdk=10.0.26100.0`
   and prepend LLVM, NASM, Git `usr/bin`, cargo, and a working `python3` shim
   to `PATH`.
3. Set `CC=CXX=OBJC=OBJCXX=clang-cl`, `CC_LD=CXX_LD=RUST_LD=lld-link`,
   `WINDRES=llvm-rc`.
4. Pin `subprojects/libplacebo` to `aufkrawall/libplacebo:d3d12`, refresh the
   Meson wrap database, install the `expat`/`harfbuzz`/`libpng`/`zlib` wraps, download AMF
   headers, and write the wrap files plus Meson shims for the CMake-based
   subprojects (shaderc, spirv-cross, Vulkan-Loader, libjxl, aom, subrandr).
5. `meson setup build --wrap-mode=forcefallback -Ddefault_library=static`
   `-Db_vscrt=mt` (static CRT, see below) with the D3D11/D3D12/libplacebo/AMF/
   Vulkan/LuaJIT feature flags from `ci/build-win32.ps1`.
6. `ninja -C build mpv.exe mpv.com` (parallel; `-j` defaults to the core count,
   `ccache` is used automatically when installed).
7. Copy the `mpv-*.bat` launchers next to the binaries (the Vulkan loader is
   linked statically, so no `vulkan-1.dll` exists to copy).

## Incremental development shell

`ninja -C build mpv.exe mpv.com` does **not** work from an arbitrary shell,
and it fails in a place that does not name the cause: Meson recorded the
compiler and the librarian as bare program names (`clang-cl`, `lib`), so the
resource-compile and static-link steps report "The system cannot find the file
specified". Meson regeneration is worse - it dies inside a CMake subproject
with `CMAKE_ASM_NASM_COMPILER nasm is not a full path`, which reads like a
CMake problem. Load the project toolchain first:

```powershell
& .\TOOLS\enter-dev-shell.ps1
ninja -C build mpv.exe mpv.com
meson test -C build -t 30
```

`TOOLS/dev-shell.ps1` is the non-interactive counterpart, for running a single
command (and for scripts and agents):

```powershell
.\TOOLS\dev-shell.ps1 ninja -C build mpv.exe mpv.com
pwsh -NoProfile -File TOOLS/dev-shell.ps1 -- "meson test -C build -t 30"
```

Both import their environment from `python build-release.py --print-env`, so
the development loop runs in exactly the environment the release build uses -
there is one definition of the toolchain, not one per entry point. It loads
the VS 18 x64 developer shell, prepends LLVM, the local NASM, Rust's cargo and
the project tool shims, appends Git's `usr/bin` (for LuaJIT's `sed`), and sets
`CC=CXX=OBJC=OBJCXX=clang-cl`, `CC_LD=CXX_LD=RUST_LD=lld-link`,
`WINDRES=llvm-rc`, `SYSTEM_PROCESSOR=AMD64`, and
`MESON_RSP_THRESHOLD=30000`. The RSP threshold keeps NASM command lines below
Meson's response-file limit (NASM cannot parse Meson's quoted response files),
and `OBJC=clang-cl` keeps Meson's CMake probes from falling back to
MSBuild/`cl.exe`, which can hang subproject reconfiguration.
`enter-dev-shell.ps1` then fails fast with a clear message if any required
tool is missing. **Git's `usr/bin` is appended to the end of PATH, not
prepended**: it ships a coreutils `link.exe` that must not shadow the MSVC
linker (see "Lessons learned").

Meson 1.11 defaults to `debugoptimized` (assertions + `-O2`), which is what
the CI uses. **The CRT must be uniform**: the release pins `-Db_vscrt=mt`
and all CMake subproject shims use `CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`,
so every object is `/MT` and the resulting `mpv.exe` has no VCRUNTIME DLL
dependency (fully static portable build). Mixing `/MD` and `/MT` fails at the
final `lld-link` step with a `failifmismatch` `RuntimeLibrary` error. For
personal optimized builds use `--buildtype=release` on top of the `/MT`
setting; `debugoptimized` keeps assertions enabled like the CI build.

## Verification and acceptance

* `mpv.com --version` and the `--gpu-context=help`, `--gpu-api=help`,
  `--hwdec=help` lists must mention `d3d12` / `d3d12va`.
* `meson introspect build --features` must report `d3d12` and `d3d12va`
  enabled.
* Meson unit tests: `meson test -C build -t 30` (all registered tests).

  libxml2 registers its three shell tests (`xmllint shell`, `xmlcatalog
  shell`, `xmlcatalog shell SGML`) with the tool path as a plain string
  argument (`xmllint.full_path()`) instead of `depends:`, so meson does not
  know the tests need those executables. A subproject target nothing depends
  on is not in `all`, which is all `meson test` rebuilds, so the tools were
  missing and the tests failed with "No such file or directory". Both build
  entry points now build them explicitly (`build-release.py`
  `subproject_test_targets()`, `ci/build-win32.ps1`); they are test-only
  tools and are not part of the shipped binary. After a `meson setup --wipe`
  followed by a bare `ninja -C build mpv.exe mpv.com`, build them once with

  ```powershell
  ninja -C build subprojects/libxml2-<version>/xmllint.exe `
    subprojects/libxml2-<version>/xmlcatalog.exe
  ```
* WARP acceptance (no media assets required, CI gate):

  ```powershell
  meson devenv -C build python TOOLS/d3d12-acceptance.py `
    --mpv build/mpv.com --mode warp --extended --timeout 900 `
    --output build/d3d12-acceptance.json
  ```

* Hardware acceptance on the real GPU (see `TOOLS/d3d12-acceptance.py
  --help`). The functional cases use a desktop that is never shown, the timed
  benchmarks open normal windows and need an idle display.
* The tests must pass on a busy machine as well. After changes to the tests or the
  harness, check that with `TOOLS/stress-tests.py` (in the toolchain shell).

## Packaging and release

The portable package contains `mpv.exe`, `mpv.com`, `mpv-*.bat`, the shipped
configuration as `mpv\mpv.conf` (from `etc/mpv-d3d12.conf`) and the shipped key
bindings as `mpv\input.conf` (from `etc/input-d3d12.conf`; both are the vanilla
Windows global config layer, lowest priority, a user config in `%APPDATA%\mpv`
still overrides), the license texts (`LICENSE.GPL`, `LICENSE.GPL3`,
`LICENSE.LGPL`, `THIRD-PARTY-NOTICES.md`), and `build-inputs.txt` recording the revisions the
build actually consumed. No `vulkan-1.dll` is produced or shipped: the Vulkan
loader is linked statically (`vulkan-static`). Release tag schemes:

```text
v<MPV_VERSION>-merge.<UTC date yyyyMMdd>.<12-char commit>   # development build (prerelease when published)
v<MPV_VERSION>                                              # stable release (full, marked latest)
```

`MPV_VERSION` at the repo root is the single source; stable tags match it
exactly (current stable: `v0.42.0-d3d12-0.4`), and only `-merge.` tags publish
as prereleases. Locally, `build-release.py` produces the same zip under `dist/`.
Push tags explicitly by refspec (`git push origin refs/tags/<tag>`); the local
`backup/*`, `local-*` and old `-ci.` tags must never be pushed.

## Release procedure (default: built on this machine)

A tag-triggered Windows job bills roughly two hours of Actions minutes per
release (Windows runners bill double) and the account's included minutes run
out mid-month, so CI is off the critical path: the workflow has no `push`
trigger any more and starts only when dispatched by hand. The local run is the
default producer and enforces the same gates the `preflight` job used to.

1. Prepare the release commit on `d3d12`: `MPV_VERSION`, `CHANGELOG.md` and
   `RELEASE_NOTES`. Commit it.
2. Create the tag **before** building. `common/meson.build` bakes
   `git describe --tags --dirty --match v0.*` into `mpv.exe`, so the tag has to
   exist on the commit that is compiled or the binary reports something other
   than the release version:

   ```powershell
   git tag -a v0.42.0-d3d12-0.3 -m "Release 0.42.0-d3d12-0.3"
   ```

3. Build and verify in one run:

   ```powershell
   python build-release.py --release
   ```

   `--release` refuses anything but a clean tree whose `HEAD` is tagged exactly
   `v<MPV_VERSION>`, then builds, runs the Meson test suite, runs the WARP
   acceptance matrix, and packages `dist/mpv-windows-x86_64.zip` plus
   `dist/d3d12-acceptance.json` - the asset names and file set the workflow
   produces, so the publisher needs no special case. It cannot be combined with
   `--skip-setup`, `--skip-build` or `--no-package`: a release never pairs
   stale binaries with a tag. `ccache` makes a repeat run cheap.
4. Push the branch and the tag (nothing is triggered by it any more):

   ```powershell
   git push origin d3d12
   git push origin refs/tags/v0.42.0-d3d12-0.3
   ```

5. Publish with the same script the workflow uses:

   ```bash
   GH_REPO=aufkrawall/mpv-d3d12 TAG=v0.42.0-d3d12-0.3 \
     VERSION=0.42.0-d3d12-0.3 GITHUB_SHA=$(git rev-parse HEAD) \
     BUILD_HOST='a local Windows x64 machine' bash TOOLS/publish-release.sh
   ```

   `build-release.py --release` prints this command with the repository, tag and
   version filled in (override the repository with `MPV_RELEASE_REPO`).
   `BUILD_HOST` is the provenance line in the release notes; without it the
   notes would claim a GitHub-hosted runner that never built the archive.

## Fallback: building the release on GitHub

Dispatch `windows-release`
(`.github/workflows/release-on-merge.yml`, Actions -> Run workflow) by hand and
give it the release tag as its only input. It runs the same steps on a
GitHub-hosted Windows runner and publishes through the same script.

CI notes (2026-12-17):

- The workflow checks out `aufkrawall/libplacebo` with the read-only deploy key
  stored in the Actions secret `LIBPLACEBO_DEPLOY_KEY`
  (GITHUB_TOKEN is scoped to the mpv repo only). The deploy key is registered
  on `aufkrawall/libplacebo` as "mpv-d3d12 CI read-only". The key is only
  needed while that repository is private: once it is public, the step works
  over plain HTTPS and both the `ssh-key` input and the secret can be dropped.
  Until then, a fork of this repository cannot run the release workflow.
- `runs-on: windows-2025-vs2026` resolves to a GitHub-hosted image, so a
  dispatched run builds on GitHub infrastructure and bills Actions minutes
  (Windows runners bill 2x) - which is exactly why it is no longer the default.
  There is no self-hosted runner any more: the `mpv-d3d12-ci`
  registration (which carried the same label, so a queued build could land
  on the development PC whenever it happened to be online) was deleted on
  2026-12-20. Do not re-register one under a label this workflow requests; if a
  local fallback is ever wanted, give it its own label and select it explicitly
  with `runs-on: [self-hosted, <own-label>]`.
- The workflow redirects `git config --global` into a runner-local
  `GIT_CONFIG_GLOBAL` file, so a run never reads or writes a machine-wide git
  config.
- The workflow is three jobs with job-scoped permissions: the top level denies
  everything, `preflight` and `windows` get `contents: read`, and only
  `publish` gets `contents: write`. Every checkout sets
  `persist-credentials: false` (verified for the libplacebo deploy-key
  checkout: `submodules: recursive` completes inside the checkout step and no
  later step fetches that private repository). `preflight` fails in seconds
  when the tag and `MPV_VERSION` disagree (a mismatch would produce a binary
  that reports the wrong version). `windows` builds, runs the tests and the
  WARP acceptance matrix, packages the zip and uploads it together with
  `d3d12-acceptance.json` as the `release-assets` artifact (retained 30 days).
  `publish` is a short, separate job that checks out the publish script FIRST
  (actions/checkout removes an existing workspace's contents when .git is
  absent, so running it after the download would delete `dist/`), then
  downloads that artifact and runs
  `TOOLS/publish-release.sh`. All third-party actions are pinned to full
  commit SHAs (version tag in the trailing comment) and
  `.github/dependabot.yml` proposes updates weekly. Keep publishing there:
  the `v0.42.0-d3d12-0.2` build was green after 1 h 37 m and then failed with
  `403 Resource not accessible by integration` on `POST /releases`, even
  though the run's own `GITHUB_TOKEN Permissions` banner said
  `Contents: write`. The same call returns 201 from a fresh job, for the same
  tag.
- Recovering a failed publish. First try
  `gh run rerun <run-id> -R aufkrawall/mpv-d3d12 --job <database id of the publish job>`
  (take the id from `gh run view <run-id> -R aufkrawall/mpv-d3d12 --json jobs`,
  not the number in the browser URL); do not rebuild. The `-R` flag matters in
  this checkout: without it `gh` resolves the `upstream` remote
  (mpv-player/mpv) instead of this repository. When CI cannot run at all,
  publish from the run's artifact with the same script the job uses:

  ```bash
  gh run download <run-id> -R aufkrawall/mpv-d3d12 -n release-assets -D dist
  GH_REPO=aufkrawall/mpv-d3d12 TAG=v0.42.0-d3d12-0.2 \
    VERSION=0.42.0-d3d12-0.2 GITHUB_SHA=<tag commit> bash TOOLS/publish-release.sh
  ```

  `TOOLS/publish-release.sh` creates the release when the tag has none; when
  it exists, the script uploads the assets first (`--clobber`) and only then
  updates the title and notes (publishing a draft with `--draft=false` and
  moving Latest last, keeping the stable vs `-merge.` prerelease distinction),
  so an upload failure can never leave a published release without assets or
  move Latest prematurely, and re-running converges to the same state. A
  `gh release view` failure that is not "release not found" (auth/network)
  aborts instead of being treated as absence, which could create a duplicate
  release. The title and notes live in that script only,
  so a local recovery writes exactly what CI writes; the acceptance-test
  paragraph in the notes is only written when the report is actually attached.
- The compiler cache is real now, and it has to stay that way. `ccache` is
  wired through `CC`/`CXX` in `build-release.py` (which resolves the absolute
  path to `ccache.exe` itself; the job-level `CC`/`CXX` are plain `clang-cl`
  because Meson 1.11.2 silently drops a bare `ccache` prefix for clang-cl).
  The job restores and saves under a content/toolchain key
  (`windows-x64-clangcl-sdk26100-<hash of the workflow file, build-release.py,
  rust-toolchain.toml>`; the workflow file carries the LLVM/Meson/SDK pins and
  MPV_VERSION is deliberately excluded so a version bump does not force a cold
  cache) with the toolchain prefix as restore fallback, saves
  only on success, and does NOT pre-create `CCACHE_DIR` (an empty pre-created
  directory made the save falsely succeed while caching nothing; ccache
  creates the directory itself). After a successful build a stats gate parses
  `ccache --show-stats` and FAILS the job when ccache is missing or reports 0
  cacheable calls, so a build that never invoked ccache can no longer stay
  green (a genuinely cold first run still reports cacheable calls and
  correctly stays green). Until
  2026-12-20 none of this worked: `CC="ccache clang-cl"` is accepted by Meson
  1.11.2 but the wrapper is then dropped, so `build.ninja` invoked `clang-cl`
  directly, `.ccache` was never created, every restore said "Cache not found"
  and every save said "Path Validation Error: Path(s) ... do not exist, hence
  no cache is being saved" - as a warning, with a green job. The absolute path
  to `ccache.exe` is the form that survives into the compile rules. A full
  local build is 6294 objects / 0.87 GiB, so the 1 GiB cap holds a whole
  build; a clean rebuild of the same directory hits the cache.
- CI pins the verified local toolchain: Meson 1.11.2 and LLVM 22.1.8
  (2026-12-17). Meson 1.12 maps `cpp_std=c++11` to `/clang:-std=c++11` for
  clang-cl, which puts the VS 18 STL (14.52) into a C++11 mode it rejects
  (harfbuzz build failure); if Meson is ever upgraded, raise the affected
  subprojects' `cpp_std` (e.g. `-Dharfbuzz:cpp_std=c++17`). Wraps that
  materialize CMake-only trees must declare `method = cmake` (aom-cmake
  fix), otherwise `meson subprojects download` rejects them on fresh
  checkouts after cloning.

## Automated local release

```powershell
python build-release.py --jobs 16              # development build + zip in dist/
python build-release.py --release              # publishable release assets
```

The script (`build-release.py`) is the Python replacement for
`ci/build-win32.ps1`. It is idempotent: an existing `build/` directory is
reconfigured, not rebuilt from scratch, and `ccache` speeds up repeat builds.
If the compiler or launcher changes, the script warns that Meson keeps the
cached compiler and documents the one-time manual `meson setup --wipe build`
needed to pick it up; it never wipes the directory automatically.
Useful flags:

* `--release` — the release mode described under
  [Release procedure](#release-procedure-default-built-on-this-machine): tagged
  clean `HEAD` required, unit tests and WARP acceptance always run, assets
  packaged under the names the publisher expects.
* `--buildtype debugoptimized` — optimized local builds.
* `--update-subprojects` — refresh the pinned libplacebo checkout.
* `--skip-setup` / `--skip-build` — resume after an interrupted run (never
  allowed together with `--release`).
* `--acceptance` — run the WARP acceptance matrix after building.
* `--no-package` — skip the release zip.

## CI simulation (clean-clone gate)

`TOOLS/simulate-ci.ps1` replicates the workflow step by step against a fresh
shallow clone of a tag. `python build-release.py --release` already covers
build, tests, acceptance and packaging in the working tree; the simulator adds
the one thing that cannot be checked in-place - that a **fresh clone** of the
tag builds with a cold ccache - and it is how the fallback workflow's own steps
stay honest while they run rarely:

```powershell
pwsh -NoProfile -File TOOLS/simulate-ci.ps1 -Ref v0.42.0-d3d12-0.4
```

Steps: fresh clone -> preflight simulation (tag vs `MPV_VERSION`, merge tags
against the series before `-merge.`) plus a static lint of the workflow file
in the clone (publish step order, asset layout, packaging file-set parity with
the simulator) -> tool provisioning (NASM/ccache copied from `-ToolsSource`,
default the repo's own `.tools`) -> CI env vars + pin checks (meson 1.11.2,
clang-cl 22.1.8, rust nightly-2026-08-03) ->
`python build-release.py --no-package` inside Enter-VsDevShell with the LLVM
PATH prepend -> `meson test -C build -t 30` -> WARP acceptance with the
workflow's exact flags -> packaging zip with the workflow's file set (the lint
fails the run if the two packagers drift apart). Skipped by design:
`gh release create/upload` (the lint checks its step order and asset layout
statically) and actions/cache (ccache starts cold; cache content never changes
build output). The acceptance phase
opens real mpv windows on the desktop; use `-SkipAcceptance` to omit it.

Known deviations from the runner (accepted, output-neutral): Python 3.15
local vs 3.12 on the runner, VS Community vs runner image edition (same MSVC
14.52 toolset), local `-j` cpu count vs runner `-j 2`, ccache 4.13.6 from
`.tools` vs winget ccache. `fontconfig:pytest` runs locally (a stale
pytest.EXE sits in the Python314 user-scripts dir with no Python 3.14
interpreter installed) but is skipped on runners (no pytest there, build log
"Program pytest found: NO"; reference run 50300408452 was Ok 392 / Fail 0) -
it is allowlisted via `-KnownLocalOnlyTests` so it cannot false-fail a local
run. Logs land in `<SimRoot>\logs\`, the packaged zip in `<SimRoot>\release\`.

## Lessons learned

* **Publish from a short job, never from the tail of a long one.** Working
  theory, not established fact: a `GITHUB_TOKEN` that a long job materialised
  into `env:` at job start may stop being accepted after roughly an hour of
  job runtime. The evidence is circumstantial - the `v0.42.0-d3d12-0.2` build
  was green after 1 h 37 m and then got a plain
  `403 Resource not accessible by integration` from `POST /releases` although
  its permission banner still read `Contents: write`, while the same call
  returned 201 from a fresh job for the same tag; the exact token lifetime
  bound was never measured. The structural fix (a short publish job with a
  fresh token) does not depend on the theory being true. Verify such a claim
  with a throwaway workflow that calls the same endpoint and prints
  `x-accepted-github-permissions`; a fresh job answers 201 where the long job
  answers 403.
* **A job with zero steps, no runner and an eight-second duration is a billing
  refusal, not a workflow bug.** The run 50621410633 `publish` job ended that
  way, and the check-run annotation said it plainly: "The job was not started
  because recent account payments have failed or your spending limit needs to
  be increased." Read the annotation before touching YAML:

  ```bash
  gh api repos/<owner>/<repo>/commits/<sha>/check-runs \
    --jq '.check_runs[] | select(.name|test("publish")) | .output.annotations_url'
  gh api repos/<owner>/<repo>/check-runs/<job id>/annotations --jq '.[].message'
  ```

  While the repository is private its CI bills the account's Actions minutes
  (Windows runners at twice the rate), so the allowance can run out in the
  middle of a day's work: the build job starts because minutes were left, and
  the queued publish job is then refused. The build artifacts survive, so the
  release is still publishable with `TOOLS/publish-release.sh` without spending
  a minute. Next to the release zip, the run's logs and the job annotations are
  the only place where this shows up; nothing fails in the repository.
* **`OBJC=clang-cl` is mandatory.** Without it, Meson's CMake probe uses the
  GNU `clang` driver for Objective-C. The Ninja-generator probe then fails on
  `/machine:x64` and the MSBuild fallback can hang indefinitely.
* **Meson must be >= 1.11.** Meson 1.10 rejects the CMake-converted libjxl
  build files (`static_library(version:, soversion:)`).
* **Keep one CRT runtime.** Meson's `from_buildtype` default is `/MD(d)`, but
  the CMake shims build `/MT`; the final static link then aborts with a
  `RuntimeLibrary` mismatch. Pin `-Db_vscrt=mt` and use
  `MultiThreaded` (`/MT`) in every CMake subproject shim. libjxl was
  previously set to `MultiThreadedDLL` under the wrong assumption that Meson
  defaults to `/MD`; for the fully static release it must also be
  `MultiThreaded`.
* **Do not enable Control Flow Guard in mpv.exe.** Vulkan-Loader exports
  `/guard:cf` through a CMake INTERFACE target; Meson's CMake converter
  duplicates these flags into the final mpv link, which instruments the whole
  image with CFG. Windows then rejects LuaJIT's SEH longjmp-based error
  unwinding with fail-fast `0xC0000409` /
  `FAST_FAIL_INVALID_LONGJUMP_TARGET`, so any Lua script error crashes mpv.
  Strip `/guard:cf`, `/guard:ehcont`, and `/cetcompat` from the
  Vulkan-Loader CMakeLists (the build scripts do this automatically); keep
  `SYSTEM_PROCESSOR=AMD64` and the quoted `"${SYSTEM_PROCESSOR}"` fix as well.
* **Generate AOM's RTCD headers before their consumers.** AOM orders its
  libraries with `add_dependencies(<lib> aom_rtcd)`, but Meson's CMake
  converter keeps only dependencies on custom targets and drops these for the
  `aom_rtcd` OBJECT library. Parallel builds then compile AOM sources while
  `rtcd.pl` rewrites `config/*_rtcd.h`; the rewrite fails with
  `OSError: [Errno 22]` because clang-cl still has the previous header
  memory-mapped (or the compile misses the header entirely). The build
  scripts append a block to AOM's `CMakeLists.txt`
  (`build-release.py:patch_aom_rtcd_order`) that lists the generated headers
  as sources of every `aom_rtcd` dependent, which Meson turns into
  order-only dependencies; configure fails if no target depends on
  `aom_rtcd` any more.
* **`SYSTEM_PROCESSOR` can be unset in odd shells.** Vulkan-Loader's
  `loader/CMakeLists.txt` has `if(WIN32 AND ${SYSTEM_PROCESSOR} MATCHES
  "arm64")`; with an empty expansion CMake 4.x aborts with "Unknown
  arguments". Export `SYSTEM_PROCESSOR=AMD64` (and quote the variable) before
  configuring.
* **`python3` on Windows may be a dead Store alias.** Provide a real
  `python3.exe` earlier in `PATH` (the script creates one in `.tools\`). The
  shim is a copy of the running interpreter's launcher, so it is refreshed
  whenever it differs from it: a copy left over from an older Python fails
  with `0xC0000135` (STATUS_DLL_NOT_FOUND) in freetype's Meson setup.
* **A Python upgrade strands Meson.** `pip --user` installs `meson.exe` into
  the per-version `%APPDATA%\Python\PythonXY\Scripts`; after an upgrade the
  old launcher on PATH silently fails (`meson --version` prints nothing,
  `meson wrap update-db` exits 1). Reinstall Meson for the new Python and put
  its Scripts directory on PATH.
* **LuaJIT needs `sed`**; add Git for Windows `usr/bin` to `PATH`.
* **Git's `usr/bin` must not precede the MSVC toolset dirs on PATH.**
  rustc's MSVC tool lookup (`find-msvc-tools`) takes the *first* `link.exe`
  on PATH whenever a vcvars environment is active (`VCINSTALLDIR` is set).
  Git for Windows ships a coreutils `link.exe` in `usr\bin`; prepending that
  directory made every Rust build script link with `/usr/bin/link`, failing
  with `extra operand` (this broke the CI subrandr step and would have broken
  the next fresh local build too). Append `C:\Program Files\Git\usr\bin`
  *after* the VS toolchain dirs instead - `sed` stays discoverable from the
  later PATH entry. `build-release.py` and `TOOLS/enter-dev-shell.ps1` both
  enforce this and fail fast with a "PATH shadowing detected" error if
  `link.exe` ever resolves to Git's copy again. Each entry point first removes
  any inherited `C:\Program Files\Git\usr\bin` occurrence before appending one
  canonical copy; merely appending was insufficient when the user PATH already
  contained that directory near the front. The Python release entry point also
  selects the vcvars PATH key case-insensitively: current VS 18 emits lowercase
  `path`, and mistaking the inherited uppercase `PATH` for the imported value
  removes the MSVC tool directories altogether.
* **Non-admin builds work.** NASM is used from a local unzip, Rust installs
  per-user, and the VS dev environment is loaded per-process via vcvarsall.
* **Do not hand-delete the build directory.** If a clean slate is needed, use
  `meson setup --wipe build` instead.

## Performance notes

* Ninja and Cargo already parallelize across all logical CPUs by default;
  `build-release.py --jobs N` (default: core count) sets Ninja explicitly.
* Install `ccache` for fast incremental rebuilds (the scripts resolve
  `ccache.exe` to an absolute path automatically when it is available). Without
  it, every configuration or flag change recompiles the whole tree.
* Meson configuration is single-threaded by nature; acceptance/unit tests run
  serially for deterministic timing results.
* `-march=native` is deliberately not used (breaks release portability).
* LTO is an opt-in tradeoff, not part of the validated CI build: it slows the
  build and can interact badly with LuaJIT's hand-written VM and the CMake
  subprojects; validate thoroughly before enabling.
* The default `debugoptimized` buildtype keeps assertions (`-O2`) for
  validation; `--buildtype=release` strips them but produces a different,
  unvalidated binary.
