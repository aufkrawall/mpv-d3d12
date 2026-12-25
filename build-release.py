#!/usr/bin/env python3
"""Build a Windows x64 mpv release with D3D12 / D3D12VA support.

This script automates the validated release path. Local builds are the default
release producer; ``.github/workflows/release-on-merge.yml`` is the
hand-dispatched fallback and runs the same steps on a GitHub-hosted Windows
runner:

* clang-cl / lld-link / llvm-rc against the Visual Studio 18 toolchain and
  Windows SDK 10.0.26100.0;
* NASM for the x86 assembly in FFmpeg/dav1d/aom;
* Rust nightly for the subrandr subtitle renderer;
* the dedicated ``aufkrawall/libplacebo`` ``d3d12`` branch pinned into
  ``subprojects/libplacebo`` (override with ``MPV_LIBPLACEBO_REPO`` /
  ``MPV_LIBPLACEBO_BRANCH``);
* the Meson subproject graph (FFmpeg meson-8.1 port pinned to a fixed commit,
  libass, shaderc, spirv-cross, Vulkan-Loader, libjxl, aom, LuaJIT, ...);
* WARP acceptance and packaging into a portable zip.

Usage::

    python build-release.py [--jobs N] [--buildtype debugoptimized] [--acceptance]
    python build-release.py --release        # publishable assets for the tagged HEAD

For the incremental development loop, load the same toolchain environment into
a shell instead of re-running the whole script::

    . TOOLS/dev-shell.ps1          # then plain ninja / meson test work
    TOOLS/dev-shell.ps1 ninja -C build mpv.exe mpv.com

That helper reads ``python build-release.py --print-env``, so there is exactly
one definition of the toolchain environment.

Optimizations over ``ci/build-win32.ps1``:

* detects and validates the whole toolchain up front with actionable errors;
* reuses an existing Meson build directory (no full re-setup on resume);
* uses ``ccache`` automatically when available;
* parallel ``ninja`` with an explicit job count;
* verifies the D3D12/D3D12VA features in the produced binary;
* packages a versioned release zip.
"""

from __future__ import annotations

import argparse
import datetime as _dt
import filecmp
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request
import zipfile


ROOT = Path(__file__).resolve().parent
SUBPROJECTS = ROOT / "subprojects"
TOOLS_DIR = ROOT / ".tools"
BUILD_DIR = ROOT / "build"
DIST_DIR = ROOT / "dist"

VS_REQUIRED_PACKAGE = "Microsoft.VisualStudio.Component.VC.Tools.x86.x64"
WINSDK_VERSION = "10.0.26100.0"
AMF_VERSION = "1.5.3"
# Digest of the release asset AMF-headers-v<version>.tar.gz, as published by
# `gh api repos/GPUOpen-LibrariesAndSDKs/AMF/releases/tags/v<version>`.
AMF_SHA256 = "0f521ad98041f8001147cded4a660127f18b1c27a801a5cd691bda1fa48381be"
FFMPEG_REVISION = os.environ.get(
    "MPV_FFMPEG_REVISION", "7cb50518315d038e0f8c585f9ea11195cbea7553"
)
# Default is the validated meson-9.0 tip (FFmpeg 9.0.2, 2026-10-20). Branch
# names remain allowed for explicit, deliberate bumps.
ALLOWED_FFMPEG_REVISIONS = (
    "7cb50518315d038e0f8c585f9ea11195cbea7553",
    "ff59522f2ef9058d67925373982c7b674a0f1fe9",
    "meson-6.1",
    "meson-7.0",
    "meson-7.1",
    "meson-8.0",
    "meson-8.1",
    "meson-9.0",
)
# libplacebo source pin; environment overrides remain available for local
# experiments and deliberate validation of another fork or branch.
LIBPLACEBO_REPO = os.environ.get(
    "MPV_LIBPLACEBO_REPO", "https://github.com/aufkrawall/libplacebo.git"
)
LIBPLACEBO_BRANCH = os.environ.get("MPV_LIBPLACEBO_BRANCH", "d3d12")
# Repository a --release build is published to; TOOLS/publish-release.sh takes
# it as GH_REPO, and --release prints the ready-to-run publish command.
RELEASE_REPO = os.environ.get("MPV_RELEASE_REPO", "aufkrawall/mpv-d3d12")
# One tag regex, shared with .github/workflows/release-on-merge.yml (bash and
# step) and TOOLS/simulate-ci.ps1; test/test_release_workflow.py asserts they
# stay identical.
RELEASE_TAG_PATTERN = r"^v[0-9A-Za-z][0-9A-Za-z._-]*$"


# Progress goes to stdout for a normal build; --print-env redirects it to
# stderr so stdout stays a clean KEY=VALUE stream for the calling shell.
LOG_STREAM = sys.stdout


def log(msg: str) -> None:
    print(f"[release] {msg}", file=LOG_STREAM, flush=True)


def err(msg: str) -> None:
    print(f"[release] ERROR: {msg}", file=sys.stderr, flush=True)


def run(args, env=None, cwd=None, check=True, stream=True) -> subprocess.CompletedProcess:
    if stream:
        return subprocess.run(args, env=env, cwd=cwd, check=check)
    return subprocess.run(
        args,
        env=env,
        cwd=cwd,
        check=check,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def write_if_changed(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists() and path.read_text(encoding="utf-8") == content:
        return
    path.write_text(content, encoding="utf-8", newline="\n")
    log(f"wrote {path.relative_to(ROOT)}")


def patch_ffmpeg_d3d12_reference_query(text: str) -> str:
    """Keep CUSTOM deinterlacing's reference query enabled by a real SDK probe."""
    marker = "# Probe D3D12 video-processing reference requirements."
    anchor = "tmpconfig_h = configure_file(configuration: conf, output: 'tmpconfig.h')\n"
    if anchor not in text:
        raise RuntimeError("FFmpeg Meson reference-query probe anchor is missing")
    probe = """# Probe D3D12 video-processing reference requirements.
if host_machine.system() == 'windows'
  conf.set10('d3d12_video_process_reference_info', cc.compiles('''
    #include <windows.h>
    #include <d3d12video.h>
    int main(void) {
      D3D12_FEATURE_DATA_VIDEO_PROCESS_REFERENCE_INFO info = {0};
      info.DeinterlaceMode = D3D12_VIDEO_PROCESS_DEINTERLACE_FLAG_CUSTOM;
      return (int)info.PastFrames;
    }
  ''', name: 'D3D12 video process reference info'))
endif

"""
    if marker in text and probe not in text:
        raise RuntimeError("FFmpeg Meson reference-query probe changed unexpectedly")
    return text.replace(probe, "").replace(anchor, probe + anchor, 1)


def patch_ffmpeg_d3d12_mpeg2(text: str) -> str:
    """Reserve the previous MPEG-2 anchor across open-GOP I pictures."""
    anchor = (
        "    ctx->used_mask = 0;\n\n"
        "    ff_dxva2_mpeg2_fill_picture_parameters(avctx, (AVDXVAContext *)ctx, &ctx_pic->pp);\n"
    )
    replacement = (
        "    ctx->used_mask = 0;\n\n"
        "    // Open-GOP B pictures decoded after this I picture can still need\n"
        "    // the previous anchor. Reserve its slot before allocating the output.\n"
        "    if (s->pict_type == AV_PICTURE_TYPE_I && s->last_pic.ptr &&\n"
        "        !s->last_pic.ptr->dummy && s->last_pic.ptr->f->format == AV_PIX_FMT_D3D12)\n"
        "        ff_d3d12va_get_surface_index(avctx, ctx, s->last_pic.ptr->f, 0);\n\n"
        "    ff_dxva2_mpeg2_fill_picture_parameters(avctx, (AVDXVAContext *)ctx, &ctx_pic->pp);\n"
    )
    if text.count(replacement) == 1 and anchor not in text:
        return text
    if text.count(anchor) != 1 or "// Open-GOP B pictures" in text:
        raise RuntimeError("FFmpeg D3D12VA MPEG-2 reference patch anchor changed")
    return text.replace(anchor, replacement, 1)


def prepare_ffmpeg_d3d12_mpeg2() -> None:
    source = SUBPROJECTS / "ffmpeg/libavcodec/d3d12va_mpeg2.c"
    if source.is_file():
        write_if_changed(source, patch_ffmpeg_d3d12_mpeg2(source.read_text(encoding="utf-8")))
    elif (SUBPROJECTS / "ffmpeg").is_dir():
        raise RuntimeError(
            "FFmpeg checkout exists but libavcodec/d3d12va_mpeg2.c is missing; "
            "the maintained MPEG-2 patch cannot be applied"
        )


# Backport of upstream FFmpeg bcd2c69e08 ("avcodec/d3d12va: fix reference-only
# resource pool exhaustion"), which is not on release/8.1. Drivers that require
# REFERENCE_ONLY allocations (AMD RDNA4 for AV1) got a second slot whenever the
# frame pool recycled an output surface: later frames could resolve a stale
# reference copy (corrupted pictures) and the leaked slots ended decoding with
# "No space for new Reference frame!".
FFMPEG_D3D12_REFERENCE_ONLY_HUNKS = (
    (
        "    // find unused resource\n"
        "    for (i = 0; i < ctx->max_num_ref; i++) {\n"
        "        if (!reference_only_map[i].used && reference_only_map[i].resource != NULL) {\n",
        "    // Reuse the slot already mapped to this output resource. Output surfaces are\n"
        "    // recycled by the frame pool, so without this the same output_resource would\n"
        "    // be assigned a new slot every time it is reused, leaking slots until the\n"
        "    // pool is exhausted.\n"
        "    for (i = 0; i < ctx->max_num_ref + 1; i++) {\n"
        "        if (reference_only_map[i].resource != NULL &&\n"
        "            reference_only_map[i].output_resource == output_resource) {\n"
        "            reference_only_map[i].used = 1;\n"
        "            return reference_only_map[i].resource;\n"
        "        }\n"
        "    }\n"
        "\n"
        "    // Find an unused resource.\n"
        "    for (i = 0; i < ctx->max_num_ref + 1; i++) {\n"
        "        if (!reference_only_map[i].used && reference_only_map[i].resource != NULL) {\n",
    ),
    (
        "    // find space to allocate\n"
        "    for (i = 0; i < ctx->max_num_ref; i++) {\n"
        "        if (reference_only_map[i].resource == NULL)\n"
        "            break;\n"
        "    }\n"
        "\n"
        "    if (i == ctx->max_num_ref) {\n",
        "    // Find space to allocate.\n"
        "    for (i = 0; i < ctx->max_num_ref + 1; i++) {\n"
        "        if (reference_only_map[i].resource == NULL)\n"
        "            break;\n"
        "    }\n"
        "\n"
        "    if (i == ctx->max_num_ref + 1) {\n",
    ),
    (
        "        for (i = 0; i < ctx->max_num_ref; i++) {\n"
        "            if (reference_only_map[i].resource != NULL) {\n"
        "                D3D12_OBJECT_RELEASE(reference_only_map[i].resource);\n",
        "        for (i = 0; i < ctx->max_num_ref + 1; i++) {\n"
        "            if (reference_only_map[i].resource != NULL) {\n"
        "                D3D12_OBJECT_RELEASE(reference_only_map[i].resource);\n",
    ),
    (
        "    for (j = 0; j < ctx->max_num_ref; j++) {\n"
        "        for (i = 0; i < ctx->max_num_ref; i++) {\n",
        "    for (j = 0; j < ctx->max_num_ref + 1; j++) {\n"
        "        for (i = 0; i < ctx->max_num_ref; i++) {\n",
    ),
)


def patch_ffmpeg_d3d12_reference_only(text: str) -> str:
    """Map each recycled output surface to one reference-only slot of the full pool."""
    hunks = FFMPEG_D3D12_REFERENCE_ONLY_HUNKS
    if all(text.count(new) == 1 and old not in text for old, new in hunks):
        return text
    if any(text.count(old) != 1 or new in text for old, new in hunks):
        raise RuntimeError("FFmpeg D3D12VA reference-only patch anchor changed")
    for old, new in hunks:
        text = text.replace(old, new, 1)
    return text


def prepare_ffmpeg_d3d12_reference_only() -> None:
    source = SUBPROJECTS / "ffmpeg/libavcodec/d3d12va_decode.c"
    if source.is_file():
        write_if_changed(source, patch_ffmpeg_d3d12_reference_only(source.read_text(encoding="utf-8")))
    elif (SUBPROJECTS / "ffmpeg").is_dir():
        raise RuntimeError(
            "FFmpeg checkout exists but libavcodec/d3d12va_decode.c is missing; "
            "the maintained reference-only patch cannot be applied"
        )


# External-sync support for FFmpeg's d3d11va, used by mpv's zero-copy
# d3d11va -> D3D12 renderer interop (video/out/d3d12/hwdec_d3d11va.c). It
# mirrors the per-surface fence protocol of FFmpeg's own d3d12va
# (AVD3D12VAFrame.sync_ctx): the decoder signals a shared decode-done fence
# after every frame submission and waits on a shared render-done fence before
# reusing a surface for decoding, with the per-surface values published in
# AVD3D11FrameDescriptor. Both fences are created on the renderer's device
# (D3D12) by the API user and opened here via ID3D11Device5::OpenSharedFence,
# so no D3D11-side handle export is needed. The whole mechanism stays
# inactive unless the API user sets both handles before
# av_hwdevice_ctx_init().
def _apply_patch_hunks(text: str, hunks, name: str) -> str:
    if all(text.count(new) == 1 and old not in text for old, new in hunks):
        return text
    if any(text.count(old) != 1 or new in text for old, new in hunks):
        raise RuntimeError(f"FFmpeg {name} patch anchor changed")
    for old, new in hunks:
        text = text.replace(old, new, 1)
    return text


FFMPEG_D3D11VA_SYNC_HEADER_HUNKS = (
    (
        "#include <d3d11.h>\n"
        "#include <stdint.h>\n"
        "\n"
        "/**\n",
        "#include <d3d11.h>\n"
        "#include <stdint.h>\n"
        "\n"
        "// Forward declarations for the external-sync fields below. Include\n"
        "// <d3d11_3.h>/<d3d11_4.h> for the full interface definitions.\n"
        "typedef struct ID3D11Fence ID3D11Fence;\n"
        "typedef struct ID3D11DeviceContext4 ID3D11DeviceContext4;\n"
        "\n"
        "/**\n",
    ),
    (
        "     * Normally stored in AVFrame.data[1] (cast from intptr_t).\n"
        "     */\n"
        "    intptr_t index;\n"
        "} AVD3D11FrameDescriptor;\n",
        "     * Normally stored in AVFrame.data[1] (cast from intptr_t).\n"
        "     */\n"
        "    intptr_t index;\n"
        "\n"
        "    /**\n"
        "     * Value of the external decode-sync fence signaled after the last\n"
        "     * decode submission into this surface, or 0 when external sync is\n"
        "     * inactive or no decode was submitted into this surface yet.\n"
        "     * Written by the decoder while holding the device lock; read by\n"
        "     * the API user under the same lock.\n"
        "     *\n"
        "     * Only meaningful when the device context was initialized with\n"
        "     * external sync (see AVD3D11VADeviceContext.sync_decode_fence_handle).\n"
        "     */\n"
        "    uint64_t sync_decode_value;\n"
        "\n"
        "    /**\n"
        "     * Value of the external render-sync fence the decoder must wait\n"
        "     * for before reusing this surface for decoding, or 0 for no wait.\n"
        "     * Published by the API user while holding the device lock; read by\n"
        "     * the decoder under the same lock before DecoderBeginFrame on this\n"
        "     * surface.\n"
        "     *\n"
        "     * Only meaningful when the device context was initialized with\n"
        "     * external sync (see AVD3D11VADeviceContext.sync_render_fence_handle).\n"
        "     */\n"
        "    uint64_t sync_render_value;\n"
        "} AVD3D11FrameDescriptor;\n",
    ),
    (
        "    UINT MiscFlags;\n"
        "} AVD3D11VADeviceContext;\n",
        "    UINT MiscFlags;\n"
        "\n"
        "    /**\n"
        "     * Optional external synchronization for zero-copy interop with a\n"
        "     * renderer running on a different device (e.g. Direct3D 12). Set\n"
        "     * both handles before av_hwdevice_ctx_init(); device_init then\n"
        "     * opens them with ID3D11Device5::OpenSharedFence. The handles must\n"
        "     * reference shared fences created on the renderer's device (e.g.\n"
        "     * via ID3D12Device::CreateSharedHandle).\n"
        "     *\n"
        "     * When active, the decoder signals sync_decode_fence after every\n"
        "     * SUCCESSFUL frame submission (the value is published in\n"
        "     * AVD3D11FrameDescriptor.sync_decode_value) and waits on\n"
        "     * sync_render_fence for the per-surface value published in\n"
        "     * AVD3D11FrameDescriptor.sync_render_value before reusing a surface\n"
        "     * for decoding. All value accesses happen while holding the device\n"
        "     * lock.\n"
        "     *\n"
        "     * Contracts and limits:\n"
        "     *\n"
        "     * - Decode-submission-only: the decode fence is signaled only\n"
        "     *   after DecoderEndFrame succeeds for a frame whose buffers were\n"
        "     *   all submitted. A failed submission publishes no new value;\n"
        "     *   the renderer must treat a missing value as 'not decoded'.\n"
        "     *\n"
        "     * - Fence liveness: the API user must keep both fences alive\n"
        "     *   until av_hwdevice_ctx_free(). The decoder never signals a\n"
        "     *   value it has not published and never waits on a value the\n"
        "     *   API user has not published; there are no timeouts - a fence\n"
        "     *   that never signals stalls the pipeline, which is a contract\n"
        "     *   violation by the API user, not a condition the decoder\n"
        "     *   papers over.\n"
        "     *\n"
        "     * - AV_PIX_FMT_D3D11 only: the legacy AV_PIX_FMT_D3D11VA_VLD\n"
        "     *   path has no hw_frames_ctx/frame descriptor to publish or\n"
        "     *   consume fence values through. External sync is NOT supported\n"
        "     *   for VLD; setting the handles and decoding via VLD leaves the\n"
        "     *   fences unused (no synchronization happens).\n"
        "     *\n"
        "     * - av_hwframe_transfer_data: downloads (GPU to CPU) wait on the\n"
        "     *   surface's sync_decode_value before reading. Uploads (CPU to\n"
        "     *   GPU) are refused with AVERROR(EINVAL) while external sync is\n"
        "     *   active, because the decoder does not join that transfer path\n"
        "     *   and a CPU write would race in-flight decode work.\n"
        "     *\n"
        "     * Leave both handles unset (NULL) for classic same-device rendering.\n"
        "     */\n"
        "    HANDLE sync_decode_fence_handle;\n"
        "    HANDLE sync_render_fence_handle;\n"
        "\n"
        "    /**\n"
        "     * Opened by device_init from the handles above and released by\n"
        "     * device_uninit. sync_context is the immediate context's\n"
        "     * ID3D11DeviceContext4 used for the fence Signal/Wait calls.\n"
        "     * sync_counter is the monotonic decode-signal value counter; it is\n"
        "     * only advanced while holding the device lock.\n"
        "     */\n"
        "    ID3D11Fence *sync_decode_fence;\n"
        "    ID3D11Fence *sync_render_fence;\n"
        "    ID3D11DeviceContext4 *sync_context;\n"
        "    uint64_t sync_counter;\n"
        "} AVD3D11VADeviceContext;\n",
    ),
)

FFMPEG_D3D11VA_SYNC_HWCONTEXT_HUNKS = (
    (
        "#include <initguid.h>\n"
        "#include <d3d11.h>\n"
        "#include <dxgi1_2.h>\n",
        "#include <initguid.h>\n"
        "#include <d3d11.h>\n"
        "#include <d3d11_3.h>\n"
        "#include <d3d11_4.h>\n"
        "#include <dxgi1_2.h>\n",
    ),
    (
        "    if (!device_hwctx->video_context) {\n"
        "        hr = ID3D11DeviceContext_QueryInterface(device_hwctx->device_context, &IID_ID3D11VideoContext,\n"
        "                                                (void **)&device_hwctx->video_context);\n"
        "        if (FAILED(hr))\n"
        "            return AVERROR_UNKNOWN;\n"
        "    }\n"
        "\n"
        "    return 0;\n"
        "}\n",
        "    if (!device_hwctx->video_context) {\n"
        "        hr = ID3D11DeviceContext_QueryInterface(device_hwctx->device_context, &IID_ID3D11VideoContext,\n"
        "                                                (void **)&device_hwctx->video_context);\n"
        "        if (FAILED(hr))\n"
        "            return AVERROR_UNKNOWN;\n"
        "    }\n"
        "\n"
        "    if (device_hwctx->sync_decode_fence_handle ||\n"
        "        device_hwctx->sync_render_fence_handle) {\n"
        "        ID3D11Device5 *device5 = NULL;\n"
        "\n"
        "        if (!device_hwctx->sync_decode_fence_handle ||\n"
        "            !device_hwctx->sync_render_fence_handle) {\n"
        "            av_log(hwdev, AV_LOG_ERROR, \"Both external sync fence handles must be set\\n\");\n"
        "            return AVERROR(EINVAL);\n"
        "        }\n"
        "\n"
        "        hr = ID3D11Device_QueryInterface(device_hwctx->device, &IID_ID3D11Device5,\n"
        "                                         (void **)&device5);\n"
        "        if (FAILED(hr)) {\n"
        "            av_log(hwdev, AV_LOG_ERROR, \"External sync requires ID3D11Device5\\n\");\n"
        "            return AVERROR_UNKNOWN;\n"
        "        }\n"
        "\n"
        "        hr = ID3D11Device5_OpenSharedFence(device5, device_hwctx->sync_decode_fence_handle,\n"
        "                                           &IID_ID3D11Fence,\n"
        "                                           (void **)&device_hwctx->sync_decode_fence);\n"
        "        if (SUCCEEDED(hr))\n"
        "            hr = ID3D11Device5_OpenSharedFence(device5, device_hwctx->sync_render_fence_handle,\n"
        "                                               &IID_ID3D11Fence,\n"
        "                                               (void **)&device_hwctx->sync_render_fence);\n"
        "        if (SUCCEEDED(hr))\n"
        "            hr = ID3D11DeviceContext_QueryInterface(device_hwctx->device_context,\n"
        "                                                    &IID_ID3D11DeviceContext4,\n"
        "                                                    (void **)&device_hwctx->sync_context);\n"
        "        ID3D11Device5_Release(device5);\n"
        "        if (FAILED(hr)) {\n"
        "            av_log(hwdev, AV_LOG_ERROR, \"Failed to open external sync fences: %lx\\n\", (long)hr);\n"
        "            if (device_hwctx->sync_decode_fence) {\n"
        "                ID3D11Fence_Release(device_hwctx->sync_decode_fence);\n"
        "                device_hwctx->sync_decode_fence = NULL;\n"
        "            }\n"
        "            if (device_hwctx->sync_render_fence) {\n"
        "                ID3D11Fence_Release(device_hwctx->sync_render_fence);\n"
        "                device_hwctx->sync_render_fence = NULL;\n"
        "            }\n"
        "            if (device_hwctx->sync_context) {\n"
        "                ID3D11DeviceContext4_Release(device_hwctx->sync_context);\n"
        "                device_hwctx->sync_context = NULL;\n"
        "            }\n"
        "            return AVERROR_UNKNOWN;\n"
        "        }\n"
        "        av_log(hwdev, AV_LOG_VERBOSE, \"External d3d11va sync fences opened\\n\");\n"
        "    }\n"
        "\n"
        "    return 0;\n"
        "}\n",
    ),
    (
        "    if (device_hwctx->video_context) {\n"
        "        ID3D11VideoContext_Release(device_hwctx->video_context);\n"
        "        device_hwctx->video_context = NULL;\n"
        "    }\n"
        "\n"
        "    if (device_hwctx->lock == d3d11va_default_lock) {\n",
        "    if (device_hwctx->video_context) {\n"
        "        ID3D11VideoContext_Release(device_hwctx->video_context);\n"
        "        device_hwctx->video_context = NULL;\n"
        "    }\n"
        "\n"
        "    if (device_hwctx->sync_context) {\n"
        "        ID3D11DeviceContext4_Release(device_hwctx->sync_context);\n"
        "        device_hwctx->sync_context = NULL;\n"
        "    }\n"
        "\n"
        "    if (device_hwctx->sync_decode_fence) {\n"
        "        ID3D11Fence_Release(device_hwctx->sync_decode_fence);\n"
        "        device_hwctx->sync_decode_fence = NULL;\n"
        "    }\n"
        "\n"
        "    if (device_hwctx->sync_render_fence) {\n"
        "        ID3D11Fence_Release(device_hwctx->sync_render_fence);\n"
        "        device_hwctx->sync_render_fence = NULL;\n"
        "    }\n"
        "\n"
        "    if (device_hwctx->lock == d3d11va_default_lock) {\n",
    ),
    # d3d11va_transfer_data download: wait on the decode fence before the
    # CPU reads the surface. Without this the copy/Map could read a surface
    # the GPU decoder is still writing - a silent race for API users that
    # download frames while external sync is active.
    (
        "    if (download) {\n"
        "        ID3D11DeviceContext_CopySubresourceRegion(device_hwctx->device_context,\n"
        "                                                  staging, 0, 0, 0, 0,\n"
        "                                                  texture, index, NULL);\n",
        "    if (download) {\n"
        "        // External sync: order the readback after the decode. The\n"
        "        // wait is inserted into the immediate context stream before\n"
        "        // the copy, so the copy and the Map that follows are ordered\n"
        "        // after the decode submission for this surface.\n"
        "        if (frame->buf[0] && device_hwctx->sync_decode_fence &&\n"
        "            device_hwctx->sync_context) {\n"
        "            AVD3D11FrameDescriptor *sync_desc =\n"
        "                (AVD3D11FrameDescriptor *)frame->buf[0]->data;\n"
        "            if (sync_desc->sync_decode_value) {\n"
        "                ID3D11DeviceContext4_Wait(device_hwctx->sync_context,\n"
        "                                          device_hwctx->sync_decode_fence,\n"
        "                                          sync_desc->sync_decode_value);\n"
        "            }\n"
        "        }\n"
        "        ID3D11DeviceContext_CopySubresourceRegion(device_hwctx->device_context,\n"
        "                                                  staging, 0, 0, 0, 0,\n"
        "                                                  texture, index, NULL);\n",
    ),
    # d3d11va_transfer_data upload: writing CPU data into a surface the
    # decoder may be using would race with in-flight decode work. The decoder
    # does not participate in this transfer path, so refuse loudly instead of
    # corrupting silently.
    (
        "        ID3D11DeviceContext_Unmap(device_hwctx->device_context, staging, 0);\n"
        "    } else {\n"
        "        hr = ID3D11DeviceContext_Map(device_hwctx->device_context,\n"
        "                                     staging, 0, D3D11_MAP_WRITE, 0, &map);\n",
        "        ID3D11DeviceContext_Unmap(device_hwctx->device_context, staging, 0);\n"
        "    } else {\n"
        "        // External sync: uploading into a decode surface would race\n"
        "        // with the decoder, which does not join this transfer path.\n"
        "        if (device_hwctx->sync_decode_fence ||\n"
        "            device_hwctx->sync_render_fence) {\n"
        "            av_log(ctx, AV_LOG_ERROR,\n"
        "                   \"d3d11va upload (transfer_data_to) is unsupported \"\n"
        "                   \"with external sync active\\n\");\n"
        "            device_hwctx->unlock(device_hwctx->lock_ctx);\n"
        "            return AVERROR(EINVAL);\n"
        "        }\n"
        "        hr = ID3D11DeviceContext_Map(device_hwctx->device_context,\n"
        "                                     staging, 0, D3D11_MAP_WRITE, 0, &map);\n",
    ),
)

FFMPEG_D3D11VA_SYNC_DXVA2_HUNKS = (
    (
        "#include \"avcodec.h\"\n"
        "#include \"decode.h\"\n"
        "#include \"dxva2_internal.h\"\n"
        "\n"
        "/* define all the GUIDs used directly here,\n",
        "#include \"avcodec.h\"\n"
        "#include \"decode.h\"\n"
        "#include \"dxva2_internal.h\"\n"
        "\n"
        "#if CONFIG_D3D11VA\n"
        "#include <d3d11_3.h>\n"
        "#endif\n"
        "\n"
        "/* define all the GUIDs used directly here,\n",
    ),
    (
        "    do {\n"
        "        ff_dxva2_lock(avctx);\n"
        "#if CONFIG_D3D11VA\n"
        "        if (ff_dxva2_is_d3d11(avctx))\n"
        "            hr = ID3D11VideoContext_DecoderBeginFrame(D3D11VA_CONTEXT(ctx)->video_context, D3D11VA_CONTEXT(ctx)->decoder,\n",
        "    do {\n"
        "        ff_dxva2_lock(avctx);\n"
        "#if CONFIG_D3D11VA\n"
        "        if (avctx->pix_fmt == AV_PIX_FMT_D3D11 && frame->hw_frames_ctx &&\n"
        "            frame->buf[0]) {\n"
        "            AVHWFramesContext *fctx = (AVHWFramesContext *)frame->hw_frames_ctx->data;\n"
        "            AVD3D11VADeviceContext *device_hwctx = (AVD3D11VADeviceContext *)fctx->device_ctx->hwctx;\n"
        "            AVD3D11FrameDescriptor *desc = (AVD3D11FrameDescriptor *)frame->buf[0]->data;\n"
        "\n"
        "            // The renderer published the fence value of this surface's\n"
        "            // last use; wait for it before the decoder writes the\n"
        "            // surface again. The wait is inserted into the immediate\n"
        "            // context stream, so this and all later submissions are\n"
        "            // ordered after the renderer's work on this surface.\n"
        "            if (device_hwctx->sync_render_fence && device_hwctx->sync_context &&\n"
        "                desc->sync_render_value) {\n"
        "                HRESULT wait_hr = ID3D11DeviceContext4_Wait(device_hwctx->sync_context,\n"
        "                                                            device_hwctx->sync_render_fence,\n"
        "                                                            desc->sync_render_value);\n"
        "                if (FAILED(wait_hr))\n"
        "                    av_log(avctx, AV_LOG_ERROR,\n"
        "                           \"Failed waiting on D3D11VA sync render fence (0x%lx)\\n\",\n"
        "                           (unsigned long)wait_hr);\n"
        "            }\n"
        "        }\n"
        "        if (ff_dxva2_is_d3d11(avctx))\n"
        "            hr = ID3D11VideoContext_DecoderBeginFrame(D3D11VA_CONTEXT(ctx)->video_context, D3D11VA_CONTEXT(ctx)->decoder,\n",
    ),
    (
        "end:\n"
        "#if CONFIG_D3D11VA\n"
        "    if (ff_dxva2_is_d3d11(avctx))\n"
        "        hr = ID3D11VideoContext_DecoderEndFrame(D3D11VA_CONTEXT(ctx)->video_context, D3D11VA_CONTEXT(ctx)->decoder);\n"
        "#endif\n"
        "#if CONFIG_DXVA2\n",
        "end:\n"
        "#if CONFIG_D3D11VA\n"
        "    if (ff_dxva2_is_d3d11(avctx))\n"
        "        hr = ID3D11VideoContext_DecoderEndFrame(D3D11VA_CONTEXT(ctx)->video_context, D3D11VA_CONTEXT(ctx)->decoder);\n"
        "    if (avctx->pix_fmt == AV_PIX_FMT_D3D11 && frame->hw_frames_ctx &&\n"
        "        frame->buf[0]) {\n"
        "        AVHWFramesContext *fctx = (AVHWFramesContext *)frame->hw_frames_ctx->data;\n"
        "        AVD3D11VADeviceContext *device_hwctx = (AVD3D11VADeviceContext *)fctx->device_ctx->hwctx;\n"
        "        AVD3D11FrameDescriptor *desc = (AVD3D11FrameDescriptor *)frame->buf[0]->data;\n"
        "\n"
        "        // Publish a decode-done value for the renderer, but only when\n"
        "        // this frame's decode submission actually succeeded: result\n"
        "        // carries any earlier commit/submit failure and hr is the\n"
        "        // DecoderEndFrame status. Signaling on a failed submission\n"
        "        // would tell the renderer the surface is ready when it is not.\n"
        "        // The fence signal is ordered after this frame's decode\n"
        "        // submission in the immediate context stream, so the renderer\n"
        "        // can wait for exactly this frame's decode.\n"
        "        if (!result && SUCCEEDED(hr) &&\n"
        "            device_hwctx->sync_decode_fence && device_hwctx->sync_context) {\n"
        "            uint64_t value = ++device_hwctx->sync_counter;\n"
        "            HRESULT sig_hr = ID3D11DeviceContext4_Signal(device_hwctx->sync_context,\n"
        "                                                         device_hwctx->sync_decode_fence, value);\n"
        "            if (SUCCEEDED(sig_hr)) {\n"
        "                desc->sync_decode_value = value;\n"
        "            } else {\n"
        "                av_log(avctx, AV_LOG_ERROR,\n"
        "                       \"Failed signaling D3D11VA sync decode fence (0x%lx)\\n\",\n"
        "                       (unsigned long)sig_hr);\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "#endif\n"
        "#if CONFIG_DXVA2\n",
    ),
)


def patch_ffmpeg_d3d11va_sync_header(text: str) -> str:
    return _apply_patch_hunks(text, FFMPEG_D3D11VA_SYNC_HEADER_HUNKS,
                              "d3d11va sync header")


def patch_ffmpeg_d3d11va_sync_hwcontext(text: str) -> str:
    return _apply_patch_hunks(text, FFMPEG_D3D11VA_SYNC_HWCONTEXT_HUNKS,
                              "d3d11va sync hwcontext")


def patch_ffmpeg_d3d11va_sync_dxva2(text: str) -> str:
    return _apply_patch_hunks(text, FFMPEG_D3D11VA_SYNC_DXVA2_HUNKS,
                              "d3d11va sync dxva2")


def check_ffmpeg_revision_current() -> None:
    """Ensure the FFmpeg checkout matches FFMPEG_REVISION, recovering safely.

    FFMPEG_REVISION is allow-listed, so changing it (or the MPV_FFMPEG_REVISION
    environment override) is a deliberate act. But an existing subprojects/
    ffmpeg checkout stays at whatever commit it was cloned at - Meson skips
    re-downloading while the wrap hash is unchanged. Without this check an
    allowed revision bump would silently keep compiling the old checkout.

    Recovery is strictly non-destructive. A dirty tree refuses with
    instructions that preserve manual work. A clean tree recovers only when
    the pin is a strict fast-forward of HEAD (HEAD is an ancestor of the
    pin); local commits or divergence refuse before any checkout, because
    'git checkout <sha>' would detach HEAD and hide local commits.
    """
    checkout = SUBPROJECTS / "ffmpeg"
    if not (checkout / ".git").exists():
        return
    proc = run(
        ["git", "-C", str(checkout), "rev-parse", "HEAD"],
        check=False,
        stream=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            "FFmpeg checkout exists but 'git rev-parse HEAD' failed; "
            "the checkout may be corrupt. Inspect subprojects/ffmpeg manually."
        )
    head = proc.stdout.strip()
    if head == FFMPEG_REVISION:
        return
    # A branch-name revision (meson-9.0 etc.) resolves to whatever the clone
    # fetched; only full-SHA pins can be compared exactly.
    if not re.fullmatch(r"[0-9a-fA-F]{40}", FFMPEG_REVISION):
        log(
            f"note: FFmpeg checkout at {head} follows branch "
            f"{FFMPEG_REVISION!r}; verify it is current before releasing"
        )
        return
    # Full-SHA pin mismatch. Dirty tree: refuse with non-destructive
    # instructions that preserve manual work.
    status = run(
        ["git", "-C", str(checkout), "status", "--porcelain", "--untracked-files=no"],
        check=False,
        stream=False,
    )
    if status.returncode != 0:
        raise RuntimeError("FFmpeg: 'git status' failed during recovery")
    dirty = status.stdout.strip()
    if dirty:
        raise RuntimeError(
            f"FFmpeg checkout at {head} has uncommitted changes and pin is "
            f"{FFMPEG_REVISION}. No changes were made. To recover while "
            "preserving manual work: review 'git -C subprojects/ffmpeg diff' "
            "to separate manual edits from the build's maintained patches; "
            "commit or stash any manual edits; revert only the independently "
            "verified maintained patch files; then re-run this script. "
            "Alternatively set MPV_FFMPEG_REVISION back to the previous "
            "value. Modified files:\n"
            f"{dirty}"
        )
    # Clean tree: fetch the pin, then verify it is a strict fast-forward
    # of HEAD before any checkout. 'git checkout <sha>' detaches HEAD and
    # would hide local commits, so detect them first.
    log(f"FFmpeg checkout at {head}, pin is {FFMPEG_REVISION}; recovering")
    fetch = run(
        ["git", "-C", str(checkout), "fetch", "origin", FFMPEG_REVISION],
        check=False,
    )
    if fetch.returncode != 0:
        raise RuntimeError(
            f"FFmpeg: 'git fetch origin {FFMPEG_REVISION}' failed. "
            "Recovery: check network access, or set MPV_FFMPEG_REVISION "
            "back to the previous value."
        )
    # Commits in HEAD that the pin does not have (local commits / ahead).
    ahead = run(
        ["git", "-C", str(checkout), "rev-list", "--count",
         f"{FFMPEG_REVISION}..HEAD"],
        check=False,
        stream=False,
    )
    # Commits in the pin that HEAD does not have (behind).
    behind = run(
        ["git", "-C", str(checkout), "rev-list", "--count",
         f"HEAD..{FFMPEG_REVISION}"],
        check=False,
        stream=False,
    )
    if ahead.returncode != 0 or behind.returncode != 0:
        raise RuntimeError(
            "FFmpeg: 'git rev-list' failed during recovery; the checkout "
            "may be corrupt. Inspect subprojects/ffmpeg manually."
        )
    ahead_count = int(ahead.stdout.strip() or "0")
    behind_count = int(behind.stdout.strip() or "0")
    if ahead_count > 0:
        raise RuntimeError(
            f"FFmpeg: checkout has {ahead_count} local commit(s) not in pin "
            f"{FFMPEG_REVISION}. Refusing to checkout (would detach HEAD and "
            "hide them). Recovery: review 'git -C subprojects/ffmpeg log "
            "--oneline -5'; reset the branch to the pin manually if the "
            "local commits are disposable, or set MPV_FFMPEG_REVISION back."
        )
    if behind_count == 0:
        # Diverged: neither is an ancestor of the other.
        raise RuntimeError(
            f"FFmpeg: checkout at {head} and pin {FFMPEG_REVISION} have "
            "diverged (neither is an ancestor of the other). Recovery: "
            "inspect 'git -C subprojects/ffmpeg log --oneline -5' and reset "
            "manually, or set MPV_FFMPEG_REVISION back."
        )
    checkout_proc = run(
        ["git", "-C", str(checkout), "checkout", FFMPEG_REVISION],
        check=False,
    )
    if checkout_proc.returncode != 0:
        raise RuntimeError(
            f"FFmpeg: 'git checkout {FFMPEG_REVISION}' failed unexpectedly "
            f"after fast-forward check. Recovery: inspect subprojects/ffmpeg "
            "manually, or set MPV_FFMPEG_REVISION back."
        )
    log(f"FFmpeg checkout recovered to {FFMPEG_REVISION}")


def prepare_ffmpeg_d3d11va_sync() -> None:
    for relpath, patch in (
        ("ffmpeg/libavutil/hwcontext_d3d11va.h", patch_ffmpeg_d3d11va_sync_header),
        ("ffmpeg/libavutil/hwcontext_d3d11va.c", patch_ffmpeg_d3d11va_sync_hwcontext),
        ("ffmpeg/libavcodec/dxva2.c", patch_ffmpeg_d3d11va_sync_dxva2),
    ):
        source = SUBPROJECTS / relpath
        if source.is_file():
            write_if_changed(source, patch(source.read_text(encoding="utf-8")))
        elif (SUBPROJECTS / "ffmpeg").is_dir():
            raise RuntimeError(
                f"FFmpeg checkout exists but {relpath} is missing; "
                "the maintained d3d11va external-sync patch cannot be applied"
            )


# AOM orders its library targets after the RTCD header generation with
# add_dependencies(<lib> aom_rtcd). Meson's CMake converter only keeps
# dependencies on custom targets, so it drops these for the aom_rtcd OBJECT
# library and the consumers compile while rtcd.pl rewrites the headers
# (missing or memory-mapped headers fail with OSError [Errno 22] on Windows).
# Listing the generated headers as sources survives the conversion as real
# build-order dependencies; the CMake block fails when it no longer matches.
AOM_RTCD_ORDER_MARKER = "# mpv build-release: order AOM RTCD header generation for Meson."
AOM_RTCD_ORDER_CMAKE = AOM_RTCD_ORDER_MARKER + """
set(mpv_aom_rtcd_headers "${AOM_CONFIG_DIR}/config/aom_dsp_rtcd.h"
                         "${AOM_CONFIG_DIR}/config/aom_scale_rtcd.h"
                         "${AOM_CONFIG_DIR}/config/av1_rtcd.h")
set(mpv_aom_rtcd_users 0)
get_directory_property(mpv_aom_targets BUILDSYSTEM_TARGETS)
foreach(mpv_aom_target IN LISTS mpv_aom_targets)
  get_target_property(mpv_aom_deps ${mpv_aom_target} MANUALLY_ADDED_DEPENDENCIES)
  if(mpv_aom_deps AND "aom_rtcd" IN_LIST mpv_aom_deps)
    target_sources(${mpv_aom_target} PRIVATE ${mpv_aom_rtcd_headers})
    math(EXPR mpv_aom_rtcd_users "${mpv_aom_rtcd_users} + 1")
  endif()
endforeach()
if(mpv_aom_rtcd_users EQUAL 0)
  message(FATAL_ERROR "mpv: no target depends on aom_rtcd; RTCD order patch is stale")
endif()
"""


def patch_aom_rtcd_order(text: str) -> str:
    """Make every aom_rtcd consumer compile after the generated RTCD headers."""
    if text.count(AOM_RTCD_ORDER_CMAKE) == 1 and text.endswith(AOM_RTCD_ORDER_CMAKE):
        return text
    if AOM_RTCD_ORDER_MARKER in text or text.count("add_library(aom_rtcd OBJECT") != 1:
        raise RuntimeError("AOM RTCD order patch anchor changed")
    return text.rstrip("\n") + "\n\n" + AOM_RTCD_ORDER_CMAKE


def prepare_aom_rtcd_order() -> None:
    source = SUBPROJECTS / "aom-cmake/CMakeLists.txt"
    if source.is_file():
        write_if_changed(source, patch_aom_rtcd_order(source.read_text(encoding="utf-8")))


LIBXML2_RUNTEST_ANCHOR = """\
    params->okay = okay;
    return(NULL);
}

#if defined(_WIN32)
"""
LIBXML2_RUNTEST_PATCHED = """\
    params->okay = okay;
    /* mpv build-release: free this before the thread exits */
    xmlResetLastError();
    return(NULL);
}

#if defined(_WIN32)
"""


def patch_libxml2_runtest(text: str) -> str:
    """Fix a race in the leak check of libxml2's own thread test.

    A static build frees the state of a thread in a thread pool callback, some
    time after the thread has exited. The only part of it that counts for
    xmlMemUsed() is the last error. If the callback runs late, the test that
    follows sees less memory in use at its end than at its start and reports a
    leak of a negative size. Free the error in the thread itself instead.
    """
    if text.count(LIBXML2_RUNTEST_PATCHED) == 1:
        return text
    if ("mpv build-release" in text or
            text.count(LIBXML2_RUNTEST_ANCHOR) != 1):
        raise RuntimeError("libxml2 runtest patch anchor changed")
    return text.replace(LIBXML2_RUNTEST_ANCHOR, LIBXML2_RUNTEST_PATCHED)


def libxml2_directory() -> str | None:
    """The versioned source directory that the wrap extracts libxml2 into."""
    wrap = SUBPROJECTS / "libxml2.wrap"
    match = re.search(r"^\s*directory\s*=\s*(\S+)\s*$", wrap.read_text(
        encoding="utf-8"), re.MULTILINE) if wrap.is_file() else None
    return match.group(1) if match else None


def prepare_libxml2_runtest() -> None:
    """Needs the extracted source, so this runs between setup and build."""
    directory = libxml2_directory()
    source = SUBPROJECTS / directory / "runtest.c" if directory else None
    if source and source.is_file():
        write_if_changed(source, patch_libxml2_runtest(
            source.read_text(encoding="utf-8")))


def find_exe(names: tuple[str, ...], extra_dirs: tuple[str, ...] = ()) -> str | None:
    for name in names:
        found = shutil.which(name)
        if found:
            return found
    for directory in extra_dirs:
        for name in names:
            candidate = Path(directory) / name
            if candidate.is_file():
                return str(candidate)
    return None


def detect_visual_studio() -> Path:
    vswhere = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / (
        "Microsoft Visual Studio/Installer/vswhere.exe"
    )
    if not vswhere.is_file():
        raise SystemExit("vswhere not found; install Visual Studio Build Tools")
    proc = subprocess.run(
        [
            str(vswhere),
            "-latest",
            "-products",
            "*",
            "-requires",
            VS_REQUIRED_PACKAGE,
            "-property",
            "installationPath",
        ],
        capture_output=True,
        text=True,
    )
    path = proc.stdout.strip()
    if not path:
        raise SystemExit(
            "Visual Studio with C++ tools (x86/x64) not found; "
            "install the 'Desktop development with C++' workload"
        )
    return Path(path)


def detect_windows_sdk() -> str:
    kits = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Windows Kits/10/Include"
    versions = sorted((d.name for d in kits.glob("10.0.*") if d.is_dir()), reverse=True)
    if not versions:
        raise SystemExit("Windows SDK not found under Windows Kits/10/Include")
    if WINSDK_VERSION in versions:
        return WINSDK_VERSION
    log(f"Windows SDK {WINSDK_VERSION} not installed; using {versions[0]}")
    return versions[0]


def detect_llvm() -> Path | None:
    candidates = [
        Path(r"C:\Program Files\LLVM\bin"),
        Path(r"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\Llvm\x64\bin"),
    ]
    for directory in candidates:
        if (directory / "clang-cl.exe").is_file() and (directory / "lld-link.exe").is_file():
            return directory
    return None


def detect_nasm() -> Path | None:
    found = shutil.which("nasm")
    if found:
        return Path(found).parent
    local = TOOLS_DIR / "nasm/nasm-2.16.03"
    if (local / "nasm.exe").is_file():
        return local
    return None


def detect_rust() -> Path | None:
    cargo_bin = Path.home() / ".cargo/bin"
    if (cargo_bin / "cargo.exe").is_file():
        return cargo_bin
    return None


def load_msvc_env(vs: Path, sdk_version: str) -> dict[str, str]:
    """Run vcvarsall and return its environment as a dict."""
    vcvarsall = vs / "VC/Auxiliary/Build/vcvarsall.bat"
    if not vcvarsall.is_file():
        raise SystemExit(f"vcvarsall.bat not found at {vcvarsall}")
    command = f'cmd.exe /d /s /c ""{vcvarsall}" x64 {sdk_version} >nul && set"'
    proc = subprocess.run(
        command,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if proc.returncode != 0:
        raise SystemExit(f"vcvarsall failed:\n{proc.stdout}\n{proc.stderr}")
    env = os.environ.copy()
    for line in proc.stdout.splitlines():
        if "=" in line:
            key, _, value = line.partition("=")
            env[key.strip()] = value.strip()
    return env


def prepend_path(env: dict[str, str], *directories: Path) -> None:
    existing = env.get("PATH", "")
    parts = [str(d) for d in directories if d and Path(d).is_dir()]
    if parts:
        env["PATH"] = ";".join(parts + [existing])


def append_path(env: dict[str, str], *directories: Path) -> None:
    existing = env.get("PATH", "")
    parts = [str(d) for d in directories if d and Path(d).is_dir()]
    if parts:
        env["PATH"] = ";".join([existing] + parts)


def remove_path(env: dict[str, str], *directories: Path) -> None:
    """Remove exact PATH entries before re-inserting them at a safe position."""
    blocked = {
        os.path.normcase(os.path.normpath(str(directory)))
        for directory in directories if directory
    }
    parts = []
    for part in env.get("PATH", "").split(";"):
        candidate = part.strip().strip('"')
        if not candidate:
            continue
        normalized = os.path.normcase(os.path.normpath(candidate))
        if normalized not in blocked:
            parts.append(part)
    env["PATH"] = ";".join(parts)


def verify_linker_path(env: dict[str, str], vs: Path) -> None:
    """Guard against PATH shadowing of the MSVC linker.

    rustc's MSVC tool lookup (find-msvc-tools) takes the first ``link.exe``
    found on PATH whenever a vcvars environment is active (``VCINSTALLDIR``
    is set). Git for Windows ships a coreutils ``link.exe`` in ``usr\\bin``;
    if that directory precedes the MSVC toolset dirs, every Rust build
    script links with the wrong tool and dies with
    ``/usr/bin/link: extra operand ...`` (this is what broke the CI
    subrandr step). Keep Git's ``usr\\bin`` appended after the MSVC dirs
    and fail fast here if it ever shadows them again.
    """
    resolved = shutil.which("link.exe", path=env.get("PATH", ""))
    if resolved is None:
        raise SystemExit(
            "MSVC linker link.exe not found on PATH after loading the VS "
            "environment; check the Visual Studio C++ tools installation."
        )
    resolved_lower = resolved.lower()
    if resolved_lower.startswith(str(vs).lower()):
        return
    if resolved_lower.startswith(r"c:\program files\git"):
        raise SystemExit(
            "PATH shadowing detected: link.exe resolves to Git's coreutils "
            f"tool ({resolved}), which breaks Rust build-script linking. "
            r"C:\Program Files\Git\usr\bin must not precede the MSVC "
            "toolset directories on PATH; it is appended after them instead."
        )
    log(f"note: link.exe resolves to {resolved} (not under {vs})")


def ensure_python3_shim() -> Path:
    TOOLS_DIR.mkdir(parents=True, exist_ok=True)
    shim = TOOLS_DIR / "python3.exe"
    python = Path(sys.executable)
    # The shim is a copy of the interpreter's launcher, which loads that
    # installation's pythonXY.dll. A copy left behind by an older Python keeps
    # asking for a DLL that no longer exists, and every Meson
    # find_program('python3') user then dies with STATUS_DLL_NOT_FOUND
    # (0xC0000135). Refresh it whenever it is not the running interpreter.
    if not shim.is_file() or not filecmp.cmp(python, shim, shallow=False):
        shutil.copy2(python, shim)
        log(f"refreshed python3 shim at {shim} from {python}")
    return TOOLS_DIR


def ensure_libplacebo(update: bool) -> None:
    target = SUBPROJECTS / "libplacebo"
    branch = LIBPLACEBO_BRANCH
    url = LIBPLACEBO_REPO
    if target.is_dir():
        if not update:
            log(f"subprojects/libplacebo exists; keeping it (use --update-subprojects to refresh)")
            return
        # Refuse to touch a dirty checkout: local edits must not be silently
        # carried into a merge or overwritten by a checkout.
        status = run(
            ["git", "-C", str(target), "status", "--porcelain", "--untracked-files=no"],
            check=False,
            stream=False,
        )
        if status.returncode != 0:
            raise RuntimeError(f"libplacebo: 'git status' failed: {status.stderr.strip()}")
        if status.stdout.strip():
            raise RuntimeError(
                "libplacebo: dirty work tree, refusing to update. "
                "Commit or stash the changes first:\n" + status.stdout
            )
        fetch = run(["git", "-C", str(target), "fetch", "origin", branch], check=False)
        if fetch.returncode != 0:
            raise RuntimeError(f"libplacebo: 'git fetch origin {branch}' failed")
        # Ensure the target branch is checked out (the tree is clean, so this
        # cannot overwrite anything), then fast-forward only: a diverged
        # checkout or local commits refuse the update instead of being merged.
        current = run(
            ["git", "-C", str(target), "rev-parse", "--abbrev-ref", "HEAD"],
            check=False,
            stream=False,
        )
        if current.returncode != 0:
            raise RuntimeError(
                f"libplacebo: 'git rev-parse --abbrev-ref HEAD' failed: "
                f"{current.stderr.strip()}. The checkout may be corrupt; "
                "inspect subprojects/libplacebo manually."
            )
        if current.stdout.strip() != branch:
            checkout = run(
                ["git", "-C", str(target), "checkout", branch], check=False
            )
            if checkout.returncode != 0:
                raise RuntimeError(f"libplacebo: 'git checkout {branch}' failed")
        merge = run(
            ["git", "-C", str(target), "merge", "--ff-only", f"origin/{branch}"],
            check=False,
        )
        if merge.returncode != 0:
            raise RuntimeError(
                f"libplacebo: cannot fast-forward to origin/{branch} "
                "(diverged or local commits); update the checkout manually"
            )
        sync = run(
            ["git", "-C", str(target), "submodule", "update", "--init", "--recursive"],
            check=False,
        )
        if sync.returncode != 0:
            raise RuntimeError("libplacebo: 'git submodule update' failed")
        return
    SUBPROJECTS.mkdir(parents=True, exist_ok=True)
    log(f"cloning {branch} into subprojects/libplacebo")
    run(
        [
            "git",
            "clone",
            "--branch",
            branch,
            "--depth",
            "1",
            "--recurse-submodules",
            url,
            str(target),
        ]
    )


def update_meson_wraps() -> None:
    run(["meson", "wrap", "update-db"])
    for package in ("expat", "harfbuzz", "libpng", "openal-soft", "opus", "zlib"):
        wrap_file = SUBPROJECTS / f"{package}.wrap"
        if wrap_file.exists():
            # `meson wrap install` fails with "Wrap file already exists." on
            # reruns; keep the pinned wrap that is already in the tree.
            log(f"keeping existing {wrap_file.name}")
            continue
        run(["meson", "wrap", "install", package])


def verify_sha256(path: Path, expected: str) -> None:
    import hashlib

    actual = hashlib.sha256(path.read_bytes()).hexdigest()
    if actual != expected:
        raise RuntimeError(
            f"{path}: SHA-256 is {actual}, expected {expected}; "
            "delete the file to download it again"
        )


def download_amf_headers() -> Path:
    archive = TOOLS_DIR / f"AMF-headers-v{AMF_VERSION}.tar.gz"
    extract_dir = SUBPROJECTS / "amf-headers"
    # The release archive has a versioned top-level directory, so return the
    versioned_root = extract_dir / f"amf-headers-v{AMF_VERSION}"
    def check_version(path: Path) -> bool:
        vfile = path / "core/Version.h"
        if vfile.is_file():
            text = vfile.read_text(encoding="utf-8", errors="replace")
            parts = AMF_VERSION.split(".")
            if len(parts) >= 3 and f"#define AMF_VERSION_RELEASE     {parts[2]}" in text:
                return True
        return False

    if (extract_dir / "AMF").is_dir() and check_version(extract_dir / "AMF"):
        return extract_dir
    if (versioned_root / "AMF").is_dir() and check_version(versioned_root / "AMF"):
        if not (extract_dir / "AMF").is_dir():
            shutil.copytree(versioned_root / "AMF", extract_dir / "AMF")
        return extract_dir
    if (extract_dir / "AMF").is_dir():
        shutil.rmtree(extract_dir)
    if not archive.is_file():
        url = (
            "https://github.com/GPUOpen-LibrariesAndSDKs/AMF/releases/download/"
            f"v{AMF_VERSION}/AMF-headers-v{AMF_VERSION}.tar.gz"
        )
        log(f"downloading {url}")
        TOOLS_DIR.mkdir(parents=True, exist_ok=True)
        # Verify before renaming, so that an interrupted or tampered download
        # never becomes the cached archive.
        partial = archive.with_name(archive.name + ".part")
        urllib.request.urlretrieve(url, partial)
        verify_sha256(partial, AMF_SHA256)
        partial.replace(archive)
    verify_sha256(archive, AMF_SHA256)
    SUBPROJECTS.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, "r:gz") as tar:
        tar.extractall(extract_dir, filter="data")
    log(f"extracted AMF headers to {extract_dir.relative_to(ROOT)}")
    if (versioned_root / "AMF").is_dir() and not (extract_dir / "AMF").is_dir():
        shutil.copytree(versioned_root / "AMF", extract_dir / "AMF")
    if not (extract_dir / "AMF").is_dir():
        raise RuntimeError(f"AMF archive has no AMF/ header directory: {archive}")
    return extract_dir


def clone_if_missing(directory: str, url: str, branch: str | None = None) -> None:
    target = SUBPROJECTS / directory
    if target.is_dir():
        return
    args = ["git", "clone", "--depth", "1"]
    if branch:
        args += ["--branch", branch]
    args += [url, str(target)]
    log(f"cloning {directory}")
    run(args)


WRAP_FILES = {
    "ffmpeg.wrap": """\
[wrap-git]
url = https://gitlab.freedesktop.org/gstreamer/meson-ports/ffmpeg.git
revision = {ffmpeg}
depth = 1
clone-recursive = true
[provide]
dependency_names = libavcodec, libavdevice, libavfilter, libavformat, libavutil, libswresample, libswscale
program_names = ffmpeg
""",
    "libass.wrap": """\
[wrap-git]
url = https://github.com/libass/libass
revision = master
depth = 1
clone-recursive = true
""",
    "libplacebo.wrap": """\
[wrap-git]
url = https://code.videolan.org/videolan/libplacebo.git
revision = master
depth = 1
clone-recursive = true
""",
    "dav1d.wrap": """\
[wrap-git]
url = https://code.videolan.org/videolan/dav1d
revision = master
depth = 1
clone-recursive = true
[provide]
dav1d = dav1d_dep
""",
    "spirv-cross.wrap": """\
[wrap-git]
url = https://github.com/KhronosGroup/SPIRV-Cross
revision = main
depth = 1
clone-recursive = true
method = cmake
""",
    # Pin to the locally verified Vulkan-Loader commit: its known_good.json
    # pins Vulkan-Headers v1.4.358, which still defines
    # VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME for FFmpeg's hwcontext_vulkan.c.
    # Vulkan-Loader main now pins Vulkan-Headers v1.4.372, where that macro was
    # removed, breaking the CI build while existing local checkouts keep working.
    "vulkan-loader.wrap": """\
[wrap-git]
url = https://github.com/KhronosGroup/Vulkan-Loader
revision = 06830240f7a70599053f47b5f10af543e8c3daf6
depth = 1
clone-recursive = true
method = cmake
""",
    "libjxl-cmake.wrap": """\
[wrap-git]
url = https://github.com/libjxl/libjxl
revision = main
depth = 1
clone-recursive = true
""",
    # CMake-only tree consumed via cmake.subproject('aom-cmake') in the aom
    # shim: method = cmake is required so that 'meson subprojects download'
    # validates CMakeLists.txt instead of meson.build after cloning (Meson
    # 1.12 rejects the materialized tree otherwise; vulkan-loader.wrap and
    # the other CMake wraps already declare it).
    "aom-cmake.wrap": """\
[wrap-git]
url = https://aomedia.googlesource.com/aom
revision = main
depth = 1
clone-recursive = true
method = cmake
""",
    # nv-codec-headers 11.1.5.1 (wrapdb) is too old for the FFmpeg meson
    # port's ffnvcodec check (>= 12.0.16.0 / 11.1.5.2); pin the 12.1.14.1
    # release with the local meson.build from subprojects/packagefiles.
    "ff-nvcodec-headers.wrap": """\
[wrap-git]
url = https://github.com/FFmpeg/nv-codec-headers
revision = n12.1.14.1
depth = 1
patch_directory = nv-codec-headers-12.1.14.1
[provide]
ffnvcodec = ffnvcodec_dep
""",
    "vpl-cmake.wrap": """\
[wrap-git]
url = https://github.com/oneapi-src/oneVPL
revision = v2023.4.0
depth = 1
""",
    "rubberband.wrap": """\
[wrap-git]
url = https://github.com/breakfastquay/rubberband
revision = v4.0.0
depth = 1
clone-recursive = true
[provide]
# Rubber Band 4.0.0 declares the usable static dependency as
# rubberband_objlib_dep but leaves its legacy rubberband_dep assignment
# commented out.  Map FFmpeg's dependency lookup to the compatibility
# dependency that also exports the public header directory.
rubberband = rubberband_parity_dep
""",
    "srt-cmake.wrap": """\
[wrap-git]
url = https://github.com/Haivision/srt
revision = v1.5.4
depth = 1
""",
}


SHADERC_MESON = """\
project('shaderc', 'cpp', version: '2024.1')

python = find_program('python3')
run_command(python, '../shaderc_cmake/utils/git-sync-deps', check: true)

# Pre-generate build-version.inc for SPIRV-Tools. Meson's cmake module doesn't
# support CMake's OBJECT_DEPENDS source file property, so the custom command
# that generates this file is never triggered.
# https://github.com/mesonbuild/meson/issues/9062
run_command(python,
    '../shaderc_cmake/third_party/spirv-tools/utils/update_build_version.py',
    '../shaderc_cmake/third_party/spirv-tools/CHANGES',
    '../shaderc_cmake/third_party/spirv-tools/build-version.inc',
    check: true)

cmake = import('cmake')
opts = cmake.subproject_options()
opts.add_cmake_defines({
    'CMAKE_MSVC_RUNTIME_LIBRARY': 'MultiThreaded',
    'CMAKE_POLICY_VERSION_MINIMUM': '3.5',
    'CMAKE_POLICY_DEFAULT_CMP0091': 'NEW',
    'SHADERC_SKIP_INSTALL': 'ON',
    'SHADERC_SKIP_TESTS': 'ON',
    'SHADERC_SKIP_EXAMPLES': 'ON',
    'SHADERC_SKIP_COPYRIGHT_CHECK': 'ON'
})
shaderc_proj = cmake.subproject('shaderc_cmake', options: opts)
shaderc_dep = declare_dependency(dependencies: [
    shaderc_proj.dependency('shaderc'),
    shaderc_proj.dependency('shaderc_util'),
    shaderc_proj.dependency('SPIRV-Tools-static'),
    shaderc_proj.dependency('SPIRV-Tools-opt'),
    shaderc_proj.dependency('glslang'),
])
meson.override_dependency('shaderc', shaderc_dep)
"""


SPIRV_CROSS_MESON = """\
project('spirv-cross', 'cpp', version: '0.59.0')
cmake = import('cmake')
opts = cmake.subproject_options()
opts.add_cmake_defines({
    'CMAKE_MSVC_RUNTIME_LIBRARY': 'MultiThreaded',
    'CMAKE_POLICY_VERSION_MINIMUM': '3.5',
    'CMAKE_POLICY_DEFAULT_CMP0091': 'NEW',
    'SPIRV_CROSS_EXCEPTIONS_TO_ASSERTIONS': 'ON',
    'SPIRV_CROSS_CLI': 'OFF',
    'SPIRV_CROSS_ENABLE_TESTS': 'OFF',
    'SPIRV_CROSS_ENABLE_MSL': 'OFF',
    'SPIRV_CROSS_ENABLE_CPP': 'OFF',
    'SPIRV_CROSS_ENABLE_REFLECT': 'OFF',
    'SPIRV_CROSS_ENABLE_UTIL': 'OFF',
})
spirv_cross_proj = cmake.subproject('spirv-cross', options: opts)
spirv_cross_c_dep = declare_dependency(dependencies: [
    spirv_cross_proj.dependency('spirv-cross-c'),
    spirv_cross_proj.dependency('spirv-cross-core'),
    spirv_cross_proj.dependency('spirv-cross-glsl'),
    spirv_cross_proj.dependency('spirv-cross-hlsl'),
])
meson.override_dependency('spirv-cross-c-shared', spirv_cross_c_dep)
"""


VULKAN_MESON = """\
project('vulkan', 'cpp', version: '1.3.285')
cmake = import('cmake')
opts = cmake.subproject_options()
opts.add_cmake_defines({
    'UPDATE_DEPS': 'ON',
    'USE_GAS': 'ON',
})
vulkan_proj = cmake.subproject('vulkan-loader', options: opts)
# The static loader target (patched into loader/CMakeLists.txt) keeps the
# release fully static: no vulkan-1.dll next to mpv.exe.
vulkan_dep = vulkan_proj.dependency('vulkan-static')
meson.override_dependency('vulkan', vulkan_dep)
"""


LIBJXL_MESON = """\
project('libjxl', 'cpp', version: '0.12.0')
cmake = import('cmake')
opts = cmake.subproject_options()
opts.add_cmake_defines({
    # Match the static /MT runtime used by the fully static release build.
    'CMAKE_MSVC_RUNTIME_LIBRARY': 'MultiThreaded',
    'BUILD_SHARED_LIBS': 'OFF',
    'BUILD_TESTING': 'OFF',
})
libjxl_proj = cmake.subproject('libjxl-cmake', options: opts)
libjxl_dep = declare_dependency(dependencies: [
    libjxl_proj.dependency('jxl'),
    libjxl_proj.dependency('jxl_base'),
    libjxl_proj.dependency('jxl_cms'),
    libjxl_proj.dependency('hwy'),
    libjxl_proj.dependency('brotlicommon'),
    libjxl_proj.dependency('brotlidec'),
    libjxl_proj.dependency('brotlienc'),
])
meson.override_dependency('libjxl', libjxl_dep)
libjxl_threads_dep = libjxl_proj.dependency('jxl_threads')
meson.override_dependency('libjxl_threads', libjxl_threads_dep)
"""


AOM_MESON = """\
project('aom', 'cpp', version: '3.13.1')
cmake = import('cmake')
opts = cmake.subproject_options()
opts.add_cmake_defines({
    'CMAKE_MSVC_RUNTIME_LIBRARY': 'MultiThreaded',
    'CMAKE_PROGRAM_PATH': 'C:/Program Files/Git/usr/bin',
    'BUILD_SHARED_LIBS': 'OFF',
    'BUILD_TESTING': 'OFF',
})
aom_proj = cmake.subproject('aom-cmake', options: opts)
aom_dep = aom_proj.dependency('aom')
meson.override_dependency('aom', aom_dep)
"""

VPL_MESON = """\
project('vpl', 'c', version: '2023.4.0')
cmake = import('cmake')
opts = cmake.subproject_options()
opts.add_cmake_defines({
    'CMAKE_MSVC_RUNTIME_LIBRARY': 'MultiThreaded',
    'CMAKE_POLICY_VERSION_MINIMUM': '3.5',
    'CMAKE_POLICY_DEFAULT_CMP0091': 'NEW',
    'BUILD_SHARED_LIBS': 'OFF',
    'BUILD_TOOLS': 'OFF',
    'BUILD_EXAMPLES': 'OFF',
    'BUILD_TESTS': 'OFF',
})
vpl_proj = cmake.subproject('vpl-cmake', options: opts)
vpl_dep = vpl_proj.dependency('VPL')
meson.override_dependency('vpl', vpl_dep)
"""

SRT_MESON = """\
project('srt', 'cpp', version: '1.5.4')
cmake = import('cmake')
opts = cmake.subproject_options()
opts.add_cmake_defines({
    'CMAKE_MSVC_RUNTIME_LIBRARY': 'MultiThreaded',
    'CMAKE_POLICY_VERSION_MINIMUM': '3.5',
    'CMAKE_POLICY_DEFAULT_CMP0091': 'NEW',
    'BUILD_SHARED_LIBS': 'OFF',
    'ENABLE_APPS': 'OFF',
    'ENABLE_TESTING': 'OFF',
    'ENABLE_ENCRYPTION': 'OFF',
})
srt_proj = cmake.subproject('srt-cmake', options: opts)
# The CMake srt_static target leaks its private build-tree include dirs
# (srtcore, __CMake_build) to consumers. Both contain a version.h that
# collides with consumers' own "version.h" on clang-cl, so expose only the
# public subset: the checkout root (srt/srt.h + srt/version.h), common/
# (win/wintime.h, win/syslog_defs.h) and haicrypt/.
srt_target = srt_proj.target('srt_static')
srt_parity_dep = declare_dependency(
  link_with: srt_target,
  include_directories: ['../srt-cmake', '../srt-cmake/common', '../srt-cmake/haicrypt'],
)
meson.override_dependency('srt', srt_parity_dep)
"""

# Static copy of what SRT's CMake generates for the pinned v1.5.4 wrap:
# srtcore/srt.h includes "version.h", and clang-cl's MSVC include search
# rules walk the includer chain first, so without a copy in the srt/
# forwarding dir the header would resolve to FFmpeg's own
# libavformat/version.h, leaving SRT_VERSION_VALUE undefined and selecting
# legacy SRT option names. It lives in srt/ (not srtcore/) so it is only
# reachable through srt/srt.h and never shadows consumers' version.h.
SRT_VERSION_H = """\
/*
 * SRT - Secure, Reliable, Transport
 * Copyright (c) 2018 Haivision Systems Inc.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 */

/*****************************************************************************
written by
   Haivision Systems Inc.
 *****************************************************************************/

#ifndef INC_SRT_VERSION_H
#define INC_SRT_VERSION_H

// To construct version value
#define SRT_MAKE_VERSION(major, minor, patch) \\
   ((patch) + ((minor)*0x100) + ((major)*0x10000))
#define SRT_MAKE_VERSION_VALUE SRT_MAKE_VERSION

#define SRT_VERSION_MAJOR 1
#define SRT_VERSION_MINOR 5
#define SRT_VERSION_PATCH 4
/* #undef SRT_VERSION_BUILD */

#define SRT_VERSION_STRING "1.5.4"
#define SRT_VERSION_VALUE \\
   SRT_MAKE_VERSION_VALUE( \\
      SRT_VERSION_MAJOR, SRT_VERSION_MINOR, SRT_VERSION_PATCH )

#endif // INC_SRT_VERSION_H
"""

X265_MESON = """\
project('x265', 'c', version: '4.1')
cmake = import('cmake')
opts = cmake.subproject_options()
opts.add_cmake_defines({
    'CMAKE_MSVC_RUNTIME_LIBRARY': 'MultiThreaded',
    'CMAKE_POLICY_VERSION_MINIMUM': '3.5',
    'CMAKE_POLICY_DEFAULT_CMP0091': 'NEW',
    'BUILD_SHARED_LIBS': 'OFF',
    'ENABLE_SHARED': 'OFF',
    'GIT_ARCHETYPE': '0',
    'HG_ARCHETYPE': '0',
})
x265_proj = cmake.subproject('x265-cmake', options: opts)
x265_dep = x265_proj.dependency('x265-static')
meson.override_dependency('x265', x265_dep)
"""

SUBRANDR_MESON = """\
project('subrandr', 'c', version: '1.1.0')
cargo = find_program('cargo', required: true)
cc = meson.get_compiler('c')
python = find_program('python3')
# Cargo finds out what is outdated. The stamp must only change along with the library:
# ninja skips the copy and does not link again if it stays the same (or is missing).
subrandr_build = custom_target(
  'subrandr-build',
  output: 'subrandr.stamp',
  build_always_stale: true,
  command: [
    python,
    '-c',
    'import hashlib, pathlib, subprocess, sys; ' +
    'stamp, lib, *command = sys.argv[1:]; ' +
    'subprocess.check_call(command); ' +
    'stamp = pathlib.Path(stamp); ' +
    'new = hashlib.sha256(pathlib.Path(lib).read_bytes()).hexdigest(); ' +
    'old = stamp.read_text() if stamp.is_file() else None; ' +
    'old == new or stamp.write_text(new)',
    '@OUTPUT@',
    meson.current_build_dir() / 'lib' / 'subrandr.lib',
    cargo,
    '-Z', 'unstable-options',
    '-C', '@CURRENT_SOURCE_DIR@',
    'xtask', 'install',
    '--prefix=' + meson.current_build_dir(),
    '--static-library', 'true',
    '--shared-library', 'false'
  ]
)
subrandr_lib = custom_target(
  'subrandr-copy',
  input: subrandr_build,
  output: 'subrandr.lib',
  command: [
    python,
    '-c',
    'import shutil; import sys; shutil.copyfile(sys.argv[1], sys.argv[2])',
    meson.current_build_dir() / 'lib' / 'subrandr.lib', '@OUTPUT@'
  ]
)
harfbuzz = dependency('harfbuzz', default_options: ['freetype=enabled'])
dep = declare_dependency(
  sources: subrandr_build,
  link_with: subrandr_lib,
  dependencies: [
    harfbuzz,
    # those deps are hardcoded, because parsing rustc native-static-libs, would
    # be lots of code for little benefit, those libs won't really change.
    cc.find_library('dbghelp', required: true),
    cc.find_library('kernel32', required: true),
    cc.find_library('ntdll', required: true),
    cc.find_library('userenv', required: true),
    cc.find_library('ws2_32', required: true)
  ],
  compile_args: ['-I' + meson.current_build_dir() / 'include'],
)
meson.override_dependency('subrandr', dep)
"""


SHADERC_PATCH = """\
diff --git a/third_party/CMakeLists.txt b/third_party/CMakeLists.txt
index 9e9d8b1..fecab91 100644
--- a/third_party/CMakeLists.txt
+++ b/third_party/CMakeLists.txt
@@ -92,7 +92,11 @@ if (NOT TARGET glslang)
       # Glslang tests are off by default. Turn them on if testing Shaderc.
       set(GLSLANG_TESTS ON)
     endif()
-    set(GLSLANG_ENABLE_INSTALL $<NOT:${SKIP_GLSLANG_INSTALL}>)
+    if (SKIP_GLSLANG_INSTALL)
+      set(GLSLANG_ENABLE_INSTALL OFF)
+    else()
+      set(GLSLANG_ENABLE_INSTALL ON)
+    endif()
     set(ENABLE_HLSL "${SHADERC_ENABLE_HLSL}")
     add_subdirectory(${SHADERC_GLSLANG_DIR} glslang)
   endif()
"""


# --- Script-owned patch registry -------------------------------------------
#
# Every tracked file this script modifies inside a subproject checkout is
# registered here with the function that transforms the pristine upstream
# content into the patched content. refresh_subprojects() uses this registry
# to decide whether a dirty checkout may be reverted: a file is only reverted
# when its working-tree content is exactly what the registered patch function
# produces from the HEAD content. Anything else is a manual edit and refuses
# the update instead of being silently discarded.

_SHADERC_OLD = "    set(GLSLANG_ENABLE_INSTALL $<NOT:${SKIP_GLSLANG_INSTALL}>)\n"
_SHADERC_NEW = (
    "    if (SKIP_GLSLANG_INSTALL)\n"
    "      set(GLSLANG_ENABLE_INSTALL OFF)\n"
    "    else()\n"
    "      set(GLSLANG_ENABLE_INSTALL ON)\n"
    "    endif()\n"
)


def patch_shaderc_third_party(text: str) -> str:
    """Content form of SHADERC_PATCH for third_party/CMakeLists.txt."""
    if _SHADERC_NEW in text:
        return text
    if _SHADERC_OLD not in text:
        raise RuntimeError("shaderc third_party patch anchor changed")
    return text.replace(_SHADERC_OLD, _SHADERC_NEW, 1)


def patch_x265_version_cmake(text: str) -> str:
    """Skip x265's VCS version detection (the shallow clone has no tags)."""
    if 'elseif(GIT_ARCHETYPE STREQUAL "2")' not in text:
        return text
    return text.replace(
        'elseif(GIT_ARCHETYPE STREQUAL "2")', "elseif(FALSE)"
    ).replace(
        'elseif(HG_ARCHETYPE STREQUAL "2")', "elseif(FALSE)"
    )


def patch_x265_md5(text: str) -> str:
    """C++17 rejects the 'register' storage class in x265's md5.cpp."""
    return text.replace(
        "    register uint32_t a, b, c, d;",
        "    uint32_t a, b, c, d;",
    )


X265_ROOT_CMAKE_SHIM = (
    "cmake_minimum_required(VERSION 3.12)\n"
    "project(x265 C)\n"
    "add_subdirectory(source)\n"
)


def patch_x265_root_cmake(text: str) -> str:
    """The root CMakeLists.txt is replaced entirely by the shim."""
    return X265_ROOT_CMAKE_SHIM


def patch_x265_source_cmake(text: str) -> str:
    """All maintained patches for x265-cmake/source/CMakeLists.txt.

    Factored out of prepare_subprojects() so refresh_subprojects() can verify
    that a dirty checkout carries exactly these script-owned edits and nothing
    else. Each replacement is idempotent: already-patched content passes
    through unchanged.
    """
    # CMP0025/CMP0054 OLD behaviors are removed in newer CMake.
    text = text.replace(
        "cmake_policy(SET CMP0025 OLD)", "cmake_policy(SET CMP0025 NEW)"
    ).replace(
        "cmake_policy(SET CMP0054 OLD)", "cmake_policy(SET CMP0054 NEW)"
    )
    # x265-static never exports its public headers; FFmpeg's version probe
    # needs them. Export source/ and the generated-config build dir from the
    # target (outside the if(NOT MSVC) block, which clang-cl skips).
    text = text.replace(
        "if(NOT MSVC)\n"
        "    set_target_properties(x265-static PROPERTIES OUTPUT_NAME x265)\n"
        "target_include_directories(x265-static PUBLIC\n"
        "  ${CMAKE_CURRENT_SOURCE_DIR}\n"
        "  ${CMAKE_CURRENT_BINARY_DIR}\n"
        ")\n"
        "endif()",
        "if(NOT MSVC)\n"
        "    set_target_properties(x265-static PROPERTIES OUTPUT_NAME x265)\n"
        "endif()\n"
        "target_include_directories(x265-static PUBLIC\n"
        "  ${CMAKE_CURRENT_SOURCE_DIR}\n"
        "  ${CMAKE_CURRENT_BINARY_DIR}\n"
        ")",
    )
    if "target_include_directories(x265-static PUBLIC" not in text:
        text = text.replace(
            "if(EXTRA_LIB)\n"
            "    target_link_libraries(x265-static ${EXTRA_LIB})",
            "target_include_directories(x265-static PUBLIC\n"
            "  ${CMAKE_CURRENT_SOURCE_DIR}\n"
            "  ${CMAKE_CURRENT_BINARY_DIR}\n"
            ")\n"
            "if(EXTRA_LIB)\n"
            "    target_link_libraries(x265-static ${EXTRA_LIB})",
        )
    # GNU-style warning/stack-realign flags leak into the NASM compile via
    # add_definitions(); route the MSVC ones through CMAKE_C/CXX_FLAGS and
    # gate the GCC ones on non-MSVC toolchains.
    if "CMAKE_CXX_FLAGS \"${CMAKE_CXX_FLAGS} /W4 /Ob2 /MP\"" not in text:
        text = text.replace(
            "    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/W4>)  # Full warnings\n"
            "    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/Ob2>) # always inline\n"
            "    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/MP>)  # multithreaded build",
            "    set(CMAKE_CXX_FLAGS \"${CMAKE_CXX_FLAGS} /W4 /Ob2 /MP\")\n"
            "    set(CMAKE_C_FLAGS \"${CMAKE_C_FLAGS} /W4 /Ob2 /MP\")",
        ).replace(
            "    add_definitions(/W4)  # Full warnings\n"
            "    add_definitions(/Ob2) # always inline\n"
            "    add_definitions(/MP)  # multithreaded build",
            "    set(CMAKE_CXX_FLAGS \"${CMAKE_CXX_FLAGS} /W4 /Ob2 /MP\")\n"
            "    set(CMAKE_C_FLAGS \"${CMAKE_C_FLAGS} /W4 /Ob2 /MP\")",
        )
        text = text.replace(
            "if(GCC)\n"
            "    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-Wall -Wextra -Wshadow>)\n",
            "if(GCC AND NOT MSVC)\n"
            "    add_definitions(-Wall -Wextra -Wshadow)\n",
        ).replace(
            "if(GCC)\n"
            "    add_definitions(-Wall -Wextra -Wshadow)\n",
            "if(GCC AND NOT MSVC)\n"
            "    add_definitions(-Wall -Wextra -Wshadow)\n",
        ).replace(
            "        add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-std=gnu++98>)\n",
            "        add_definitions(-std=gnu++98)\n",
        )
    # Skip the GCC-only warning/stack-realign flags for MSVC-like toolchains.
    if "AND NOT MSVC)" not in text:
        text = text.replace(
            "    if (CC_HAS_NO_ARRAY_BOUNDS)",
            "    if (CC_HAS_NO_ARRAY_BOUNDS AND NOT MSVC)",
        ).replace(
            "    if (CC_HAS_STACK_REALIGN)",
            "    if (CC_HAS_STACK_REALIGN AND NOT MSVC)",
        )
    # NASM defines/include paths only reach the asm rules as real target
    # definitions (the Meson CMake converter never sees NASM_FLAGS).
    if "add_definitions(-DARCH_X86_64=1)" not in text:
        text = text.replace(
            'include_directories(. common encoder "${PROJECT_BINARY_DIR}")',
            'include_directories(. common common/x86 encoder "${PROJECT_BINARY_DIR}")',
        ).replace(
            "else(HIGH_BIT_DEPTH)\n"
            "    add_definitions(-DHIGH_BIT_DEPTH=0 -DX265_DEPTH=8)\n"
            "endif(HIGH_BIT_DEPTH)",
            "else(HIGH_BIT_DEPTH)\n"
            "    add_definitions(-DHIGH_BIT_DEPTH=0 -DX265_DEPTH=8)\n"
            "endif(HIGH_BIT_DEPTH)\n"
            "if(X64)\n"
            "    add_definitions(-DARCH_X86_64=1)\n"
            "else()\n"
            "    add_definitions(-DARCH_X86_64=0)\n"
            "endif()\n"
            "if(GCC)\n"
            "    add_definitions(-DHAVE_ALIGNED_STACK=1)\n"
            "else()\n"
            "    add_definitions(-DHAVE_ALIGNED_STACK=0)\n"
            "endif()\n"
            "if(HIGH_BIT_DEPTH)\n"
            "    if(MAIN12)\n"
            "        add_definitions(-DBIT_DEPTH=12)\n"
            "    else()\n"
            "        add_definitions(-DBIT_DEPTH=10)\n"
            "    endif()\n"
            "else()\n"
            "    add_definitions(-DBIT_DEPTH=8)\n"
            "endif()",
        )
    return text


# Maps a refreshable subproject name to {relative path: patch function} for
# every tracked file this script modifies inside that checkout. A subproject
# absent from this map (libjxl-cmake: the script only writes the separate
# libjxl/ shim directory) has no script-owned files and its dirty tree is
# never auto-reverted.
SCRIPT_OWNED_PATCHES: dict[str, dict[str, object]] = {
    "aom-cmake": {
        "CMakeLists.txt": patch_aom_rtcd_order,
    },
    "shaderc_cmake": {
        "third_party/CMakeLists.txt": patch_shaderc_third_party,
    },
    "x265-cmake": {
        "CMakeLists.txt": patch_x265_root_cmake,
        "source/CMakeLists.txt": patch_x265_source_cmake,
        "source/cmake/Version.cmake": patch_x265_version_cmake,
        "source/common/md5.cpp": patch_x265_md5,
    },
}


def _is_branch_revision(revision: str, checkout: Path | None = None) -> bool:
    """Whether a wrap revision follows a branch rather than a pin.

    A full or abbreviated commit SHA is a pin. When the checkout exists, git
    decides whether the name is a branch or a tag. Without a checkout the
    decision falls back to pattern matching: version-shaped names (v1.2.3,
    n12.1.14.1) are tags, everything else is treated as branch-following -
    the safe default, because refreshing a branch-tracking checkout is the
    common case and a wrong "branch" classification only costs a fetch that
    fast-forwards nothing.
    """
    if re.fullmatch(r"[0-9a-fA-F]{7,40}", revision):
        return False
    if checkout is not None and (checkout / ".git").exists():
        for ref in (f"refs/heads/{revision}", f"refs/remotes/origin/{revision}"):
            proc = subprocess.run(
                ["git", "-C", str(checkout), "rev-parse", "--verify", "--quiet", ref],
                capture_output=True,
            )
            if proc.returncode == 0:
                return True
        proc = subprocess.run(
            ["git", "-C", str(checkout), "rev-parse", "--verify", "--quiet",
             f"refs/tags/{revision}"],
            capture_output=True,
        )
        if proc.returncode == 0:
            return False
    if re.fullmatch(r"[A-Za-z]?\d+(\.\d+)+([-.]\w+)*", revision):
        return False
    return True


def _parse_wrap_git_revision(wrap_path: Path) -> tuple[str, str] | None:
    """Parse a .wrap file for its git revision, following wrap-redirects.

    Returns (subproject directory name, revision) for [wrap-git] wraps, or
    None for wrap-file wraps and unparseable/looping redirects. The
    subproject name comes from the wrap file's own stem, which is the
    directory Meson materializes the checkout into.
    """
    seen: set[Path] = set()
    current = wrap_path
    while current.is_file() and current not in seen:
        seen.add(current)
        try:
            text = current.read_text(encoding="utf-8", errors="replace")
        except OSError:
            return None
        if "[wrap-redirect]" in text:
            match = re.search(r"^filename\s*=\s*(\S+)", text, re.MULTILINE)
            if not match:
                return None
            current = current.parent / match.group(1)
            continue
        if "[wrap-git]" in text:
            match = re.search(r"^revision\s*=\s*(\S+)", text, re.MULTILINE)
            revision = match.group(1) if match else "master"
            name = current.stem
            return (name, revision)
        return None
    return None


def branch_tracking_subprojects() -> set[str]:
    """Derive the set of branch-following subproject checkouts.

    Sources, in order: the WRAP_FILES templates this script writes, the
    effective on-disk wrap graph (including wrapdb wraps and wrap-redirect
    chains such as gperf -> fontconfig's subprojects/gperf.wrap), and the
    explicit clone_if_missing() sites that follow their remote's default
    branch. Pinned revisions (commit SHAs, tags) are excluded.

    WRAP_FILES templates are authoritative: prepare_subprojects() rewrites
    those wrap files from the templates on every run, so an on-disk wrap
    that has drifted from its template (e.g. vulkan-loader.wrap edited to
    revision=main, which would re-break FFmpeg's hwcontext_vulkan.c) must
    not make a pinned checkout refreshable. On-disk wraps only contribute
    subprojects that have no template. Only subprojects with an actual git
    checkout on disk are included - a wrap whose directory is a shim (no
    .git, e.g. the x265/ meson.build shim next to the real x265-cmake
    checkout) is not refreshable.
    """
    names: set[str] = set()
    template_subprojects: set[str] = set()
    for name, template in WRAP_FILES.items():
        content = template.format(ffmpeg=FFMPEG_REVISION)
        match = re.search(r"^revision\s*=\s*(\S+)", content, re.MULTILINE)
        revision = match.group(1) if match else "master"
        subproject = name[: -len(".wrap")] if name.endswith(".wrap") else name
        template_subprojects.add(subproject)
        checkout = SUBPROJECTS / subproject
        # Only real git checkouts are refreshable; a wrap whose directory
        # is a shim (no .git) or does not exist yet must not be refreshed.
        # (Consistent with the on-disk loop below.)
        if not (checkout / ".git").exists():
            continue
        if _is_branch_revision(revision, checkout):
            names.add(subproject)
    if SUBPROJECTS.is_dir():
        for wrap_path in sorted(SUBPROJECTS.glob("*.wrap")):
            parsed = _parse_wrap_git_revision(wrap_path)
            if parsed is None:
                continue
            subproject, revision = parsed
            # Template pins override stale on-disk drift.
            if subproject in template_subprojects:
                continue
            checkout = SUBPROJECTS / subproject
            # Only real git checkouts are refreshable; a wrap whose
            # directory is a shim (no .git) must not be refreshed.
            if not (checkout / ".git").exists():
                continue
            if _is_branch_revision(revision, checkout):
                names.add(subproject)
    # Explicit clones without a --branch follow the remote's default branch.
    names |= {"shaderc_cmake", "x265-cmake", "subrandr"}
    # libplacebo is owned by ensure_libplacebo() (fork branch, not the wrap).
    names.discard("libplacebo")
    return names


def refresh_subprojects(only: list[str] | None = None) -> None:
    """Fast-forward the wrap checkouts to their upstream branches.

    CI clones from scratch, so it compiles the current branch heads of the
    subprojects whose wraps follow a branch. An existing local tree otherwise
    keeps whatever it cloned months ago, which is how a local build silently
    diverges from the release it is supposed to reproduce.

    Only fast-forwards: a checkout with local commits or a dirty tree is left
    alone (and said so in the log), because rewriting it is `TOOLS/subproject-git.py`'s
    job, where the pushing happens. libplacebo is skipped - ensure_libplacebo()
    owns that checkout and its branch.

    A dirty tree is only reverted when every modified file is registered in
    SCRIPT_OWNED_PATCHES and its content is exactly what the registered patch
    function produces from the HEAD content - i.e. the tree carries nothing
    but this script's own build-time patches, which prepare_subprojects()
    re-applies right after. Any other modification refuses the update with a
    clear file list; manual edits are never stashed or discarded.
    """

    def sync_submodules(path: Path) -> None:
        """Move a checkout's submodules back to the commits it records.

        Updating or resetting a superproject does not move its submodules, so
        libjxl ends up with brotli/sjpeg at the previous commits - shown as
        modified, and compiled at whatever happens to be checked out. A failure
        here aborts the build: compiling stale submodule content silently is
        worse than stopping.
        """
        if not (path / ".gitmodules").is_file():
            return
        sync = run(["git", "submodule", "sync", "--recursive"], cwd=path, check=False)
        if sync.returncode != 0:
            raise RuntimeError(
                f"subproject {path.name}: 'git submodule sync' failed; "
                "refusing to configure against stale submodule content"
            )
        update = run(
            ["git", "submodule", "update", "--init", "--recursive"],
            cwd=path,
            check=False,
        )
        if update.returncode != 0:
            raise RuntimeError(
                f"subproject {path.name}: 'git submodule update' failed; "
                "refusing to configure against stale submodule content"
            )

    def verified_script_owned_revert(path: Path) -> bool:
        """Revert exactly the script-owned modifications in a dirty checkout.

        Returns True when the tree is clean afterwards (either it was clean
        already or every modification was verified as script-owned and
        reverted). Returns False when manual edits are present; the caller
        must skip the update. Raises on git failures.
        """
        status = run(
            ["git", "status", "--porcelain", "--untracked-files=no"],
            cwd=path,
            check=False,
            stream=False,
        )
        if status.returncode != 0:
            raise RuntimeError(
                f"subproject {path.name}: 'git status' failed: {status.stderr.strip()}"
            )
        # Do NOT .strip() the full output: the leading space of the first
        # porcelain status column (" M file") is significant. Strip only
        # trailing newlines and skip empty lines.
        raw_lines = status.stdout.splitlines()
        dirty_lines = [l for l in raw_lines if l.strip()]
        if not dirty_lines:
            return True
        dirty = "\n".join(dirty_lines)
        owned = SCRIPT_OWNED_PATCHES.get(path.name, {})
        if not owned:
            log(
                f"subproject {path.name}: dirty work tree with no script-owned "
                f"files registered; not updated. Modified files:\n{dirty}"
            )
            return False
        modified = []
        for line in dirty_lines:
            # Porcelain v1: two status columns, a space, then the path.
            # line[0:2] is the XY status, line[2] is the separator space.
            modified.append(line[3:])
        unknown = [f for f in modified if f not in owned]
        if unknown:
            log(
                f"subproject {path.name}: manual edits in non-script-owned "
                f"files; not updated. Refusing to discard:\n"
                + "\n".join(f"  {f}" for f in unknown)
            )
            return False
        # Every modified file is script-owned; verify the content is exactly
        # what the patch function produces from HEAD before reverting.
        for relpath in modified:
            patch_fn = owned[relpath]
            pristine = run(
                ["git", "show", f"HEAD:{relpath}"],
                cwd=path,
                check=False,
                stream=False,
            )
            if pristine.returncode != 0:
                log(
                    f"subproject {path.name}: cannot read HEAD:{relpath}; "
                    "not updated"
                )
                return False
            try:
                expected = patch_fn(pristine.stdout)
            except RuntimeError as exc:
                log(
                    f"subproject {path.name}: patch anchor drift in {relpath} "
                    f"({exc}); not updated"
                )
                return False
            actual = (path / relpath).read_text(encoding="utf-8", errors="replace")
            if actual != expected:
                log(
                    f"subproject {path.name}: {relpath} differs from the "
                    "script-owned patch content (manual edit?); not updated"
                )
                return False
        # All modifications verified as script-owned; revert only those files.
        revert = run(
            ["git", "checkout", "--", *modified],
            cwd=path,
            check=False,
        )
        if revert.returncode != 0:
            raise RuntimeError(
                f"subproject {path.name}: 'git checkout' of script-owned files failed"
            )
        log(
            f"subproject {path.name}: reverted verified script-owned patches "
            f"({', '.join(modified)}) to update"
        )
        # Never clear the dirty flag without reverifying.
        status = run(
            ["git", "status", "--porcelain", "--untracked-files=no"],
            cwd=path,
            check=False,
            stream=False,
        )
        if status.returncode != 0:
            raise RuntimeError(
                f"subproject {path.name}: 'git status' re-check failed"
            )
        remaining = status.stdout.strip()
        if remaining:
            log(
                f"subproject {path.name}: still dirty after revert; not updated:\n"
                f"{remaining}"
            )
            return False
        return True

    refreshable = branch_tracking_subprojects()
    refreshed = []
    for path in sorted(SUBPROJECTS.iterdir()):
        if not (path / ".git").exists() or path.name == "libplacebo":
            continue
        if path.name not in refreshable:
            continue
        if only is not None and path.name not in only:
            continue
        before = run(
            ["git", "describe", "--tags", "--always"],
            cwd=path,
            check=False,
            stream=False,
        ).stdout.strip()
        fetch = run(["git", "fetch", "--tags", "--prune", "origin"], cwd=path, check=False)
        if fetch.returncode != 0:
            log(f"subproject {path.name}: fetch failed, keeping it as is")
            continue
        track = run(
            ["git", "rev-parse", "--abbrev-ref", "--symbolic-full-name", "@{u}"],
            cwd=path,
            check=False,
            stream=False,
        ).stdout.strip()
        if not track:
            # Detached HEAD (a pinned wrap): nothing to fast-forward.
            continue
        behind = run(
            ["git", "rev-list", "--count", f"HEAD..{track}"],
            cwd=path,
            check=False,
            stream=False,
        ).stdout.strip()
        if behind in ("", "0"):
            # Up to date; leave build-applied patches alone, but repair
            # submodule drift so the build sees the commits libjxl records.
            sync_submodules(path)
            continue
        # Untracked files do not block a fast-forward: Meson leaves its wrap
        # hash file inside the checkout, and build artifacts live there too.
        if not verified_script_owned_revert(path):
            continue
        merge = run(["git", "merge", "--ff-only", track], cwd=path, check=False)
        if merge.returncode != 0:
            log(f"subproject {path.name}: {track} diverged, not updated (local commits?)")
            continue
        sync_submodules(path)
        after = run(
            ["git", "describe", "--tags", "--always"],
            cwd=path,
            check=False,
            stream=False,
        ).stdout.strip()
        if after != before:
            refreshed.append(f"{path.name} {before} -> {after}")
    if refreshed:
        log("subprojects updated: " + ", ".join(refreshed))
    else:
        log("subprojects already current")


def prepare_subprojects(update: bool) -> Path:
    SUBPROJECTS.mkdir(parents=True, exist_ok=True)
    ensure_libplacebo(update)
    update_meson_wraps()

    for name, template in WRAP_FILES.items():
        content = template.format(ffmpeg=FFMPEG_REVISION)
        write_if_changed(SUBPROJECTS / name, content)

    clone_if_missing("shaderc_cmake", "https://github.com/google/shaderc")
    # x265's CMakeLists lives in source/; clone explicitly (like shaderc)
    # and shim the root CMakeLists.
    clone_if_missing("x265-cmake", "https://github.com/videolan/x265")
    # All x265 source patches live in the SCRIPT_OWNED_PATCHES-registered
    # functions so refresh_subprojects() can verify a dirty checkout carries
    # exactly these edits and nothing else.
    write_if_changed(SUBPROJECTS / "x265-cmake/CMakeLists.txt", X265_ROOT_CMAKE_SHIM)
    x265_version = SUBPROJECTS / "x265-cmake/source/cmake/Version.cmake"
    if x265_version.is_file():
        write_if_changed(
            x265_version,
            patch_x265_version_cmake(x265_version.read_text(encoding="utf-8")),
        )
    x265_cmake = SUBPROJECTS / "x265-cmake/source/CMakeLists.txt"
    if x265_cmake.is_file():
        write_if_changed(
            x265_cmake,
            patch_x265_source_cmake(x265_cmake.read_text(encoding="utf-8")),
        )
    x265_md5 = SUBPROJECTS / "x265-cmake/source/common/md5.cpp"
    if x265_md5.is_file():
        write_if_changed(
            x265_md5,
            patch_x265_md5(x265_md5.read_text(encoding="utf-8")),
        )
    write_if_changed(SUBPROJECTS / "shaderc_cmake/p.diff", SHADERC_PATCH)
    write_if_changed(SUBPROJECTS / "shaderc/meson.build", SHADERC_MESON)
    write_if_changed(SUBPROJECTS / "spirv-cross-c-shared/meson.build", SPIRV_CROSS_MESON)
    write_if_changed(SUBPROJECTS / "vulkan/meson.build", VULKAN_MESON)
    write_if_changed(SUBPROJECTS / "libjxl/meson.build", LIBJXL_MESON)
    write_if_changed(SUBPROJECTS / "aom/meson.build", AOM_MESON)
    # Materialize AOM so its RTCD build order is patched before setup.
    run(["meson", "subprojects", "download", "aom-cmake"])
    prepare_aom_rtcd_order()
    for name, shim in (
        ("vpl", VPL_MESON),
        ("srt", SRT_MESON),
        ("x265", X265_MESON),
    ):
        write_if_changed(SUBPROJECTS / name / "meson.build", shim)

    # FFmpeg discovers these dependencies through the WrapDB fallback while
    # configuring a nested subproject. Materialize them at the root first so
    # the compatibility patches below are applied before that nested configure
    # starts. In particular, Opus selects MSVC's empty intrinsic flag lists for
    # clang-cl unless its meson.build is patched before configuration.
    run(["meson", "subprojects", "download", "openal-soft"])
    run(["meson", "subprojects", "download", "opus"])
    run(["meson", "subprojects", "download", "rubberband"])

    # SRT installs its public headers under include/srt/, but the source
    # tree keeps them in srtcore/. FFmpeg includes <srt/srt.h>, so expose a
    # forwarding header at the checkout root (idempotent write).
    # Clone before creating the forwarding directory: otherwise the header
    # write makes Meson treat srt-cmake as an existing, incomplete CMake
    # subproject and it will not materialize the wrap source tree.
    clone_if_missing(
        "srt-cmake",
        "https://github.com/Haivision/srt",
        "v1.5.4",
    )
    write_if_changed(
        SUBPROJECTS / "srt-cmake/srt/srt.h",
        "#pragma once\n#include \"../srtcore/srt.h\"\n",
    )
    write_if_changed(SUBPROJECTS / "srt-cmake/srt/version.h", SRT_VERSION_H)
    stale_srt_version = SUBPROJECTS / "srt-cmake/srtcore/version.h"
    if stale_srt_version.is_file():
        stale_srt_version.unlink()
        log(f"removed stale {stale_srt_version.relative_to(ROOT)}")

    # oneVPL keeps its public headers under api/vpl/, but FFmpeg's QSV
    # sources include <mfxvideo.h>/<mfxjpeg.h>/... (bare). api/ is on the
    # VPL dependency's include path, so expose forwarding headers there.
    # Clone before creating the forwarding directory: otherwise the header
    # write makes Meson treat vpl-cmake as an existing, incomplete CMake
    # subproject and it will not materialize the wrap source tree.
    clone_if_missing(
        "vpl-cmake",
        "https://github.com/oneapi-src/oneVPL",
        "v2023.4.0",
    )
    for bare_mfx in (
        "mfxvideo.h",
        "mfxdispatcher.h",
        "mfxjpeg.h",
        "mfxvp8.h",
        "mfxstructures.h",
    ):
        write_if_changed(
            SUBPROJECTS / "vpl-cmake/api" / bare_mfx,
            f"#pragma once\n#include \"vpl/{bare_mfx}\"\n",
        )

    if not (SUBPROJECTS / "subrandr").is_dir():
        clone_if_missing("subrandr", "https://github.com/afishhh/subrandr")
    write_if_changed(SUBPROJECTS / "subrandr/meson.build", SUBRANDR_MESON)

    # rubberband 4.0's meson.build never overrides the 'rubberband'
    # dependency, so consumers with --wrap-mode=forcefallback cannot find
    # it. Export the static objlib dependency at the end of the file with
    # its public headers; upstream's plain objlib dep omits include dirs,
    # which leaves FFmpeg unable to resolve <rubberband/rubberband-c.h>.
    rubberband_meson = SUBPROJECTS / "rubberband/meson.build"
    if rubberband_meson.is_file():
        text = rubberband_meson.read_text(encoding="utf-8")
        if "rubberband_parity_dep" not in text:
            text = text.replace(
                "meson.override_dependency('rubberband', rubberband_objlib_dep)",
                "rubberband_parity_dep = declare_dependency(\n"
                "  link_with: rubberband_objlib,\n"
                "  include_directories: '.',\n"
                ")\n"
                "meson.override_dependency('rubberband', rubberband_parity_dep)",
            )
            if "rubberband_parity_dep" not in text:
                text = text.rstrip() + (
                    "\n\nrubberband_parity_dep = declare_dependency(\n"
                    "  link_with: rubberband_objlib,\n"
                    "  include_directories: '.',\n"
                    ")\n"
                    "meson.override_dependency('rubberband', rubberband_parity_dep)\n"
                )
            write_if_changed(rubberband_meson, text)

    # opus's wrap selects x86 intrinsic flags via get_argument_syntax() ==
    # 'msvc', which is also true for clang-cl; clang-cl then gets no -msse*
    # flags and the SSE4.1/AVX2 sources fail to compile. Key the selection
    # on the actual compiler id instead.
    opus_meson = SUBPROJECTS / "opus-1.6.1/meson.build"
    if opus_meson.is_file():
        text = opus_meson.read_text(encoding="utf-8")
        text = text.replace(
            "      intrin_args = cc.get_argument_syntax() == 'msvc' ? "
            "intrin[5] : intrin[4]",
            "      intrin_args = cc.get_id() == 'msvc' ? intrin[5] : intrin[4]",
        )
        write_if_changed(opus_meson, text)

    # openal-soft's meson.build probes dlfcn.h with its (internal) dl
    # dependency; Meson rejects internal deps in has_header(). dlfcn.h only
    # exists in the dlfcn-win32 subproject and is not used on Windows, so
    # probe it without the dependency (the probe then simply fails).
    openal_meson = SUBPROJECTS / "openal-soft-1.24.3/meson.build"
    if openal_meson.is_file():
        text = openal_meson.read_text(encoding="utf-8")
        text = text.replace(
            "  'dlfcn.h': dl_dep,",
            "  'dlfcn.h': [],",
        )
        write_if_changed(openal_meson, text)

    # SDL2 probes headers with subproject-internal deps (libusb), which Meson
    # rejects in check_header(). Filter internal deps out of the probes.
    sdl2_meson = SUBPROJECTS / "SDL2-2.32.8/meson.build"
    if sdl2_meson.is_file():
        text = sdl2_meson.read_text(encoding="utf-8")
        if "dependencies: _ext_deps" not in text:
            text = text.replace(
                "  _deps = _spec.get('deps', [])\n"
                "  if not cc.check_header(\n"
                "    _hdr,\n"
                "    dependencies: _deps,\n"
                "  )",
                "  _deps = _spec.get('deps', [])\n"
                "  _ext_deps = []\n"
                "  foreach _dep : _deps\n"
                "    if _dep.type_name() != 'internal'\n"
                "      _ext_deps += _dep\n"
                "    endif\n"
                "  endforeach\n"
                "  if not cc.check_header(\n"
                "    _hdr,\n"
                "    dependencies: _ext_deps,\n"
                "  )",
            ).replace(
                "      dependencies: _deps,\n"
                "      prefix: sane_std,\n",
                "      dependencies: _ext_deps,\n"
                "      prefix: sane_std,\n",
            )
            write_if_changed(sdl2_meson, text)
    sdl2_options = SUBPROJECTS / "SDL2-2.32.8/meson_options.txt"
    if sdl2_options.is_file():
        text = sdl2_options.read_text(encoding="utf-8")
        if "value: 'disabled'" not in text:
            text = text.replace(
                "    'use_video_wayland',\n"
                "    type: 'feature',\n",
                "    'use_video_wayland',\n"
                "    type: 'feature',\n"
                "    value: 'disabled',\n",
            ).replace(
                "    'use_video_wayland_libdecor',\n"
                "    type: 'feature',\n",
                "    'use_video_wayland_libdecor',\n"
                "    type: 'feature',\n"
                "    value: 'disabled',\n",
            )
            write_if_changed(sdl2_options, text)

    # Download Vulkan-Loader early so we can strip its CFG/CET linker flags.
    run(["meson", "subprojects", "download", "vulkan-loader"])
    # Materialize FFmpeg before applying its compatibility patches. Meson
    # otherwise downloads the nested subproject only during setup, after this
    # preparation phase has already passed.
    run(["meson", "subprojects", "download", "ffmpeg"])
    check_ffmpeg_revision_current()
    prepare_ffmpeg_d3d12_mpeg2()
    prepare_ffmpeg_d3d12_reference_only()
    prepare_ffmpeg_d3d11va_sync()
    # The FFmpeg meson port enables libshaderc through a 'spirv_library'
    # check, but its options_map lacks the mapping, so
    # `-Dffmpeg:libshaderc=enabled` fails with "Option spirv_library does
    # not exist". Map it onto the libshaderc option.
    ffmpeg_meson = SUBPROJECTS / "ffmpeg/meson.build"
    if ffmpeg_meson.is_file():
        text = ffmpeg_meson.read_text(encoding="utf-8")
        text = patch_ffmpeg_d3d12_reference_query(text)
        # avutil_configuration() must not tell where the source tree is.
        text = text.replace(
            "ffmpeg_configuration = meson.build_options().strip()\n",
            "ffmpeg_configuration = meson.build_options().strip()"
            ".replace(meson.global_source_root(), '.')"
            ".replace(meson.global_source_root().replace('/', '\\\\'), '.')\n")
        if "  'spirv_library' : 'libshaderc'," not in text:
            text = text.replace(
                "  'cuda_sdk' : 'ff_cuda_sdk',",
                "  'cuda_sdk' : 'ff_cuda_sdk',\n"
                "  'spirv_library' : 'libshaderc',",
            )
        # Collapse any duplicate entries left over from earlier patched runs.
        duplicate = (
            "  'spirv_library' : 'libshaderc',\n"
            "  'spirv_library' : 'libshaderc',"
        )
        while duplicate in text:
            text = text.replace(
                duplicate, "  'spirv_library' : 'libshaderc',"
            )
        # The manual libass check calls cc.has_header() with the dependency,
        # which Meson rejects for internal (subproject) dependencies. Our
        # libass is built in-tree with the same toolchain, so the Windows ABI
        # link probe can be skipped for internal deps.
        text = text.replace(
            "  if test_libass_dep.found() and cc.has_header('iconv.h', "
            "dependencies: test_libass_dep) and host_system == 'windows'",
            "  if test_libass_dep.found() and test_libass_dep.type_name() != "
            "'internal' and cc.has_header('iconv.h', dependencies: "
            "test_libass_dep) and host_system == 'windows'",
        )
        # libshaderc is checked under the 'spirv_library' name; the final
        # autodetect validation looks up 'libshaderc', which is otherwise
        # never set in the enabled path.
        if "conf.set('libshaderc', conf.get('spirv_library'))" not in text:
            text = text.replace(
                "else\n"
                "  conf.set10('libglslang', false)\n"
                "  conf.set10('libshaderc', false)\n"
                "  conf.set10('spirv_library', false)\n"
                "  conf.set10('spirv_compiler', false)\n"
                "endif\n",
                "else\n"
                "  conf.set10('libglslang', false)\n"
                "  conf.set10('libshaderc', false)\n"
                "  conf.set10('spirv_library', false)\n"
                "  conf.set10('spirv_compiler', false)\n"
                "endif\n"
                "\n"
                "conf.set('libshaderc', conf.get('spirv_library'))\n",
            )
        # The libwebp check is named libwebp_encoder, so the 'libwebp' lib
        # feature never enters the config and the resolver zeroes it.
        if "conf.set('libwebp', conf.get('libwebp_encoder'))" not in text:
            text = text.replace(
                "conf.set('libshaderc', conf.get('spirv_library'))\n",
                "conf.set('libshaderc', conf.get('spirv_library'))\n"
                "conf.set('libwebp', conf.get('libwebp_encoder'))\n",
            )
        # Fix the port's error() call so the requested-but-missing library is
        # actually named (Meson's error() takes no .format()).
        text = text.replace(
            "    error('@0@ requested but not found').format(lib)",
            "    error('@0@ requested but not found'.format(lib))",
        )
        # libmysofa is checked as a raw component (cc.find_library('mysofa')),
        # which cannot resolve a Meson subproject. Convert it to a pkg-config
        # check so the wrapdb fallback is used.
        mysofa_target_8 = "  ['libmysofa', ['mysofa.h'], ['mysofa_load'], ['mysofa']],\n"
        mysofa_target_9 = (
            "  ['libmysofa', ['mysofa.h'], ['mysofa_load'], ['mysofa'],\n"
            "    {'preconditions': ['zlib'], 'extra_deps': ['zlib_extra_deps']}],\n"
        )
        if mysofa_target_8 in text:
            text = text.replace(mysofa_target_8, "")
            text = text.replace(
                "  ['libass', ['ass/ass.h'], ['ass_library_init'], "
                "{'pkg': 'libass', 'version': '>= 0.11.0'}],",
                "  ['libass', ['ass/ass.h'], ['ass_library_init'], "
                "{'pkg': 'libass', 'version': '>= 0.11.0'}],\n"
                "  ['libmysofa', ['mysofa.h'], ['mysofa_load'], "
                "{'pkg': 'libmysofa'}],",
            )
        elif mysofa_target_9 in text:
            text = text.replace(mysofa_target_9, "")
            text = text.replace(
                "  ['libass', ['ass/ass.h'], ['ass_library_init'], "
                "{'pkg': 'libass', 'version': '>= 0.11.0'}],",
                "  ['libass', ['ass/ass.h'], ['ass_library_init'], "
                "{'pkg': 'libass', 'version': '>= 0.11.0'}],\n"
                "  ['libmysofa', ['mysofa.h'], ['mysofa_load'], "
                "{'pkg': 'libmysofa'}],",
            )
        # The port never probes for the AMF headers; its manual check only
        # validates the version once conf.amf is already 1, so an explicit
        # -Dffmpeg:amf=enabled always fails. Gate the version probe on the
        # option instead (header presence comes from the global -I c_args).
        if "if conf.get('amf') == 1" in text:
            text = text.replace(
                "if conf.get('amf') == 1",
                "if get_option('amf').allowed()",
            )
        # cc.links() returns a boolean, which Meson renders as a bare
        # `#define amf` that the dependency resolver cannot parse (it needs
        # an explicit 1/0). Use set10 like the other feature probes.
        if "conf.set10('amf', cc.links" not in text:
            text = text.replace(
                "conf.set('amf', cc.links(cpp_cond.format('AMF/core/Version.h',",
                "conf.set10('amf', cc.links(cpp_cond.format('AMF/core/Version.h',",
            )
        # The libvpl branch only probes struct_mfxConfigInterface; the
        # mfx_codec_vp9 feature (vp9_qsv_encoder dep) is only probed in the
        # libmfx branch. Probe it for oneVPL too. MFX_CODEC_VP9 is an enum
        # constant (not a macro), so use a compile check. Meson rejects
        # subproject (internal) deps in probe methods, so pass the include
        # path explicitly.
        vpl_probe_args = (
            "args: ['-I' + meson.current_source_dir() / '../vpl-cmake/api'],"
        )
        text = text.replace(
            "  conf.set10('mfx_codec_vp9', cc.compiles(\n"
            "    '#include <vpl/mfxdefs.h>\\n"
            "#include <vpl/mfxstructures.h>\\n"
            "int main(void) { return MFX_CODEC_VP9; }',\n"
            "    dependencies: libvpl_extra_deps,\n"
            "    name: 'mfx_codec_vp9'))",
            "  conf.set10('mfx_codec_vp9', cc.compiles(\n"
            "    '#include <vpl/mfxdefs.h>\\n"
            "#include <vpl/mfxstructures.h>\\n"
            "int main(void) { return MFX_CODEC_VP9; }',\n"
            "    " + vpl_probe_args + "\n"
            "    name: 'mfx_codec_vp9'))",
        )
        text = text.replace(
            "  conf.set10('mfx_codec_vp9', "
            "cc.has_header_symbol('vpl/mfxstructures.h', 'MFX_CODEC_VP9'))",
            "  conf.set10('mfx_codec_vp9', cc.compiles(\n"
            "    '#include <vpl/mfxdefs.h>\\n"
            "#include <vpl/mfxstructures.h>\\n"
            "int main(void) { return MFX_CODEC_VP9; }',\n"
            "    " + vpl_probe_args + "\n"
            "    name: 'mfx_codec_vp9'))",
        )
        if "conf.set10('mfx_codec_vp9'," not in text:
            text = text.replace(
                "  conf.set10('struct_mfxConfigInterface'.to_lower(), "
                "cc.has_header_symbol('vpl/mfxvideo.h', "
                "'struct mfxConfigInterface', prefix: '#include <vpl/mfxdefs.h>'))",
                "  conf.set10('struct_mfxConfigInterface'.to_lower(), "
                "cc.has_header_symbol('vpl/mfxvideo.h', "
                "'struct mfxConfigInterface', prefix: '#include <vpl/mfxdefs.h>'))\n"
                "  conf.set10('mfx_codec_vp9', cc.compiles(\n"
                "    '#include <vpl/mfxdefs.h>\\n"
                "#include <vpl/mfxstructures.h>\\n"
                "int main(void) { return MFX_CODEC_VP9; }',\n"
                "    " + vpl_probe_args + "\n"
                "    name: 'mfx_codec_vp9'))",
            )
        # The port's manual libx265 version check runs without the x265
        # dependency, so x265.h/x265_config.h are never on the probe's
        # include path and the encoder gets disabled. Pass the include
        # paths explicitly (probe methods reject subproject deps).
        x265_probe = (
            "args: ['-I' + meson.current_source_dir() / '../x265-cmake/source',\n"
            "      '-I' + meson.global_build_root() "
            "/ 'subprojects/x265-cmake/__CMake_build/source'],"
        )
        text = text.replace(
            "  if not cc.links(cpp_cond.format('x265.h', 'X265_BUILD >= 89'), "
            "dependencies: libx265_extra_deps, name: 'libx265 version')",
            "  if not cc.links(cpp_cond.format('x265.h', 'X265_BUILD >= 89'), "
            + x265_probe + "\n"
            "    name: 'libx265 version')",
        )
        if "x265-cmake/source'," not in text:
            text = text.replace(
                "  if not cc.links(cpp_cond.format('x265.h', 'X265_BUILD >= 89'), "
                "name: 'libx265 version')",
                "  if not cc.links(cpp_cond.format('x265.h', 'X265_BUILD >= 89'), "
                + x265_probe + "\n"
                "    name: 'libx265 version')",
            )
        # libavutil's hwcontext sources (qsv, vulkan, ...) use external
        # library headers, but the port never aggregates avutil's flattened
        # component deps, so hwcontext_qsv.c gets no libvpl include/link
        # deps. Do the same aggregation the other libraries get.
        if "libavutil_flattened_deps = []" not in text:
            text = text.replace(
                "subdir('libavutil')\n",
                "subdir('libavutil')\n\n"
                "libavutil_flattened_deps = []\n"
                "foreach comp : libavutil_optional_sources.keys()\n"
                "  libavutil_flattened_deps += "
                "get_variable('@0@_flattened_deps'.format(comp.strip('!')), [])\n"
                "endforeach\n",
            )
        write_if_changed(ffmpeg_meson, text)

        # The d3d12va_encode feature lists an 'id3d12videoencoder' dep that
        # has no corresponding check in this port, which keeps the d3d12va
        # encoders disabled. The d3d12_encoder_feature compile check already
        # covers the encoder API, so drop the dangling dep.
        ffmpeg_depgraph = SUBPROJECTS / "ffmpeg/depgraph.py"
        if ffmpeg_depgraph.is_file():
            dg_text = ffmpeg_depgraph.read_text(encoding="utf-8")
            dg_text = dg_text.replace("'id3d12videoencoder',\n", "")
            dg_text = dg_text.replace(
                "['d3d12va', 'd3d12va_av1_headers']",
                "['d3d12va']",
            )
            # av1_cuvid/av1_nvdec/av1_nvenc reference header features
            # (cuvidav1picparams, nv_enc_pic_params_av1) that have no checks
            # in this port. The AV1 pic-param structs exist in the pinned
            # nv-codec-headers, so drop the dangling deps.
            dg_text = dg_text.replace(
                "['cuvid', 'cuvidav1picparams']",
                "['cuvid']",
            )
            dg_text = dg_text.replace(
                "['nvdec', 'cuvidav1picparams']",
                "['nvdec']",
            )
            dg_text = dg_text.replace(
                "['nvenc', 'nv_enc_pic_params_av1']",
                "['nvenc']",
            )
            # drawtext is gated on libharfbuzz, but this port has no
            # libharfbuzz option/check; the filter works with freetype alone.
            dg_text = dg_text.replace(
                "['libfreetype', 'libharfbuzz']",
                "['libfreetype']",
            )
            # The D3D12 filters reference video processor / motion estimator
            # checks that do not exist in the port; the SDK headers behind
            # them are verified by the actual compile.
            dg_text = dg_text.replace(
                "{'deps': ['d3d12va', 'id3d12videoprocessor']}",
                "{'deps': ['d3d12va']}",
            )
            dg_text = re.sub(
                r"'mestimate_d3d12_filter': \{[^}]+\},",
                "'mestimate_d3d12_filter': {'deps': ['d3d12va']},",
                dg_text,
            )
            write_if_changed(ffmpeg_depgraph, dg_text)
            # dxva2 lists ole32/user32 deps that this port never probes (no
            # checks define them), so the feature always resolves to 0. Both
            # are unconditional system libraries on Windows.
            if "'ole32'" in dg_text:
                dg_text = dg_text.replace(
                    "'dxva2': {'deps': ['dxva2api_h',\n"
                    "                    'dxva2_configpicturedecode',\n"
                    "                    'ole32',\n"
                    "                    'user32']},",
                    "'dxva2': {'deps': ['dxva2api_h',\n"
                    "                    'dxva2_configpicturedecode']},",
                )
            write_if_changed(ffmpeg_depgraph, dg_text)
            # The port wires most QSV components to the legacy libmfx
            # (Intel Media SDK) dependency, so oneVPL (libvpl) never enables
            # them. This build uses oneVPL only; rewire the QSV graph (and
            # the avutil suggest list) accordingly.
            dg_text = dg_text.replace(
                "'deps': ['libmfx']", "'deps': ['libvpl']"
            ).replace(
                "'deps': ['libmfx', 'mfx_codec_vp9']",
                "'deps': ['libvpl', 'mfx_codec_vp9']",
            ).replace(
                "'libmfx',\n", "'libvpl',\n"
            )
            write_if_changed(ffmpeg_depgraph, dg_text)
            # avcodec/avfilter compile lcms2-dependent sources (fflcms2.h,
            # iccdetect/iccgen) but their 'suggest' lists lack lcms2, so the
            # include/link deps never reach the library targets.
            if "'suggest': ['libm', 'stdatomic', 'zlib', 'lcms2']" not in dg_text:
                dg_text = dg_text.replace(
                    "'suggest': ['libm', 'stdatomic', 'zlib']",
                    "'suggest': ['libm', 'stdatomic', 'zlib', 'lcms2']",
                )
            if (
                "'suggest': ['libm', 'stdatomic', 'zlib', 'spirv_library', 'lcms2']"
                not in dg_text
            ):
                dg_text = dg_text.replace(
                    "'suggest': ['libm', 'stdatomic', 'zlib', 'spirv_library']",
                    "'suggest': ['libm', 'stdatomic', 'zlib', 'spirv_library', "
                    "'lcms2']",
                )
            write_if_changed(ffmpeg_depgraph, dg_text)
    cmake_lists = SUBPROJECTS / "vulkan-loader/CMakeLists.txt"
    if cmake_lists.is_file():
        text = cmake_lists.read_text(encoding="utf-8")
        patched = (
            # Meson's CMake converter cannot handle CMake's LINKER: prefix,
            # and even normalized /guard:cf leaks into the final mpv.exe link
            # (duplicated many times), enabling CFG for the whole image. CFG
            # makes Windows reject LuaJIT's SEH longjmp-based error unwinding
            # (FAST_FAIL_INVALID_LONGJUMP_TARGET), so strip the options.
            text.replace('"LINKER:/guard:cf"', "")
            .replace('"LINKER:/guard:ehcont"', "")
            .replace('"LINKER:/cetcompat"', "")
            .replace('"/guard:cf"', "")
            .replace('"/guard:ehcont"', "")
            .replace('"/cetcompat"', "")
            .replace(
                'if(WIN32 AND ${SYSTEM_PROCESSOR} MATCHES "arm64")',
                'if(WIN32 AND "${SYSTEM_PROCESSOR}" MATCHES "arm64")',
            )
        )
        write_if_changed(cmake_lists, patched)
    # Upstream only builds a shared loader on Windows. Add a static target
    # so the release needs no vulkan-1.dll; consumers link cfgmgr32 through
    # the PUBLIC dependency.
    loader_cmake = SUBPROJECTS / "vulkan-loader/loader/CMakeLists.txt"
    if loader_cmake.is_file():
        text = loader_cmake.read_text(encoding="utf-8")
        if "add_library(vulkan-static STATIC" not in text:
            text = text.replace(
                "    if(MSVC AND ENABLE_WIN10_ONECORE)\n"
                "        target_link_libraries(vulkan PRIVATE OneCoreUAP.lib "
                "LIBCMT.LIB LIBCMTD.LIB LIBVCRUNTIME.LIB LIBUCRT.LIB)\n"
                "        set_target_properties(vulkan PROPERTIES LINK_FLAGS "
                "\"/NODEFAULTLIB\")\n"
                "    else()\n"
                "       target_link_libraries(vulkan PRIVATE cfgmgr32)\n"
                "    endif()\n",
                "    if(MSVC AND ENABLE_WIN10_ONECORE)\n"
                "        target_link_libraries(vulkan PRIVATE OneCoreUAP.lib "
                "LIBCMT.LIB LIBCMTD.LIB LIBVCRUNTIME.LIB LIBUCRT.LIB)\n"
                "        set_target_properties(vulkan PROPERTIES LINK_FLAGS "
                "\"/NODEFAULTLIB\")\n"
                "    else()\n"
                "       target_link_libraries(vulkan PRIVATE cfgmgr32)\n"
                "    endif()\n"
                "\n"
                "    # Static loader for fully static releases "
                "(no vulkan-1.dll).\n"
                "    add_library(vulkan-static STATIC "
                "${NORMAL_LOADER_SRCS} ${RC_FILE_LOCATION})\n"
                "    target_link_libraries(vulkan-static PRIVATE "
                "loader_specific_options)\n"
                "    target_link_libraries(vulkan-static PUBLIC cfgmgr32)\n",
            )
            write_if_changed(loader_cmake, text)
        if "target_compile_definitions(vulkan-static PRIVATE VK_LOADER_STATIC)" not in text:
            text = text.replace(
                "    target_link_libraries(vulkan-static PUBLIC cfgmgr32)\n",
                "    target_link_libraries(vulkan-static PUBLIC cfgmgr32)\n"
                "    target_compile_definitions(vulkan-static PRIVATE "
                "VK_LOADER_STATIC)\n",
            )
            write_if_changed(loader_cmake, text)
    # The loader's DllMain conflicts with mpv's own DllMain in a fully
    # static build; for the static target the once-init path takes over the
    # mutex/settings setup (guarded by VK_LOADER_STATIC).
    loader_windows_c = SUBPROJECTS / "vulkan-loader/loader/loader_windows.c"
    if loader_windows_c.is_file():
        text = loader_windows_c.read_text(encoding="utf-8")
        if "#if !defined(VK_LOADER_STATIC)" not in text:
            for instance_name in ("hinst", "hinstance"):
                dllmain = (
                    f"BOOL WINAPI DllMain(HINSTANCE {instance_name}, DWORD reason, "
                    "LPVOID reserved) {\n"
                    f"    (void){instance_name};\n"
                    "    switch (reason) {\n"
                    "        case DLL_PROCESS_ATTACH:\n"
                    "            // Only initialize necessary sync primitives\n"
                    "            loader_platform_thread_create_mutex(&loader_lock);\n"
                    "            loader_platform_thread_create_mutex("
                    "&loader_preload_icd_lock);\n"
                    "            init_global_loader_settings();\n"
                    "            break;\n"
                    "        case DLL_PROCESS_DETACH:\n"
                    "            if (NULL == reserved) {\n"
                    "                loader_release();\n"
                    "            }\n"
                    "            break;\n"
                    "        default:\n"
                    "            // Do nothing\n"
                    "            break;\n"
                    "    }\n"
                    "    return TRUE;\n"
                    "}\n"
                )
                if dllmain in text:
                    text = text.replace(
                        dllmain,
                        "#if !defined(VK_LOADER_STATIC)\n"
                        + dllmain
                        + "#endif // !defined(VK_LOADER_STATIC)\n",
                    )
                    break
            else:
                raise RuntimeError("unsupported Vulkan-Loader DllMain layout")
            write_if_changed(loader_windows_c, text)
    loader_c = SUBPROJECTS / "vulkan-loader/loader/loader.c"
    if loader_c.is_file():
        text = loader_c.read_text(encoding="utf-8")
        if "VK_LOADER_STATIC" not in text:
            text = text.replace(
                "    (void)Context;\n"
                "#else\n"
                "void loader_initialize(void) {\n",
                "    (void)Context;\n"
                "#if defined(VK_LOADER_STATIC)\n"
                "    loader_platform_thread_create_mutex(&loader_lock);\n"
                "    loader_platform_thread_create_mutex("
                "&loader_preload_icd_lock);\n"
                "    init_global_loader_settings();\n"
                "#endif\n"
                "#else\n"
                "void loader_initialize(void) {\n",
            )
            write_if_changed(loader_c, text)

    # Patch shaderc's third_party/CMakeLists.txt when it still has the
    # unsupported generator expression. The decision is content-driven: the
    # working-tree file is checked on every run, so a refresh that reverted
    # the tracked patch edits is detected and re-applied regardless of any
    # marker file. The marker only caches an apply *failure* so a known-bad
    # patch is not retried on every build; delete p.diff.failed to retry.
    shaderc_patch_target = SUBPROJECTS / "shaderc_cmake"
    shaderc_third_party = shaderc_patch_target / "third_party/CMakeLists.txt"
    shaderc_fail_marker = shaderc_patch_target / "p.diff.failed"
    if shaderc_third_party.is_file():
        content = shaderc_third_party.read_text(encoding="utf-8", errors="replace")
        if _SHADERC_OLD in content:
            # Tree is unpatched. Content is the source of truth, not a marker.
            if shaderc_fail_marker.exists():
                log(
                    "shaderc patch previously failed; not retrying "
                    "(delete subprojects/shaderc_cmake/p.diff.failed to retry)"
                )
            else:
                proc = subprocess.run(
                    ["git", "-C", str(shaderc_patch_target), "apply",
                     "--ignore-whitespace", "p.diff"],
                    capture_output=True,
                    text=True,
                )
                if proc.returncode == 0:
                    log("shaderc patch applied")
                    shaderc_fail_marker.unlink(missing_ok=True)
                elif "previously applied" in proc.stderr:
                    # Content check said unpatched but git says applied; the
                    # content check wins - log for diagnosis, do not mark.
                    log(
                        "shaderc patch: git reports already applied but the "
                        "content check disagrees; leaving the tree as is"
                    )
                else:
                    shaderc_fail_marker.write_text(
                        proc.stderr.strip() + "\n", encoding="utf-8"
                    )
                    log(f"shaderc patch failed: {proc.stderr.strip()}")
        # When the generator expression is gone the tree is already patched
        # (or upstream removed it); nothing to do either way.

    return download_amf_headers()


def _split_windows_cmdline(cmdline: str) -> list[str]:
    """Split a Windows command line into arguments, handling quotes.

    Mirrors CommandLineToArgvW semantics for the subset list2cmdline
    produces: double-quoted segments preserve spaces, backslash-quote
    escapes a literal quote. Used to compare the CC environment value
    against the compiler command baked into build.ninja without breaking
    on spaced paths like "C:\\Program Files\\ccache\\ccache.exe".
    """
    args = []
    current = []
    in_quotes = False
    i = 0
    while i < len(cmdline):
        ch = cmdline[i]
        if ch == '"':
            in_quotes = not in_quotes
        elif ch in " \t" and not in_quotes:
            if current:
                args.append("".join(current))
                current = []
        elif ch == "\\" and i + 1 < len(cmdline) and cmdline[i + 1] == '"':
            current.append('"')
            i += 1
        else:
            current.append(ch)
        i += 1
    if current:
        args.append("".join(current))
    return args


def _cached_compiler_from_ninja() -> str | None:
    """Extract the C compiler command from an existing build.ninja.

    Meson bakes the compiler into the ninja rule definitions at initial
    setup; --reconfigure never changes it. Reading the rule command is the
    reliable way to detect a launcher mismatch - meson-private/cmd_line.txt
    records setup options, not the compiler.
    """
    ninja = BUILD_DIR / "build.ninja"
    if not ninja.is_file():
        return None
    try:
        text = ninja.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    match = re.search(
        r"^rule c_COMPILER\n\s*command = (.+)$", text, re.MULTILINE
    )
    return match.group(1).strip() if match else None


def meson_setup(env: dict[str, str], amf_include: Path, buildtype: str, jobs: int) -> None:
    configured = (BUILD_DIR / "meson-private/coredata.dat").is_file()
    options = ["meson", "setup"]
    if configured:
        options.append("--reconfigure")
        # Meson caches the compiler from the initial setup; --reconfigure
        # never picks up a changed CC/CXX (e.g. ccache newly enabled or a
        # moved ccache path). Compare the new CC against the compiler actually
        # baked into build.ninja's compile rules - not cmd_line.txt, which
        # records setup options and never contains the compiler. Warn only on
        # a real mismatch; the fix is a one-time manual wipe, never auto-wipe.
        cached = _cached_compiler_from_ninja()
        new_cc = env.get("CC", "")
        if cached and new_cc:
            # Compare the compiler executables, not raw substrings: the ninja
            # command quotes each token and appends $ARGS etc. Parse both
            # sides with Windows command-line semantics so a spaced ccache
            # path ("C:\\Program Files\\ccache\\ccache.exe") is one token.
            # The cached command's leading tokens (before $ARGS) are the
            # compiler launcher + executable; the new CC is exactly those.
            cached_tokens = _split_windows_cmdline(cached)
            compiler_tokens = []
            for token in cached_tokens:
                if token.startswith("$"):
                    break
                compiler_tokens.append(token)
            new_tokens = _split_windows_cmdline(new_cc)
            # Bidirectional comparison: warn when either side has tokens the
            # other lacks. A one-directional 'missing' check misses the
            # ccache-removal case (cached has ccache, new CC is plain
            # clang-cl -> missing is empty but the launcher changed).
            if compiler_tokens != new_tokens:
                log(
                    "warning: build.ninja was configured with a different "
                    f"compiler (cached: {compiler_tokens!r}; new CC: "
                    f"{new_tokens!r}). 'meson setup "
                    "--reconfigure' keeps the cached compiler and ignores "
                    "the new launcher. If you just enabled, moved, or "
                    "removed ccache, run 'meson setup --wipe build' once "
                    "(manual step; this script never auto-wipes)."
                )
    options += [
        str(BUILD_DIR),
        "--wrap-mode=forcefallback",
        "-Ddefault_library=static",
        "-Db_vscrt=mt",
        f"-Dc_args=-I{amf_include}",
        "-Dlibmpv=false",
        "-Dtests=true",
        "-Dgpl=true",
        "-Dffmpeg:gpl=enabled",
        "-Dffmpeg:version3=enabled",
        "-Dffmpeg:tests=enabled",
        "-Dffmpeg:programs=enabled",
        "-Dffmpeg:sdl2=disabled",
        "-Dffmpeg:vulkan=auto",
        "-Dffmpeg:libdav1d=enabled",
        "-Dffmpeg:libjxl=enabled",
        "-Dffmpeg:libaom=enabled",
        "-Dffmpeg:libvpl=enabled",
        "-Dffmpeg:librubberband=enabled",
        "-Dffmpeg:libsrt=enabled",
        "-Dffmpeg:libx265=enabled",
        "-Dffmpeg:libsvtav1=disabled",
        "-Dffmpeg:libopus=enabled",
        "-Dffmpeg:libwebp=enabled",
        "-Dffmpeg:libxml2=enabled",
        "-Dffmpeg:libmysofa=enabled",
        "-Dffmpeg:openal=enabled",
        "-Dffmpeg:libass=enabled",
        "-Dffmpeg:libfreetype=enabled",
        "-Dffmpeg:libfribidi=enabled",
        "-Dffmpeg:lcms2=enabled",
        "-Dffmpeg:libshaderc=enabled",
        "-Dffmpeg:libplacebo=enabled",
        "-Dffmpeg:amf=enabled",
        "-Dffmpeg:dxva2=enabled",
        "-Dffmpeg:nvdec=enabled",
        "-Dffmpeg:nvenc=enabled",
        "-Dffmpeg:cuvid=enabled",
        "-Dffmpeg:av1_d3d12va_encoder=enabled",
        "-Dffmpeg:h264_d3d12va_encoder=enabled",
        "-Dffmpeg:hevc_d3d12va_encoder=enabled",
        "-Dffmpeg:ahx_decoder=enabled",
        "-Dffmpeg:adpcm_circus_decoder=enabled",
        "-Dffmpeg:adpcm_ima_escape_decoder=enabled",
        "-Dffmpeg:adpcm_ima_hvqm2_decoder=enabled",
        "-Dffmpeg:adpcm_ima_hvqm4_decoder=enabled",
        "-Dffmpeg:adpcm_ima_magix_decoder=enabled",
        "-Dffmpeg:adpcm_ima_pda_decoder=enabled",
        "-Dffmpeg:adpcm_n64_decoder=enabled",
        "-Dffmpeg:adpcm_psxc_decoder=enabled",
        "-Dffmpeg:ahx_to_mp2_bsf=enabled",
        "-Dffmpeg:deinterlace_d3d12_filter=enabled",
        "-Dffmpeg:scale_d3d12_filter=enabled",
        "-Dffmpeg:mestimate_d3d12_filter=enabled",
        "-Dharfbuzz:freetype=enabled",
        "-Dlcms2:fastfloat=true",
        "-Dlcms2:jpeg=disabled",
        "-Dlcms2:tiff=disabled",
        "-Dlibass:test=enabled",
        "-Dlibjpeg-turbo:tests=disabled",
        "-Dlibusb:tests=false",
        "-Dlibusb:examples=false",
        "-Dlibplacebo:demos=false",
        "-Dlibplacebo:lcms=enabled",
        "-Dlibplacebo:shaderc=enabled",
        "-Dlibplacebo:tests=false",
        "-Dlibplacebo:vulkan=enabled",
        "-Dlibplacebo:d3d11=enabled",
        "-Dlibplacebo:d3d12=enabled",
        "-Dlibpsl:tests=false",
        "-Dxxhash:inline-all=true",
        "-Dxxhash:cli=false",
        "-Dluajit:amalgam=true",
        "-Damf=enabled",
        "-Dd3d11=enabled",
        "-Dd3d12=enabled",
        "-Dsubrandr=enabled",
        "-Dvulkan=enabled",
        "-Djavascript=enabled",
        "-Dwin32-smtc=enabled",
        "-Dlua=luajit",
        "-Ddrm=disabled",
        "-Dlibarchive=disabled",
        "-Dopenal=enabled",
        "-Drubberband=enabled",
        "-Dcurl:libuv=disabled",
        "-Dwayland=disabled",
        "-Dx11=disabled",
        f"-Dbuildtype={buildtype}",
        f"--backend=ninja",
    ]
    log(f"running meson setup (buildtype={buildtype})")
    run(options, env=env, cwd=ROOT)


def subproject_test_targets() -> list[str]:
    """Ninja targets that `meson test` needs but never builds itself.

    libxml2 registers its three shell tests with the tool path as a plain
    string argument (`xmllint.full_path()`) instead of `depends:`, so meson
    does not know the tests need those executables - and a subproject target
    nothing depends on is not part of `all`, which is all that `meson test`
    rebuilds. The tools are then missing and the tests fail with "No such file
    or directory". They are test-only tools, not part of the shipped binary.

    The directory name carries the version, so read it from the wrap instead
    of pinning it here.
    """
    directory = libxml2_directory()
    if not directory:
        return []
    base = f"subprojects/{directory}"
    return [f"{base}/xmllint.exe", f"{base}/xmlcatalog.exe"]


def build(env: dict[str, str], jobs: int) -> None:
    prepare_libxml2_runtest()
    log(f"building mpv.exe / mpv.com with {jobs} jobs")
    targets = ["mpv.exe", "mpv.com", *subproject_test_targets()]
    run(["ninja", "-C", str(BUILD_DIR), "-j", str(jobs), *targets], env=env)
    for source in (ROOT / "etc").glob("mpv-*.bat"):
        shutil.copy2(source, BUILD_DIR / source.name)
    log("build finished")


def verify(env: dict[str, str]) -> None:
    mpv = BUILD_DIR / "mpv.com"
    if not mpv.is_file():
        raise SystemExit("mpv.com missing after build")

    version = run([str(mpv), "--version"], env=env, stream=False)
    print(version.stdout)
    for probe, needle in (
        (["--no-config", "--gpu-context=help"], "d3d12"),
        (["--no-config", "--gpu-api=help"], "d3d12"),
        (["--no-config", "--hwdec=help"], "d3d12va"),
    ):
        proc = run([str(mpv)] + probe, env=env, stream=False, check=False)
        if needle not in proc.stdout.lower():
            raise SystemExit(f"feature check failed: {' '.join(probe)} does not list '{needle}'")
    log("D3D12 and D3D12VA features verified in mpv binary")

    config_h = BUILD_DIR / "config.h"
    if config_h.is_file():
        text = config_h.read_text(encoding="utf-8")
        missing = [
            name
            for name, define in (("d3d12", "HAVE_D3D12"), ("d3d12va", "HAVE_D3D12VA"))
            if f"#define {define} 1" not in text
        ]
        if missing:
            raise SystemExit(f"config.h missing defines: {missing}")
        log("config.h defines HAVE_D3D12 and HAVE_D3D12VA")

    run(
        [
            sys.executable,
            str(ROOT / "TOOLS/feature-parity.py"),
            "--check",
            "--allowlist",
            str(ROOT / "TOOLS/ref/feature-parity-allowlist.json"),
        ],
        env=env,
    )
    log("feature parity gate passed (gaps within allowlist)")


def sanitize_remote_url(url: str) -> str:
    """Strip userinfo and local paths from a git remote URL.

    build-inputs.txt ships inside the public release archive, so a remote URL
    must not leak credentials or local filesystem layout. HTTPS and SSH URLs
    carry userinfo before the host (https://user:token@host/path,
    ssh://user@host/path); the userinfo is stripped. scp-like SSH syntax
    (git@host:path) keeps its user because it is the conventional non-secret
    SSH user, not a credential. Absolute local paths (C:/Users/name/...,
    /home/name/...) are redacted entirely because they embed the local
    username; relative paths are kept. When a form cannot be cleaned
    confidently the whole origin is redacted rather than risk emitting a
    credential or local path.
    """
    if not url:
        return ""
    # scp-like SSH syntax: [user@]host:path - the user is not a credential.
    if re.match(r"^[^/@:]+@[^/:]+:", url) and "://" not in url:
        return url
    # Absolute local paths embed the local username; redact them entirely.
    if re.match(r"^([A-Za-z]:[\\/]|/)", url):
        return "<local-path>"
    # Relative local paths are kept (no user information).
    if re.match(r"^\.\.?[\\/]", url):
        return url
    if "://" in url:
        scheme, _, rest = url.partition("://")
        # Strip userinfo: everything before the last @ in the authority.
        authority, _, path = rest.partition("/")
        if "@" in authority:
            host = authority.rsplit("@", 1)[1]
            # Reject rather than emit when the host part still looks like it
            # carries a credential (empty host, embedded colon without port).
            if not host or (":" in host and not re.match(r"^[^:]+:\d+$", host)):
                return f"{scheme}://<redacted>/{path}"
            return f"{scheme}://{host}/{path}" if path else f"{scheme}://{host}"
        return url
    # Bare host or unparseable form: redact if it contains a secret marker.
    if "@" in url:
        return "<redacted-remote-url>"
    return url


def _wrap_file_hashes() -> list[tuple[str, str]]:
    """SHA-256 of every effective .wrap file, following wrap-redirects.

    Records both the root wrap file and any redirect target (e.g.
    fontconfig-2.16.2/subprojects/gperf.wrap), so the effective wrap graph -
    not just the root-level files - is part of the provenance record.
    """
    import hashlib

    rows = []
    if not SUBPROJECTS.is_dir():
        return rows
    seen: set[Path] = set()

    def hash_one(wrap_path: Path) -> None:
        if wrap_path in seen or not wrap_path.is_file():
            return
        seen.add(wrap_path)
        try:
            data = wrap_path.read_bytes()
        except OSError:
            return
        digest = hashlib.sha256(data).hexdigest()
        try:
            rel = wrap_path.relative_to(SUBPROJECTS).as_posix()
        except ValueError:
            rel = wrap_path.name
        rows.append((rel, digest))
        # Follow wrap-redirect targets so the effective graph is recorded.
        try:
            text = data.decode("utf-8", errors="replace")
        except Exception:
            return
        if "[wrap-redirect]" in text:
            match = re.search(r"^filename\s*=\s*(\S+)", text, re.MULTILINE)
            if match:
                hash_one(wrap_path.parent / match.group(1))

    for wrap_path in sorted(SUBPROJECTS.glob("*.wrap")):
        hash_one(wrap_path)
    return rows


def _ninja_references_root_checkout(normalized: str, name: str) -> bool:
    """Whether ninja text references the immediate subprojects/<name>/ checkout.

    A nested subprojects/<parent>/subprojects/<name>/ path does not prove that
    the immediate <name> checkout was consumed.
    """
    needle = f"subprojects/{name}/"
    start = 0
    while True:
        index = normalized.find(needle, start)
        if index < 0:
            return False
        prefix = normalized[:index]
        if not re.search(r"subprojects/[^/]+/$", prefix):
            return True
        start = index + len(needle)


def consumed_subprojects_from_build() -> tuple[set[str], bool]:
    """Derive consumed checkouts from actual build.ninja path evidence.

    Returns (consumed_set, verified). ``verified`` is True when a non-empty
    build.ninja was present and parsed; False when it is missing or empty, in
    which case consumption is unknown and must not be guessed from wraps.

    build.ninja records paths compiled or generated by Ninja. It does not
    record every configure-time input: a tool used only during Meson
    configuration can be absent even when meson-logs/meson-log.txt shows that
    it ran. Absence therefore means "not referenced by build.ninja", not proof
    that the checkout was unused by the entire build configuration.

    Root path matching handles duplicates and disabled dependencies without
    treating a nested subprojects/<parent>/subprojects/<name>/ path as proof
    that the immediate <name> checkout was consumed. Slash direction is
    normalized (ninja files may use / or \\).
    """
    ninja = BUILD_DIR / "build.ninja"
    if not ninja.is_file():
        return set(), False
    try:
        text = ninja.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return set(), False
    normalized = text.replace("\\", "/")
    if not normalized.strip():
        return set(), False
    consumed: set[str] = set()
    if SUBPROJECTS.is_dir():
        for path in sorted(SUBPROJECTS.iterdir()):
            if not (path / ".git").exists():
                continue
            if _ninja_references_root_checkout(normalized, path.name):
                consumed.add(path.name)
    return consumed, True


def record_build_inputs() -> Path:
    """Record the revisions this build actually consumed.

    The generated wraps track upstream branch heads (`revision = master`/`main`)
    and libplacebo follows the fork's `d3d12` branch, so the release tag alone
    does not identify what went into a binary. This manifest closes that gap: it
    names every subproject revision, the libplacebo checkout included, and ships
    inside the archive so a release can be rebuilt from the record rather than
    from "whatever upstream was on that day".

    Remote URLs are sanitized (no userinfo) because the manifest ships in the
    public archive. Wrap files are recorded with their SHA-256 so the effective
    wrap graph is part of the provenance. Checkouts not referenced by
    build.ninja are listed separately; configure-time-only inputs may appear
    in meson-logs/meson-log.txt instead. Only immediate checkouts are covered;
    nested submodule revisions are not recursively recorded.
    """
    def head(path: Path) -> tuple[str, str]:
        proc = run(
            ["git", "describe", "--tags", "--always", "--dirty"],
            cwd=path,
            check=False,
            stream=False,
        )
        if proc.returncode != 0:
            return "(not a git checkout)", ""
        describe = proc.stdout.strip()
        rev = run(["git", "rev-parse", "HEAD"], cwd=path, check=False, stream=False)
        return describe, rev.stdout.strip() if rev.returncode == 0 else ""

    def origin(path: Path) -> str:
        proc = run(
            ["git", "config", "--get", "remote.origin.url"],
            cwd=path,
            check=False,
            stream=False,
        )
        return sanitize_remote_url(proc.stdout.strip()) if proc.returncode == 0 else ""

    version = (ROOT / "MPV_VERSION").read_text(encoding="utf-8").strip()
    stamp = _dt.datetime.now(_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    describe, commit = head(ROOT)
    rows = [("mpv", describe, commit, origin(ROOT))]
    consumed, verified = consumed_subprojects_from_build()
    unconsumed = []
    for path in sorted(SUBPROJECTS.iterdir()):
        if not (path / ".git").exists():
            continue
        describe, commit = head(path)
        entry = (path.name, describe, commit, origin(path))
        if verified:
            if path.name in consumed:
                rows.append(entry)
            else:
                unconsumed.append(entry)
        else:
            # build.ninja missing: consumption unknown, list everything
            # without classification rather than guessing from wraps.
            rows.append(entry)

    width = max(len(name) for name, *_ in rows)
    lines = [
        f"build inputs for mpv {version}",
        f"recorded {stamp}",
        "",
    ]
    if verified:
        lines += [
            "Consumption is derived from root checkout paths in build.ninja:",
            "a checkout appears below only when its immediate",
            "subprojects/<name>/ path was compiled or generated by this Ninja",
            "build. Duplicate checkouts (rubberband-cmake next to rubberband)",
            "and disabled dependencies (zimg, sixel, SvtAv1Enc) are excluded",
            "automatically. Branch-following checkouts move with upstream, so",
            "these revisions - not the release tag alone - identify the sources",
            "in this binary. Pinned checkouts (commit SHAs, tags) are listed too.",
            "Configure-time-only inputs can be absent from build.ninja and may",
            "appear in meson-logs/meson-log.txt instead; see the separate section",
            "below for checkouts not referenced by this Ninja build.",
            "Immediate checkouts only; nested submodule revisions are not",
            "recursively recorded.",
        ]
    else:
        lines += [
            "WARNING: build.ninja not found; consumption is UNVERIFIED.",
            "All checkouts are listed without consumed/duplicate",
            "classification. Run a build before packaging a release.",
        ]
    lines += [
        "Remote URLs are sanitized: embedded credentials are stripped and",
        "absolute local paths are redacted.",
        "",
    ]
    for name, describe, commit, url in rows:
        lines.append(f"{name:<{width}}  {describe}")
        if commit:
            lines.append(f"{'':<{width}}  commit {commit}")
        if url:
            lines.append(f"{'':<{width}}  origin {url}".rstrip())

    wrap_hashes = _wrap_file_hashes()
    if wrap_hashes:
        lines += ["", "Effective wrap files (SHA-256):"]
        for name, digest in wrap_hashes:
            lines.append(f"  {name}  {digest}")

    if unconsumed:
        lines += [
            "",
            "Checkouts present on disk but not referenced by build.ninja",
            "(not compiled or generated by this Ninja build; configure-time-",
            "only inputs may appear in meson-logs/meson-log.txt):",
        ]
        for name, describe, commit, url in unconsumed:
            lines.append(f"  {name}  {describe}")

    manifest = BUILD_DIR / "build-inputs.txt"
    write_if_changed(manifest, "\n".join(lines) + "\n")
    return manifest


def release_tag() -> str:
    """Verify HEAD is the tagged release commit and return the tag.

    Local builds are the default release producer, and the tag gate that used
    to live in the workflow's preflight job has to exist here instead.
    `common/meson.build` bakes `git describe --tags --dirty --match v0.*` into
    mpv.exe, so an untagged or dirty tree ships a binary that reports
    something other than the release version - a defect that cannot be fixed
    by renaming a release afterwards.
    """
    version = (ROOT / "MPV_VERSION").read_text(encoding="utf-8").strip()
    expected = f"v{version}"
    if not re.fullmatch(RELEASE_TAG_PATTERN, expected):
        raise SystemExit(
            f"MPV_VERSION is {version!r}, which does not form a valid release tag "
            f"(expected {RELEASE_TAG_PATTERN})"
        )

    status = run(["git", "status", "--porcelain", "--untracked-files=no"],
                 cwd=ROOT, stream=False, check=False)
    if status.returncode != 0:
        raise SystemExit("git status failed; cannot verify that the release tree is committed")
    if status.stdout.strip():
        raise SystemExit(
            "the working tree has uncommitted changes; a release build must come from a "
            "committed tree or git describe marks it -dirty and mpv --version reports that"
        )

    described = run(
        ["git", "describe", "--tags", "--exact-match", "HEAD"],
        cwd=ROOT, stream=False, check=False,
    )
    tags = set(described.stdout.split()) if described.returncode == 0 else set()
    if expected not in tags:
        found = ", ".join(sorted(tags)) or "none"
        raise SystemExit(
            f"HEAD is not tagged {expected} (tags on HEAD: {found}).\n"
            f"Create the annotated tag first, then build from it:\n"
            f'  git tag -a {expected} -m "Release {version}"'
        )
    log(f"release build from tag {expected}")
    return expected


def run_unit_tests(env: dict[str, str]) -> None:
    """Run the Meson test suite, as the workflow's test step does.

    The published notes state that the unit tests and the acceptance matrix
    passed for the build they describe, so a release build has to run both.
    """
    log("running Windows unit tests")
    # The timeouts only have to end tests that hang. A busy machine can make any
    # test several times slower, which says nothing about the build.
    run(["meson", "test", "-C", str(BUILD_DIR), "-t", "30"], env=env)


def path_spellings(path: Path) -> list[str]:
    """As it appears in binaries, scripts and JSON files."""
    text = str(path)
    return [text.replace("\\", "\\\\"), text, text.replace("\\", "/")]


def without_local_paths(text: str, root: Path, home: Path) -> str:
    """The paths of this machine contain the name of the user."""
    for path, name in ((root, "."), (home, "~")):
        for spelling in path_spellings(path):
            text = re.sub(re.escape(spelling), lambda _: name, text,
                          flags=re.IGNORECASE)
    return text


def private_path_errors(files: list[Path], home: Path) -> list[str]:
    """Files that must not be published because they contain the home directory."""
    needles = [spelling.lower().encode(encoding) for spelling in path_spellings(home)
               for encoding in ("utf-8", "utf-16-le")]
    errors = []
    for file in files:
        data = file.read_bytes().lower()
        count = max(data.count(needle) for needle in needles)
        if count:
            errors.append(f"{file.name} contains the path of the home directory "
                          f"{count} time(s)")
    return errors


def package(release: bool = False) -> Path:
    version = (ROOT / "MPV_VERSION").read_text(encoding="utf-8").strip()
    if release:
        # A --release build comes from the tagged commit, so the label is the
        # release tag itself, not the -merge.<date>.<sha> name that records
        # which untagged commit a development build was made from.
        tag = f"v{version}"
    else:
        short_sha = ""
        proc = run(["git", "rev-parse", "--short=12", "HEAD"], stream=False, check=False)
        if proc.returncode == 0:
            short_sha = proc.stdout.strip()
        date = _dt.datetime.now(_dt.timezone.utc).strftime("%Y%m%d")
        tag = f"v{version}-merge.{date}.{short_sha}" if short_sha else f"v{version}-merge.{date}"

    asset_root = DIST_DIR / f"mpv-windows-x86_64-{tag}"
    asset_root.mkdir(parents=True, exist_ok=True)
    # The folder survives from an earlier run for the same version, and mpv may
    # have been started from it. Only archive what this run puts there, so that
    # neither outdated nor personal files end up in a release.
    packaged: list[Path] = []

    def add(source: Path, name: str) -> None:
        target = asset_root / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
        packaged.append(target)

    for pattern in ("mpv.exe", "mpv.com", "mpv-*.bat"):
        for source in BUILD_DIR.glob(pattern):
            add(source, source.name)
    # The release links the Vulkan loader statically; do not ship DLL globs.
    # Ship the customized D3D12 config as mpv\mpv.conf (vanilla Windows
    # "global" config layer, lowest priority; a user config in %APPDATA%\mpv
    # still overrides), the shipped key bindings as mpv\input.conf (same layer)
    # plus license texts and third-party notices for the GPL/LGPL bundle.
    add(ROOT / "etc" / "mpv-d3d12.conf", "mpv/mpv.conf")
    add(ROOT / "etc" / "input-d3d12.conf", "mpv/input.conf")
    for name in ("LICENSE.GPL", "LICENSE.GPL3", "LICENSE.LGPL",
                 "THIRD-PARTY-NOTICES.md"):
        add(ROOT / name, name)
    # The revisions this build consumed, so the archive can be rebuilt from its
    # own record (several subprojects follow branch heads, not pinned commits).
    manifest = BUILD_DIR / "build-inputs.txt"
    if manifest.is_file():
        add(manifest, manifest.name)
    else:
        log("warning: build-inputs.txt missing; the archive carries no revision record")
    private = private_path_errors(packaged, Path.home())
    for error in private:
        log(f"warning: {error}")
    if release and private:
        raise SystemExit("not packaging a release with private paths")

    # A release publishes the plain archive name that the workflow's package
    # step and TOOLS/publish-release.sh both use, so a local release needs no
    # special case on the publish side.
    archive = DIST_DIR / ("mpv-windows-x86_64.zip" if release else f"mpv-windows-x86_64-{tag}.zip")
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as zf:
        for source in sorted(packaged):
            zf.write(source, arcname=source.relative_to(asset_root).as_posix())
    log(f"packaged {archive}")
    if release:
        report = BUILD_DIR / "d3d12-acceptance.json"
        if not report.is_file():
            raise SystemExit(
                f"--release publishes the acceptance report, but {report} does not exist; "
                "the acceptance run must complete before packaging"
            )
        published = DIST_DIR / report.name
        published.write_text(
            without_local_paths(report.read_text(encoding="utf-8"), ROOT, Path.home()),
            encoding="utf-8", newline="\n")
        private = private_path_errors([published], Path.home())
        if private:
            published.unlink()
            raise SystemExit(private[0])
        log(f"packaged {DIST_DIR / report.name}")
    return archive


def run_warp_acceptance(env: dict[str, str]) -> None:
    log("running WARP acceptance (windows will appear briefly)")
    run(
        [
            "meson",
            "devenv",
            "-C",
            str(BUILD_DIR),
            "python",
            str(ROOT / "TOOLS/d3d12-acceptance.py"),
            "--mpv",
            str(BUILD_DIR / "mpv.com"),
            "--mode",
            "warp",
            "--extended",
            "--timeout",
            "900",
            "--output",
            str(BUILD_DIR / "d3d12-acceptance.json"),
        ],
        env=env,
    )
    log("WARP acceptance passed")


def prepare_environment(no_ccache: bool = False) -> tuple[dict[str, str], Path]:
    """Detect the toolchain and return the environment every build step runs in.

    Shared by the release build and by ``--print-env``, so a shell that
    imports the environment (``TOOLS/dev-shell.ps1``) and this script always
    agree on the toolchain - there is no second copy of the detection to
    drift out of sync.
    """
    log(f"repository: {ROOT}")
    vs = detect_visual_studio()
    sdk = detect_windows_sdk()
    llvm = detect_llvm()
    nasm = detect_nasm()
    cargo_bin = detect_rust()
    log(f"Visual Studio: {vs}")
    log(f"Windows SDK:   {sdk}")
    log(f"LLVM:          {llvm or 'NOT FOUND'}")
    log(f"NASM:          {nasm or 'NOT FOUND'}")
    log(f"Rust:          {cargo_bin or 'NOT FOUND'}")

    if not llvm:
        raise SystemExit(
            "LLVM with clang-cl/lld-link not found. Install LLVM "
            "(winget install LLVM.LLVM) or the VS Clang component."
        )
    if not nasm:
        raise SystemExit(
            "NASM not found (required for FFmpeg/dav1d/aom assembly). "
            "Install via winget or extract to .tools/nasm."
        )
    if not cargo_bin:
        raise SystemExit(
            "Rust not found (required for subrandr). Run: "
            "rustup-init.exe -y --default-toolchain nightly --profile minimal"
        )

    shim_dir = ensure_python3_shim()
    env = load_msvc_env(vs, sdk)
    # vcvarsall emits "Path=..." (case variant). Windows environment keys are
    # case-insensitive, so a dict containing both "PATH" and "Path" makes the
    # child's effective PATH ambiguous (one variant carries the VS/CMake
    # dirs, the other the user dirs). Merge both into a single uppercase
    # PATH key before prepending the project tools.
    parent_path = os.environ.get("PATH", "")
    # ``cmd set`` preserves the spelling it receives from vcvars. On this
    # host that is lowercase ``path`` while os.environ already contains an
    # uppercase ``PATH``. Prefer the non-uppercase case variant because it is
    # the freshly imported VS value; checking only ``Path`` silently selected
    # the inherited user PATH and left no MSVC linker on the search path.
    path_variants = [(key, value) for key, value in env.items()
                     if key.lower() == "path"]
    vcvars_path = next((value for key, value in reversed(path_variants)
                        if key != "PATH"), env.get("PATH", ""))
    env["PATH"] = ";".join(part for part in (vcvars_path, parent_path) if part)
    path_keys = [key for key in env if key.lower() == "path" and key != "PATH"]
    if path_keys:
        for key in path_keys:
            del env[key]
    git_usr = Path(r"C:\Program Files\Git\usr\bin")
    # rustup's cargo.exe is a symlink to rustup.exe; Meson's find_program()
    # rejects it on Windows, so provide a real cargo.exe copy (rustup
    # dispatches by argv[0], so the copy behaves exactly like cargo).
    rust_cargo_dir = TOOLS_DIR / "rustup-cargo"
    rust_cargo_dir.mkdir(parents=True, exist_ok=True)
    cargo_real = rust_cargo_dir / "cargo.exe"
    rustup_exe = cargo_bin / "rustup.exe"
    if not cargo_real.is_file() and rustup_exe.is_file():
        shutil.copy2(rustup_exe, cargo_real)
        log(f"created real cargo shim at {cargo_real}")
    prepend_path(env, shim_dir, rust_cargo_dir, nasm, llvm, cargo_bin)
    # Git's usr\bin provides sed for LuaJIT, but it also ships a coreutils
    # link.exe. rustc's MSVC tool lookup takes the first link.exe on PATH
    # when a vcvars environment is active, so Git's usr\bin must never
    # precede the MSVC toolset dirs. Remove any inherited occurrence before
    # appending it (sed stays discoverable from the later PATH entry).
    remove_path(env, git_usr)
    append_path(env, git_usr)

    ccache = None if no_ccache else shutil.which("ccache")
    # Meson's clang-cl compiler classes (ClangClCCompiler/ClangClCPPCompiler)
    # hardcode an empty launcher list: they never consult detect_ccache() and
    # never prepend a ccache wrapper for clang-cl, so CC="ccache clang-cl"
    # configures fine but build.ninja invokes clang-cl directly and no cache
    # directory is ever created. The absolute path to ccache.exe survives into
    # the compile rules because Meson treats it as the compiler executable
    # itself rather than a launcher prefix. Verified by configuring a trivial
    # project both ways; the absolute-path form is what ends up in a cache a
    # later build can actually restore. list2cmdline quotes the path so a
    # ccache installed under a spaced directory still parses as one argument.
    if ccache:
        ccache = str(Path(ccache).resolve())
    compiler = [ccache, "clang-cl"] if ccache else ["clang-cl"]
    compiler_cmdline = subprocess.list2cmdline(compiler)
    env["CC"] = compiler_cmdline
    env["CXX"] = compiler_cmdline
    env["OBJC"] = compiler_cmdline
    env["OBJCXX"] = compiler_cmdline
    env["CC_LD"] = "lld-link"
    env["CXX_LD"] = "lld-link"
    env["RUST_LD"] = "lld-link"
    env["WINDRES"] = "llvm-rc"
    # Rust embeds the paths of the sources of all crates.
    cargo_home = Path(env.get("CARGO_HOME") or Path.home() / ".cargo")
    env["CARGO_ENCODED_RUSTFLAGS"] = "\x1f".join(
        f"--remap-path-prefix={path}={name}"
        for path, name in ((Path.home(), "~"), (cargo_home, "cargo"), (ROOT, ".")))
    env.setdefault("SYSTEM_PROCESSOR", "AMD64")
    env.setdefault("PROCESSOR_ARCHITECTURE", "AMD64")
    # Meson switches to @response files above 8192 chars on Windows. NASM's
    # response-file parser cannot handle Meson's GCC-style quoted arguments
    # (e.g. `"-f" "win64"` -> empty format), while ninja executes all
    # commands directly, so the 8 KiB cmd.exe limit does not apply here.
    env.setdefault("MESON_RSP_THRESHOLD", "30000")
    log(f"compiler: {'ccache + ' if ccache else ''}clang-cl / lld-link / llvm-rc")
    if ccache:
        log(f"compiler cache: {ccache}")
    verify_linker_path(env, vs)
    return env, vs


def toolchain_env_delta(env: dict[str, str]) -> dict[str, str]:
    """The variables a shell has to import to get this toolchain.

    Everything ``prepare_environment`` changed or added relative to the
    inherited environment. Diffing instead of allow-listing keeps the export
    complete when the Visual Studio environment grows a new variable, and
    keeps unrelated (possibly sensitive) inherited variables out of it.
    """
    return {key: value for key, value in env.items()
            if os.environ.get(key) != value}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 8, help="ninja parallel jobs")
    parser.add_argument(
        "--buildtype",
        default="debugoptimized",
        choices=("debug", "debugoptimized", "release", "plain", "minsize"),
        help="meson build type (CI parity with Meson >= 1.11: debugoptimized; release strips assertions)",
    )
    parser.add_argument("--update-subprojects", action="store_true", help="refresh pinned libplacebo checkout")
    parser.add_argument(
        "--no-refresh-subprojects",
        action="store_true",
        help="do not fast-forward the subproject checkouts to their upstream branches before building "
             "(default: refresh, matching what a fresh CI clone would get)",
    )
    parser.add_argument("--skip-setup", action="store_true", help="skip meson setup (resume)")
    parser.add_argument("--skip-build", action="store_true", help="skip ninja build")
    parser.add_argument("--acceptance", action="store_true", help="run WARP acceptance after build")
    parser.add_argument(
        "--release",
        action="store_true",
        help="build a publishable release from the tagged HEAD commit: verifies that HEAD is "
             "tagged v<MPV_VERSION> and the tree is clean, runs the unit tests and the WARP "
             "acceptance matrix, and packages the assets TOOLS/publish-release.sh uploads",
    )
    parser.add_argument("--no-package", action="store_true", help="skip release zip packaging")
    parser.add_argument("--no-ccache", action="store_true", help="do not use ccache even if present")
    parser.add_argument(
        "--print-env",
        action="store_true",
        help="print the toolchain environment as KEY=VALUE lines and exit "
             "(used by TOOLS/dev-shell.ps1; no subproject or build work runs)",
    )
    args = parser.parse_args()

    if args.release and (args.skip_setup or args.skip_build or args.no_package):
        parser.error(
            "--release is a complete release run (build from source, unit tests, acceptance, "
            "publishable package), so it cannot be combined with --skip-setup, --skip-build or "
            "--no-package"
        )

    # Fail on the release gates before spending an hour on the build.
    tag = release_tag() if args.release else None

    if args.print_env:
        # Progress logging goes to stderr so stdout stays a clean KEY=VALUE
        # stream the calling shell can import verbatim.
        global LOG_STREAM
        LOG_STREAM = sys.stderr
        env, _ = prepare_environment(args.no_ccache)
        for key, value in sorted(toolchain_env_delta(env).items()):
            # A newline in a value would break the line protocol. None of the
            # toolchain variables contain one; refuse rather than emit a
            # corrupt stream if that ever changes.
            if "\n" in value or "\r" in value:
                raise SystemExit(f"environment variable {key} contains a newline")
            print(f"{key}={value}")
        return 0

    if FFMPEG_REVISION not in ALLOWED_FFMPEG_REVISIONS:
        raise SystemExit(f"unsupported FFmpeg Meson revision: {FFMPEG_REVISION}")

    env, vs = prepare_environment(args.no_ccache)

    if not args.skip_setup:
        if not (args.no_refresh_subprojects or args.skip_build):
            refresh_subprojects()
        amf_include = prepare_subprojects(args.update_subprojects)
        meson_setup(env, amf_include, args.buildtype, args.jobs)
    else:
        amf_include = SUBPROJECTS / "amf-headers"
        check_ffmpeg_revision_current()
        prepare_ffmpeg_d3d12_mpeg2()
        prepare_ffmpeg_d3d12_reference_only()
        prepare_ffmpeg_d3d11va_sync()

    if not args.skip_build:
        build(env, args.jobs)

    verify(env)
    if args.skip_setup or args.skip_build:
        # Do not record build inputs: the existing binaries were compiled
        # from older sources, and overwriting build-inputs.txt with the
        # current revisions would pair old binaries with a mismatched
        # manifest. Preserve the previous manifest if one exists.
        if not (BUILD_DIR / "build-inputs.txt").is_file():
            log(
                "warning: --skip-setup/--skip-build without an existing "
                "build-inputs.txt; the archive will carry no revision record"
            )
        else:
            log(
                "keeping existing build-inputs.txt (--skip-setup/--skip-build "
                "does not re-record revisions)"
            )
    else:
        record_build_inputs()
    if tag:
        run_unit_tests(env)
    if args.acceptance or tag:
        run_warp_acceptance(env)
    if not args.no_package:
        if args.skip_setup or args.skip_build:
            log(
                "warning: packaging with --skip-setup/--skip-build pairs "
                "existing binaries with the previous build-inputs.txt; "
                "run a full build before packaging a release."
            )
        package(release=tag is not None)

    if tag:
        log(f"release assets for {tag} are ready in {DIST_DIR}")
        log("push the tag first (the release targets its commit), then publish with:")
        log(f"  GH_REPO={RELEASE_REPO} TAG={tag} VERSION={tag[1:]} \\")
        log("    BUILD_HOST='a local Windows x64 machine' bash TOOLS/publish-release.sh")

    log("done")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
