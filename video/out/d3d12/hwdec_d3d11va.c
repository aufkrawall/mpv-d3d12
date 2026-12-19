/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "config.h"

#include <limits.h>
#include <windows.h>
#include <d3d11.h>
#include <d3d11_3.h>
#include <dxgi1_2.h>
#include <d3d12.h>

#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/mem.h>
#include <libplacebo/d3d12.h>

#include "common/common.h"
#include "osdep/windows_utils.h"
#include "video/d3d.h"
#include "video/fmt-conversion.h"
#include "video/hwdec.h"
#include "video/img_format.h"
#include "video/mp_image.h"
#include "video/out/d3d12/context.h"
#include "video/out/gpu/d3d11_helpers.h"
#include "video/out/gpu/hwdec.h"
#include "video/out/placebo/ra_pl.h"
#include "osdep/timer.h"

// Zero-copy d3d11va interop for the native D3D12 renderer.
//
// D3D11On12 cannot do video decoding, so decoding runs on a native D3D11
// device created on the same adapter (LUID) as the renderer's D3D12 device.
// The decoder's surfaces are created as shareable textures (see
// probe_share_flags) and opened on the D3D12 device, which samples them
// directly - no CPU roundtrip and no GPU copy. Opening a shared handle is a
// ~200 us synchronous driver call on NVIDIA (measured, resolution independent
// and not blocking on GPU work), so every pool surface is opened once and the
// result cached for the frames that decode into it (struct cached_surface).
// Synchronization uses two shared fences created on the D3D12 device and
// opened by FFmpeg's d3d11va on the D3D11 side (external sync patch, see
// build-release.py):
//
// - decode fence: the decoder signals it after every frame submission; the
//   DIRECT queue waits for the frame's value before sampling (map).
// - render fence: the DIRECT queue signals it after the frame's rendering
//   (unmap); the decoder waits for the surface's published value before
//   reusing the surface for decoding.
//
// All descriptor value accesses happen under FFmpeg's device lock, which
// also serializes the decoder's submissions.

struct d3d11va_d3d12_format {
    enum AVPixelFormat pixfmt;
    DXGI_FORMAT resource_format;
    int num_planes;
    DXGI_FORMAT plane_formats[2];
};

// Mirrors the sw_format -> DXGI_FORMAT mapping of FFmpeg's d3d11va
// (libavutil/hwcontext_d3d11va.c) for the formats this mapper can wrap.
static const struct d3d11va_d3d12_format formats[] = {
    { AV_PIX_FMT_NV12, DXGI_FORMAT_NV12, 2,
      { DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM } },
    { AV_PIX_FMT_P010, DXGI_FORMAT_P010, 2,
      { DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM } },
    { AV_PIX_FMT_P012, DXGI_FORMAT_P016, 2,
      { DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM } },
    { AV_PIX_FMT_P016, DXGI_FORMAT_P016, 2,
      { DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM } },
    { AV_PIX_FMT_VUYX, DXGI_FORMAT_AYUV, 1,
      { DXGI_FORMAT_R8G8B8A8_UNORM } },
    { AV_PIX_FMT_XV30, DXGI_FORMAT_Y410, 1,
      { DXGI_FORMAT_R10G10B10A2_UNORM } },
    { AV_PIX_FMT_XV36, DXGI_FORMAT_Y416, 1,
      { DXGI_FORMAT_R16G16B16A16_UNORM } },
#ifdef AV_PIX_FMT_XV48 // Added in 8.0
    { AV_PIX_FMT_XV48, DXGI_FORMAT_Y416, 1,
      { DXGI_FORMAT_R16G16B16A16_UNORM } },
#endif
    { AV_PIX_FMT_BGRA, DXGI_FORMAT_B8G8R8A8_UNORM, 1,
      { DXGI_FORMAT_B8G8R8A8_UNORM } },
    { AV_PIX_FMT_X2BGR10, DXGI_FORMAT_R10G10B10A2_UNORM, 1,
      { DXGI_FORMAT_R10G10B10A2_UNORM } },
    { AV_PIX_FMT_RGBAF16, DXGI_FORMAT_R16G16B16A16_FLOAT, 1,
      { DXGI_FORMAT_R16G16B16A16_FLOAT } },
};

struct pending_release {
    ID3D12Resource *resource;
    uint64_t fence_value;
};

// One opened D3D12 view of a decoder surface. The entry owns references to the
// D3D11 texture, its frames context and the opened resource, so a cached
// texture cannot be freed behind our back: pointer identity is a safe key and a
// stale entry can never alias a newly allocated surface. Entries are dropped
// when a different frames context shows up (resolution or file change) and at
// uninit.
struct cached_surface {
    ID3D11Texture2D *texture;
    AVBufferRef *frames_ref;
    ID3D12Resource *opened;
};

#define MAX_CACHED_SURFACES 64

struct owner_priv {
    struct mp_hwdec_ctx hwctx;
    pl_gpu gpu;
    pl_d3d12 d3d12;

    ID3D11Device *device;
    ID3D12Fence *decode_fence;
    ID3D12Fence *render_fence;
    HANDLE decode_fence_handle;
    HANDLE render_fence_handle;
    uint64_t render_counter;

    // Sharing flags the driver accepted for decode surfaces.
    UINT share_flags;

    // Opened resources per pool surface, see cached_surface.
    struct cached_surface *cache;
    int num_cache;
    int handle_opens;

    // Opened shared resources whose rendering may still be in flight; retired
    // once render_fence passes their value.
    struct pending_release *pending;
    int num_pending;

    int supported_formats[MP_ARRAY_SIZE(formats) + 1];
};

struct mapper_priv {
    const struct d3d11va_d3d12_format *format;
    AVD3D11FrameDescriptor *desc;
    ID3D12Resource *opened;
    pl_tex pltex[4];
    int num_planes;
    int64_t last_err_log;
    int64_t last_behind_log;
};

static const struct d3d11va_d3d12_format *find_format(int imgfmt)
{
    for (int i = 0; i < MP_ARRAY_SIZE(formats); i++) {
        if (pixfmt2imgfmt(formats[i].pixfmt) == imgfmt)
            return &formats[i];
    }
    return NULL;
}

static bool format_is_sampleable(ID3D12Device *device,
                                 const struct d3d11va_d3d12_format *format)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support = {
        .Format = format->resource_format,
    };
    if (FAILED(ID3D12Device_CheckFeatureSupport(device,
            D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D))
        return false;

    for (int i = 0; i < format->num_planes; i++) {
        support = (D3D12_FEATURE_DATA_FORMAT_SUPPORT) {
            .Format = format->plane_formats[i],
        };
        if (FAILED(ID3D12Device_CheckFeatureSupport(device,
                D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
            !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE))
            return false;
    }
    return true;
}

static void retire_pending(struct owner_priv *owner)
{
    uint64_t completed = ID3D12Fence_GetCompletedValue(owner->render_fence);
    for (int i = 0; i < owner->num_pending; ) {
        if (owner->pending[i].fence_value <= completed) {
            ID3D12Resource_Release(owner->pending[i].resource);
            owner->pending[i] = owner->pending[--owner->num_pending];
        } else {
            i++;
        }
    }
}

// Mirrors the surface the decoder will create, so a driver that cannot share
// decoder surfaces rejects it here instead of failing every decode.
static bool probe_share_flags(ID3D11Device *device, UINT share_flags)
{
    D3D11_TEXTURE2D_DESC desc = {
        .Width = 64,
        .Height = 64,
        .MipLevels = 1,
        .ArraySize = 1,
        .Format = DXGI_FORMAT_NV12,
        .SampleDesc = { .Count = 1 },
        .Usage = D3D11_USAGE_DEFAULT,
        .BindFlags = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE,
        .MiscFlags = share_flags,
    };
    ID3D11Texture2D *texture = NULL;
    HRESULT hr = ID3D11Device_CreateTexture2D(device, &desc, NULL, &texture);
    if (texture)
        ID3D11Texture2D_Release(texture);
    return SUCCEEDED(hr);
}

// NT handle for surfaces created with SHARED|NTHANDLE, legacy DXGI handle
// otherwise. Returns NULL if the surface is not shareable at all. Only an NT
// handle created here is owned by the caller (*owned); a legacy shared handle
// belongs to the resource and must not be closed.
static HANDLE create_shared_handle(ID3D11Texture2D *texture, UINT share_flags,
                                  bool *owned)
{
    HANDLE handle = NULL;
    *owned = false;
    if (share_flags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) {
        IDXGIResource1 *resource1 = NULL;
        if (SUCCEEDED(ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIResource1,
                                                     (void **)&resource1))) {
            HRESULT hr = IDXGIResource1_CreateSharedHandle(resource1, NULL,
                DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                NULL, &handle);
            IDXGIResource1_Release(resource1);
            if (SUCCEEDED(hr)) {
                *owned = true;
                return handle;
            }
        }
        handle = NULL;
    }

    IDXGIResource *resource = NULL;
    if (SUCCEEDED(ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIResource,
                                                 (void **)&resource))) {
        IDXGIResource_GetSharedHandle(resource, &handle);
        IDXGIResource_Release(resource);
    }
    return handle;
}

// Forget every surface that does not belong to the given frames context.
static void cache_flush_pool(struct owner_priv *owner, AVBufferRef *frames_ref)
{
    for (int i = 0; i < owner->num_cache; ) {
        struct cached_surface *entry = &owner->cache[i];
        if (entry->frames_ref->data == frames_ref->data) {
            i++;
            continue;
        }
        ID3D11Texture2D_Release(entry->texture);
        ID3D12Resource_Release(entry->opened);
        av_buffer_unref(&entry->frames_ref);
        MP_TARRAY_REMOVE_AT(owner->cache, owner->num_cache, i);
    }
}

// Opened resource for this texture, opening it on first use. Returns a new
// reference owned by the caller, or NULL if the texture cannot be shared.
//
// The cache is keyed on the texture, not on the array slice: DXGI hands out one
// shared handle per *resource*, so a fixed decode pool (a single texture array
// with one slice per surface) needs exactly one open no matter how many slices
// the renderer samples. Keying on (texture, slice) opens the same multi-gigabyte
// allocation once per pool surface and exhausts the D3D12 device - at 8K a
// 30-surface pool is one 2 GB array, and OpenSharedHandle then fails with
// E_OUTOFMEMORY after a handful of slices.
static ID3D12Resource *cache_open(struct owner_priv *owner,
                                  struct ra_hwdec_mapper *mapper,
                                  ID3D11Texture2D *texture)
{
    AVBufferRef *frames_ref = mapper->src->hwctx;

    // Without a frames context there is no stable pool identity to cache on.
    if (frames_ref) {
        cache_flush_pool(owner, frames_ref);
        for (int i = 0; i < owner->num_cache; i++) {
            struct cached_surface *entry = &owner->cache[i];
            if (entry->texture == texture) {
                ID3D12Resource_AddRef(entry->opened);
                return entry->opened;
            }
        }
    }

    bool handle_owned = false;
    HANDLE handle = create_shared_handle(texture, owner->share_flags,
                                        &handle_owned);
    if (!handle) {
        MP_ERR(mapper, "d3d11va surface is not shareable (MiscFlags 0x%x).\n",
               owner->share_flags);
        return NULL;
    }
    ID3D12Resource *opened = NULL;
    HRESULT hr = ID3D12Device_OpenSharedHandle(owner->d3d12->device, handle,
                                               &IID_ID3D12Resource, (void **)&opened);
    if (handle_owned)
        CloseHandle(handle);
    owner->handle_opens++;
    if (FAILED(hr)) {
        MP_ERR(mapper, "Failed to open the shared d3d11va texture on D3D12: %s\n",
               mp_HRESULT_to_str(hr));
        return NULL;
    }

    // Without a frames context the opened reference is the caller's, which is
    // exactly the one OpenSharedHandle returned; caching needs a second.
    if (!frames_ref)
        return opened;

    if (owner->num_cache >= MAX_CACHED_SURFACES) {
        ID3D11Texture2D_Release(owner->cache[0].texture);
        ID3D12Resource_Release(owner->cache[0].opened);
        av_buffer_unref(&owner->cache[0].frames_ref);
        MP_TARRAY_REMOVE_AT(owner->cache, owner->num_cache, 0);
    }
    ID3D11Texture2D_AddRef(texture);
    ID3D12Resource_AddRef(opened);
    MP_TARRAY_APPEND(owner, owner->cache, owner->num_cache,
                     (struct cached_surface) {
                         .texture = texture,
                         .frames_ref = av_buffer_ref(frames_ref),
                         .opened = opened,
                     });
    return opened;
}

static void uninit(struct ra_hwdec *hw)
{
    struct owner_priv *p = hw->priv;
    hwdec_devices_remove(hw->devs, &p->hwctx);
    av_buffer_unref(&p->hwctx.av_device_ref);
    MP_VERBOSE(hw, "d3d11va interop: %d shared-handle opens for %d cached "
               "surfaces (MiscFlags 0x%x)\n", p->handle_opens, p->num_cache,
               p->share_flags);
    for (int i = 0; i < p->num_cache; i++) {
        ID3D11Texture2D_Release(p->cache[i].texture);
        ID3D12Resource_Release(p->cache[i].opened);
        av_buffer_unref(&p->cache[i].frames_ref);
    }
    p->num_cache = 0;
    for (int i = 0; i < p->num_pending; i++)
        ID3D12Resource_Release(p->pending[i].resource);
    p->num_pending = 0;
    SAFE_RELEASE(p->decode_fence);
    SAFE_RELEASE(p->render_fence);
    if (p->decode_fence_handle) {
        CloseHandle(p->decode_fence_handle);
        p->decode_fence_handle = NULL;
    }
    if (p->render_fence_handle) {
        CloseHandle(p->render_fence_handle);
        p->render_fence_handle = NULL;
    }
    SAFE_RELEASE(p->device);
}

static int init(struct ra_hwdec *hw)
{
    struct owner_priv *p = hw->priv;
    int level = hw->probing ? MSGL_V : MSGL_ERR;
    HRESULT hr;

    struct mp_d3d12_ctx *ctx = ra_d3d12_ctx_get(hw->ra_ctx);
    if (!ctx) {
        MP_MSG(hw, level, "This is not a native D3D12 GPU context.\n");
        return -1;
    }
    if (ctx->d3d12->software) {
        MP_MSG(hw, level, "d3d11va interop is disabled on WARP.\n");
        return -1;
    }

    p->gpu = ra_pl_get(hw->ra_ctx->ra);
    p->d3d12 = pl_d3d12_get(p->gpu);
    if (!p->d3d12 || p->d3d12 != ctx->d3d12)
        return -1;

    // The decode device must sit on the same adapter as the renderer, or the
    // shared handles cannot be opened on the D3D12 device.
    IDXGIAdapter1 *adapter =
        mp_get_dxgi_adapter_by_luid(hw->log, p->d3d12->adapter_luid);
    if (!adapter) {
        MP_MSG(hw, level, "No D3D11 adapter matches the D3D12 renderer adapter.\n");
        return -1;
    }

    d3d_load_dlls();
    if (!d3d11_D3D11CreateDevice) {
        MP_MSG(hw, level, "Failed to load D3D11 library\n");
        IDXGIAdapter1_Release(adapter);
        return -1;
    }

    hr = d3d11_D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL,
                                 D3D11_CREATE_DEVICE_VIDEO_SUPPORT |
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                 NULL, 0, D3D11_SDK_VERSION,
                                 &p->device, NULL, NULL);
    IDXGIAdapter1_Release(adapter);
    if (FAILED(hr)) {
        MP_MSG(hw, level, "Failed to create the D3D11 decode device: %s\n",
               mp_HRESULT_to_str(hr));
        return -1;
    }
    if (!d3d11_check_decoding(p->device)) {
        MP_MSG(hw, level, "The D3D11 decode device has no video decoder support.\n");
        SAFE_RELEASE(p->device);
        return -1;
    }

    ID3D10Multithread *multithread = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(p->device, &IID_ID3D10Multithread,
                                              (void **)&multithread))) {
        ID3D10Multithread_SetMultithreadProtected(multithread, TRUE);
        ID3D10Multithread_Release(multithread);
    }

    // Both fences are created on the renderer's device so the NT handles can
    // be extracted with ID3D12Device::CreateSharedHandle; FFmpeg opens them
    // on the D3D11 side with ID3D11Device5::OpenSharedFence.
    hr = ID3D12Device_CreateFence(p->d3d12->device, 0, D3D12_FENCE_FLAG_SHARED,
                                  &IID_ID3D12Fence, (void **)&p->decode_fence);
    if (SUCCEEDED(hr))
        hr = ID3D12Device_CreateFence(p->d3d12->device, 0, D3D12_FENCE_FLAG_SHARED,
                                      &IID_ID3D12Fence, (void **)&p->render_fence);
    if (SUCCEEDED(hr))
        hr = ID3D12Device_CreateSharedHandle(p->d3d12->device,
                                             (ID3D12DeviceChild *)p->decode_fence,
                                             NULL, GENERIC_ALL, NULL,
                                             &p->decode_fence_handle);
    if (SUCCEEDED(hr))
        hr = ID3D12Device_CreateSharedHandle(p->d3d12->device,
                                             (ID3D12DeviceChild *)p->render_fence,
                                             NULL, GENERIC_ALL, NULL,
                                             &p->render_fence_handle);
    if (FAILED(hr)) {
        MP_ERR(hw, "Failed to create the shared sync fences: %s\n",
               mp_HRESULT_to_str(hr));
        return -1;
    }

    AVBufferRef *device_ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!device_ref)
        return -1;
    AVHWDeviceContext *device_ctx = (void *)device_ref->data;
    AVD3D11VADeviceContext *device_hwctx = device_ctx->hwctx;
    device_hwctx->device = p->device;
    ID3D11Device_AddRef(p->device);
    device_hwctx->sync_decode_fence_handle = p->decode_fence_handle;
    device_hwctx->sync_render_fence_handle = p->render_fence_handle;

    if (av_hwdevice_ctx_init(device_ref) < 0) {
        MP_MSG(hw, level, "Failed initializing FFmpeg's D3D11VA device with "
               "external sync.\n");
        av_buffer_unref(&device_ref);
        return -1;
    }

    // All surfaces allocated from this device must be shareable with the D3D12
    // renderer. d3d11va_frames_init ORs the device flags into every frames
    // context created from this device. Which sharing flags a driver accepts
    // for decode surfaces is the whole game here (measured on NVIDIA 621.47,
    // see llm-wiki/d3d11va-interop.md):
    //  - NTHANDLE alone: CreateTexture2D fails with E_INVALIDARG for every
    //    format and bind combination, including plain render targets.
    //  - NTHANDLE|KEYEDMUTEX: creates and shares, but the decoder's
    //    DecoderBeginFrame then fails with E_INVALIDARG, so the surfaces are
    //    unusable for decoding.
    //  - SHARED|NTHANDLE: decodes and yields a real NT handle.
    //  - SHARED alone: decodes, but only the legacy DXGI handle is available.
    // Prefer the NT-handle combination and fall back when the driver rejects it
    // at creation time - the same failure the decoder would hit moments later.
    UINT nt_flags = D3D11_RESOURCE_MISC_SHARED |
                    D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    p->share_flags = probe_share_flags(p->device, nt_flags) ? nt_flags :
                     D3D11_RESOURCE_MISC_SHARED;
    MP_VERBOSE(hw, "Sharing decoder surfaces with MiscFlags 0x%x\n",
               p->share_flags);
    device_hwctx->MiscFlags |= p->share_flags;

    int num_formats = 0;
    for (int i = 0; i < MP_ARRAY_SIZE(formats); i++) {
        if (format_is_sampleable(p->d3d12->device, &formats[i]))
            p->supported_formats[num_formats++] =
                pixfmt2imgfmt(formats[i].pixfmt);
    }
    p->supported_formats[num_formats] = IMGFMT_NONE;
    if (!num_formats) {
        MP_MSG(hw, level, "The D3D12 device has no sampleable d3d11va formats.\n");
        av_buffer_unref(&device_ref);
        return -1;
    }

    p->hwctx = (struct mp_hwdec_ctx) {
        .driver_name = hw->driver->name,
        .av_device_ref = device_ref,
        .supported_formats = p->supported_formats,
        .hw_imgfmt = IMGFMT_D3D11,
    };
    hwdec_devices_add(hw->devs, &p->hwctx);
    return 0;
}

static int mapper_init(struct ra_hwdec_mapper *mapper)
{
    struct mapper_priv *p = mapper->priv;
    p->last_err_log = INT64_MIN;
    p->last_behind_log = INT64_MIN;
    mapper->dst_params = mapper->src_params;
    mapper->dst_params.imgfmt = mapper->src_params.hw_subfmt;
    mapper->dst_params.hw_subfmt = IMGFMT_NONE;
    p->format = find_format(mapper->dst_params.imgfmt);
    if (!p->format) {
        MP_ERR(mapper, "Unsupported d3d11va surface format: %s\n",
               mp_imgfmt_to_name(mapper->dst_params.imgfmt));
        return -1;
    }
    p->num_planes = p->format->num_planes;
    return 0;
}

static void mapper_unmap_locked(struct ra_hwdec_mapper *mapper)
{
    struct owner_priv *owner = mapper->owner->priv;
    struct mapper_priv *p = mapper->priv;

    retire_pending(owner);

    if (p->opened && p->desc) {
        int last = -1;
        for (int i = 0; i < p->num_planes; i++) {
            if (p->pltex[i])
                last = i;
        }

        if (last >= 0) {
            uint64_t value = ++owner->render_counter;
            bool signaled = false;
            for (int i = 0; i < p->num_planes; i++) {
                if (!p->pltex[i])
                    continue;
                bool ok = pl_d3d12_hold_ex(owner->gpu, pl_d3d12_hold_params(
                    .tex = p->pltex[i],
                    .state = D3D12_RESOURCE_STATE_COMMON,
                    .signal = i == last ? (pl_d3d12_fence) {
                        .fence = owner->render_fence,
                        .value = value,
                    } : (pl_d3d12_fence) {0}));
                if (i == last)
                    signaled = ok;
            }
            if (signaled) {
                // Publish the render-done value so the decoder waits for this
                // frame's rendering before reusing the surface. The signal was
                // queued above, ordered after the frame's sampling work.
                p->desc->sync_render_value = value;
                // Keep the opened resource alive until the GPU passed the
                // signal; retire_pending releases it later.
                MP_TARRAY_APPEND(owner, owner->pending, owner->num_pending,
                                 (struct pending_release) {
                                     .resource = p->opened,
                                     .fence_value = value,
                                 });
                p->opened = NULL;
            } else {
                MP_ERR(mapper, "Failed to hold d3d11va textures back to the decoder.\n");
                ID3D12Resource_Release(p->opened);
                p->opened = NULL;
            }
        } else {
            ID3D12Resource_Release(p->opened);
            p->opened = NULL;
        }
        p->desc = NULL;
    }

    for (int i = 0; i < 4; i++) {
        ra_tex_free(mapper->ra, &mapper->tex[i]);
        p->pltex[i] = NULL;
    }
}

static AVD3D11VADeviceContext *mapper_device(struct ra_hwdec_mapper *mapper)
{
    struct owner_priv *owner = mapper->owner->priv;
    AVHWDeviceContext *device = (void *)owner->hwctx.av_device_ref->data;
    return device->hwctx;
}

static void mapper_unmap(struct ra_hwdec_mapper *mapper)
{
    // Serialize the descriptor value publish against the decoder's reads and
    // submissions, which hold the same lock.
    AVD3D11VADeviceContext *device = mapper_device(mapper);
    device->lock(device->lock_ctx);
    mapper_unmap_locked(mapper);
    device->unlock(device->lock_ctx);
}

static void mapper_uninit(struct ra_hwdec_mapper *mapper)
{
}

static int mapper_map_locked(struct ra_hwdec_mapper *mapper)
{
    struct owner_priv *owner = mapper->owner->priv;
    struct mapper_priv *p = mapper->priv;
    if (!mapper->src || !mapper->src->planes[0] || !mapper->src->bufs[0])
        return -1;

    ID3D11Texture2D *texture = (void *)mapper->src->planes[0];
    intptr_t index = (intptr_t)mapper->src->planes[1];
    AVD3D11FrameDescriptor *desc = (void *)mapper->src->bufs[0]->data;
    if (desc->texture != texture || desc->index != index) {
        MP_ERR(mapper, "d3d11va frame descriptor does not match its planes.\n");
        return -1;
    }

    uint64_t decode_value = desc->sync_decode_value;
    if (!decode_value) {
        // The frame was not produced by the external-sync decoder path (e.g.
        // a filter output); sampling it without a decode-done wait would race
        // the producer, so refuse the map and let mpv fall back.
        int64_t now = mp_time_ns();
        if (p->last_err_log == INT64_MIN ||
            now - p->last_err_log >= MP_TIME_S_TO_NS(1))
        {
            p->last_err_log = now;
            MP_ERR(mapper, "d3d11va frame has no decode-sync value; "
                   "cannot map it zero-copy.\n");
        }
        return -1;
    }

    // Report when the renderer samples a surface whose decode is still in
    // flight: the wait below still orders the reads, but a persistent count
    // means the decoder is behind and the interop is doing cross-API fences on
    // the critical path.
    AVD3D11VADeviceContext *device = mapper_device(mapper);
    if (device->sync_decode_fence &&
        ID3D11Fence_GetCompletedValue(device->sync_decode_fence) < decode_value)
    {
        int64_t now = mp_time_ns();
        if (p->last_behind_log == INT64_MIN ||
            now - p->last_behind_log >= MP_TIME_S_TO_NS(1))
        {
            p->last_behind_log = now;
            MP_VERBOSE(mapper, "d3d11va: decode fence not signaled at map "
                       "(%llu/%llu); render queue will wait\n",
                       (unsigned long long) ID3D11Fence_GetCompletedValue(
                           device->sync_decode_fence),
                       (unsigned long long) decode_value);
        }
    }

    D3D11_TEXTURE2D_DESC texdesc;
    ID3D11Texture2D_GetDesc(texture, &texdesc);
    if (texdesc.Format != p->format->resource_format) {
        MP_ERR(mapper, "Unexpected d3d11va resource format (%d).\n",
               (int)texdesc.Format);
        return -1;
    }
    if (index < 0 || index >= texdesc.ArraySize)
        return -1;
    if (texdesc.Width > INT_MAX || texdesc.Height > INT_MAX)
        return -1;

    // Opened once per pool surface and reused for every frame that decodes
    // into it (cache_open). The reference handed to us here is held until the
    // render fence passes (see mapper_unmap_locked), so the resource cannot be
    // released while the GPU still samples it.
    ID3D12Resource *opened = cache_open(owner, mapper, texture);
    if (!opened)
        return -1;

    struct mp_image layout = {0};
    mp_image_setfmt(&layout, mapper->dst_params.imgfmt);
    mp_image_set_size(&layout, texdesc.Width, texdesc.Height);
    p->desc = desc;
    p->opened = opened;

    // All planes are views into the same resource and fence; wait for the
    // decode fence once (on plane 0), like the d3d12va mapper does.
    for (int i = 0; i < p->num_planes; i++) {
        p->pltex[i] = pl_d3d12_wrap(owner->gpu, pl_d3d12_wrap_params(
            .resource = opened,
            .format = p->format->plane_formats[i],
            .width = mp_image_plane_w(&layout, i),
            .height = mp_image_plane_h(&layout, i),
            .array_slice = index,
            .plane_slice = i));
        if (!p->pltex[i])
            goto error;

        pl_d3d12_release_ex(owner->gpu, pl_d3d12_release_params(
            .tex = p->pltex[i],
            .state = D3D12_RESOURCE_STATE_COMMON,
            .wait = i == 0 ? (pl_d3d12_fence) {
                .fence = owner->decode_fence,
                .value = decode_value,
            } : (pl_d3d12_fence) {0}));

        struct ra_tex *ratex = talloc_ptrtype(NULL, ratex);
        if (!mppl_wrap_tex(mapper->ra, p->pltex[i], ratex)) {
            talloc_free(ratex);
            goto error;
        }
        mapper->tex[i] = ratex;
    }
    return 0;

error:
    mapper_unmap_locked(mapper);
    return -1;
}

static int mapper_map(struct ra_hwdec_mapper *mapper)
{
    // Serialize the descriptor value read against the decoder's publishes,
    // which hold the same lock.
    AVD3D11VADeviceContext *device = mapper_device(mapper);
    device->lock(device->lock_ctx);
    int ret = mapper_map_locked(mapper);
    device->unlock(device->lock_ctx);
    return ret;
}

const struct ra_hwdec_driver ra_hwdec_d3d11va_d3d12 = {
    .name = "d3d11va",
    .imgfmts = {IMGFMT_D3D11, 0},
    .device_type = AV_HWDEVICE_TYPE_D3D11VA,
    .priv_size = sizeof(struct owner_priv),
    .init = init,
    .uninit = uninit,
    .mapper = &(const struct ra_hwdec_mapper_driver) {
        .priv_size = sizeof(struct mapper_priv),
        .init = mapper_init,
        .uninit = mapper_uninit,
        .map = mapper_map,
        .unmap = mapper_unmap,
    },
};
