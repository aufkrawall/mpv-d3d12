# Third-Party Notices

This archive contains `mpv.exe` / `mpv.com` built from the
[aufkrawall/mpv-d3d12](https://github.com/aufkrawall/mpv-d3d12) fork of
[mpv](https://github.com/mpv-player/mpv), statically linked against the
components listed below.

## License of this distribution

- **mpv (this fork):** GPL-2.0-or-later — see `LICENSE.GPL` (and `LICENSE.LGPL`
  for the LGPL-licensed parts of mpv).
- **FFmpeg** is built with `gpl=enabled` and `version3=enabled`, and **x265**
  and **rubberband** (both GPL-2.0-or-later) are linked in. The combined
  binary is therefore effectively **GPL-3.0-or-later** — see `LICENSE.GPL3`.
- **libplacebo** (statically linked) is LGPL-2.1-or-later — see `LICENSE.LGPL`.
- **srt** and **subrandr** are MPL-2.0 (file-level copyleft).
- All other components are permissively licensed (MIT/BSD/ISC/Apache-2.0/
  zlib/libpng/IJG/public domain) as listed below.

## Source availability

Corresponding source for this binary is available from the public
repositories and build automation:

- mpv fork: <https://github.com/aufkrawall/mpv-d3d12> (branch `d3d12`)
- libplacebo fork: <https://github.com/aufkrawall/libplacebo> (branch `d3d12`)
- `build-release.py` in the mpv fork reproduces this build and pins the FFmpeg
  meson-port commit, the Vulkan-Loader commit, the nv-codec-headers, oneVPL,
  rubberband and srt tags, and the FFmpeg and AOM source patches. The remaining
  wrap subprojects (`libass`, `dav1d`, `aom`, `libjxl`, `spirv-cross`) follow
  their upstream branches at build time, and `libplacebo` follows the fork's
  `d3d12` branch. Because those are branch heads, the archive carries
  `build-inputs.txt`, which records immediate checkout revisions and effective
  wrap-file hashes. Checkouts not referenced by `build.ninja` and
  configure-time-only inputs are listed separately; nested submodule revisions
  are not recursively recorded. `mpv --version` additionally reports the mpv
  and libplacebo revisions the binary itself was built from.

## Components linked into mpv.exe

Licenses verified against the local `LICENSE`/`COPYING` files of each
component (in `subprojects/`).

| Component | License | Upstream |
| --- | --- | --- |
| FFmpeg (GStreamer meson port, `gpl=enabled`, `version3=enabled`) | GPL-3.0-or-later (LGPL-2.1+ default) | gitlab.freedesktop.org/gstreamer/meson-ports/ffmpeg |
| libplacebo (D3D12 fork) | LGPL-2.1-or-later | code.videolan.org/videolan/libplacebo |
| x265 | GPL-2.0-or-later (commercial license available) | github.com/videolan/x265 |
| rubberband | GPL-2.0-or-later | github.com/breakfastquay/rubberband |
| srt | MPL-2.0 | github.com/Haivision/srt |
| subrandr | MPL-2.0 | vendored subtitle renderer |
| dav1d | BSD-2-Clause | code.videolan.org/videolan/dav1d |
| aom | BSD-2-Clause + AOM Patent License 1.0 | aomedia.googlesource.com/aom |
| oneVPL (libvpl) | MIT | github.com/oneapi-src/oneVPL |
| libjxl (+ brotli MIT, highway Apache-2.0) | BSD-3-Clause | github.com/libjxl/libjxl |
| opus | BSD-3-Clause + royalty-free patent grants | opus-codec.org |
| libwebp (+ sharpyuv) | BSD-3-Clause | chromium.googlesource.com/webm/libwebp |
| libxml2 | MIT | gitlab.gnome.org/GNOME/libxml2 |
| libmysofa | BSD-3-Clause | github.com/hoene/libmysofa |
| openal-soft | LGPL-2.0-or-later | github.com/kcat/openal-soft |
| libass | ISC | github.com/libass/libass |
| freetype | FTL (BSD-style) or GPL-2.0-or-later (dual); GPL applies here | freetype.org |
| fribidi | LGPL-2.1-or-later | github.com/fribidi/fribidi |
| lcms2 | MIT | github.com/mm2/Little-CMS |
| harfbuzz | MIT | github.com/harfbuzz/harfbuzz |
| libpng | libpng License v2 (zlib-style) | github.com/pnggroup/libpng |
| zlib | zlib License | zlib.net |
| shaderc (+ glslang, SPIRV-Tools) | Apache-2.0 (glslang multi-license) | github.com/google/shaderc |
| spirv-cross | Apache-2.0 (MIT/BSD exceptions) | github.com/KhronosGroup/SPIRV-Cross |
| Vulkan-Loader | Apache-2.0 | github.com/KhronosGroup/Vulkan-Loader |
| LuaJIT | MIT | luajit.org |
| mujs | ISC | github.com/ArtifexSoftware/mujs |
| curl (+ libssh2 BSD-3-Clause, nghttp2 MIT) | curl License (MIT/X-style) | github.com/curl/curl |
| libjpeg-turbo | IJG License + BSD-3-Clause | github.com/libjpeg-turbo/libjpeg-turbo |
| xxHash | BSD-2-Clause | github.com/Cyan4973/xxHash |
| uchardet | MPL-1.1 / GPL-2.0+ / LGPL-2.1+ (tri-license) | freedesktop.org/software/uchardet |
| libunibreak | zlib License | github.com/adah1972/libunibreak |
| dlfcn-win32 | MIT | github.com/dlfcn-win32/dlfcn-win32 |
| proxy-libintl | LGPL-2.0-or-later | github.com/frida/proxy-libintl |
| win-iconv | public domain | github.com/win-iconv/win-iconv |
| bzip2 | BSD-style (4-clause) | sourceware.org/bzip2 |
| xz / liblzma | public domain | tukaani.org/xz |
| zstd | BSD-3-Clause | github.com/facebook/zstd |
| fmt | MIT | github.com/fmtlib/fmt |
| amf-headers, ff-nvcodec-headers (compile-time only) | MIT | github.com/FFmpeg/nv-codec-headers, GPUOpen AMF |

Additional wrap sources exist under `subprojects/` but are not linked into
`mpv.exe` (e.g. fontconfig, flac, SDL2, SvtAv1Enc, zimg, wayland/x11 backends);
their licenses are available from their respective upstream projects.

## Runtime-loaded frame-generation model (not linked into mpv.exe)

The optional `--frame-gen=rife` path loads an external RIFE 4.25 model file at
runtime; mpv never embeds, downloads, or distributes weights. The model
weights are third-party material:

- **RIFE 4.25 (Real-Time Intermediate Flow Estimation for Video Frame
  Interpolation)** — MIT License, Copyright (c) Megvii Inc.
  Upstream: <https://github.com/hzwer/ECCV2022-RIFE>
- Model file the converted blob was built from:
  <https://huggingface.co/mlx-community/RIFE-4.25> (`model.safetensors`)

Upstream MIT License text:

```
MIT License

Copyright  (c)  Megvii  Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
