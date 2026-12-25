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
#include "video/out/perfprofiling.h"
#include "video/out/placebo/ra_pl.h"
#include "osdep/timer.h"

// Zero-copy d3d11va interop for the native D3D12 renderer.
//
// D3D11On12 cannot do video decoding, so decoding runs on a native D3D11
// device created on the same adapter (LUID) as the renderer's D3D12 device.
// The decoder's surfaces are created as shareable textures (see
// probe_share_format) and opened on the D3D12 device, which samples them
// directly - no CPU roundtrip and no GPU copy. Opening a shared handle is a
// ~200 us synchronous driver call on NVIDIA (measured, resolution independent
// and not blocking on GPU work), so each pool texture/resource is opened once
// and the result cached for all of its array slices (struct cached_surface).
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
// when a different frames context shows up (resolution or file change) and once
// the last mapper is gone: they pin the whole decoder pool, which can be
// gigabytes, and nothing might ever be mapped again (software decoded files).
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

    // Opened resources per pool texture/resource, see cached_surface.
    struct cached_surface *cache;
    int num_cache;
    int handle_opens;
    int cache_errors;
    int64_t last_cache_error_log;

    // Opened shared resources whose rendering may still be in flight; retired
    // once render_fence passes their value.
    struct pending_release *pending;
    int num_pending;

    int num_mappers;

    int supported_formats[MP_ARRAY_SIZE(formats) + 1];
};

struct share_probe_error {
    HRESULT hr;
    const char *stage;
    DXGI_FORMAT format;
    UINT bind_flags;
};

struct mapper_priv {
    const struct d3d11va_d3d12_format *format;
    AVD3D11FrameDescriptor *desc;
    ID3D12Resource *opened;
    pl_tex pltex[4];
    int num_planes;
    bool counted; // in owner_priv.num_mappers
    bool share_probe_done;
    bool share_probe_ok;
    struct share_probe_error share_error;
    int64_t last_probe_log;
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

// NT handle for surfaces created with SHARED|NTHANDLE, legacy DXGI handle
// otherwise. Returns NULL if the surface is not shareable at all. Only an NT
// handle created here is owned by the caller (*owned); a legacy shared handle
// belongs to the resource and must not be closed.
static HANDLE create_shared_handle(ID3D11Texture2D *texture, UINT share_flags,
                                  bool *owned, HRESULT *result)
{
    HANDLE handle = NULL;
    HRESULT hr = S_OK;
    *owned = false;
    if (share_flags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) {
        IDXGIResource1 *resource1 = NULL;
        hr = ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIResource1,
                                            (void **)&resource1);
        if (SUCCEEDED(hr)) {
            hr = IDXGIResource1_CreateSharedHandle(resource1, NULL,
                DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                NULL, &handle);
            IDXGIResource1_Release(resource1);
            if (SUCCEEDED(hr) && handle) {
                *owned = true;
                goto done;
            }
            if (SUCCEEDED(hr))
                hr = E_FAIL;
        }
        handle = NULL;
    }

    IDXGIResource *resource = NULL;
    hr = ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIResource,
                                        (void **)&resource);
    if (SUCCEEDED(hr)) {
        hr = IDXGIResource_GetSharedHandle(resource, &handle);
        IDXGIResource_Release(resource);
        if (FAILED(hr))
            handle = NULL;
        if (SUCCEEDED(hr) && !handle)
            hr = E_FAIL;
    }

done:
    if (result)
        *result = hr;
    return handle;
}

// Probe a 64x64 resource with the requested format, bind flags and array size.
// This covers CreateTexture2D, shared-handle acquisition and D3D12
// OpenSharedHandle; it does not cover production-size allocations,
// DecoderBeginFrame or real codec submission.
static bool probe_share_format(ID3D11Device *device, ID3D12Device *d3d12,
                               DXGI_FORMAT format, UINT bind_flags,
                               UINT array_size, UINT share_flags,
                               struct share_probe_error *error)
{
    D3D11_TEXTURE2D_DESC desc = {
        .Width = 64,
        .Height = 64,
        .MipLevels = 1,
        .ArraySize = array_size,
        .Format = format,
        .SampleDesc = { .Count = 1 },
        .Usage = D3D11_USAGE_DEFAULT,
        .BindFlags = bind_flags,
        .MiscFlags = share_flags,
    };
    ID3D11Texture2D *texture = NULL;
    ID3D12Resource *opened = NULL;
    HANDLE handle = NULL;
    bool handle_owned = false;
    const char *stage = "CreateTexture2D";
    HRESULT hr = ID3D11Device_CreateTexture2D(device, &desc, NULL, &texture);
    if (FAILED(hr))
        goto fail;

    stage = "CreateSharedHandle/GetSharedHandle";
    handle = create_shared_handle(texture, share_flags, &handle_owned, &hr);
    if (!handle)
        goto fail;

    stage = "ID3D12Device_OpenSharedHandle";
    hr = ID3D12Device_OpenSharedHandle(d3d12, handle, &IID_ID3D12Resource,
                                       (void **)&opened);
    if (SUCCEEDED(hr) && !opened)
        hr = E_FAIL;
    if (FAILED(hr))
        goto fail;

    if (handle_owned)
        CloseHandle(handle);
    ID3D12Resource_Release(opened);
    ID3D11Texture2D_Release(texture);
    return true;

fail:
    if (SUCCEEDED(hr))
        hr = E_FAIL;
    if (handle && handle_owned)
        CloseHandle(handle);
    if (opened)
        ID3D12Resource_Release(opened);
    if (texture)
        ID3D11Texture2D_Release(texture);
    if (error) {
        *error = (struct share_probe_error){
            .hr = hr, .stage = stage, .format = format, .bind_flags = bind_flags,
        };
    }
    return false;
}

struct share_probe_score {
    int decode;
    int output;
};

static struct share_probe_score probe_common_share_flags(
    struct owner_priv *owner, struct ra_hwdec *hw, UINT share_flags,
    struct share_probe_error *decode_error)
{
    struct share_probe_score score = {0};
    // ff_dxva2_frames_init() currently selects NV12/P010 and adds
    // D3D11_BIND_DECODER. Filter/transfer pools use RTV|SRV through
    // mp_update_av_hw_frames_pool(). Probe those exact bind classes.
    for (int i = 0; i < 2; i++) {
        const struct d3d11va_d3d12_format *format = &formats[i];
        if (!format_is_sampleable(owner->d3d12->device, format))
            continue;
        const char *name = mp_imgfmt_to_name(pixfmt2imgfmt(format->pixfmt));
        struct share_probe_error error;
        if (probe_share_format(owner->device, owner->d3d12->device,
                               format->resource_format, D3D11_BIND_DECODER,
                               2, share_flags, &error))
        {
            score.decode++;
        } else {
            *decode_error = error;
            MP_VERBOSE(hw, "D3D11VA share probe failed for %s decoder bind "
                       "0x%x, MiscFlags 0x%x at %s: %s\n", name,
                       error.bind_flags, share_flags, error.stage,
                       mp_HRESULT_to_str(error.hr));
        }
        if (probe_share_format(owner->device, owner->d3d12->device,
                               format->resource_format,
                               D3D11_BIND_RENDER_TARGET |
                               D3D11_BIND_SHADER_RESOURCE,
                               1, share_flags, &error))
        {
            score.output++;
        } else {
            MP_VERBOSE(hw, "D3D11VA share probe failed for %s output bind "
                       "0x%x, MiscFlags 0x%x at %s: %s\n", name,
                       error.bind_flags, share_flags, error.stage,
                       mp_HRESULT_to_str(error.hr));
        }
    }
    return score;
}

// Forget every surface that does not belong to the given frames context, or
// all of them if it is NULL.
static void cache_flush_pool(struct owner_priv *owner, AVBufferRef *frames_ref)
{
    for (int i = 0; i < owner->num_cache; ) {
        struct cached_surface *entry = &owner->cache[i];
        if (frames_ref && entry->frames_ref->data == frames_ref->data) {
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
// allocation once per array slice and exhausts the D3D12 device - at 8K a
// 30-surface pool is one 2 GB array, and OpenSharedHandle then fails with
// E_OUTOFMEMORY after a handful of slices.
static void cache_open_error(struct owner_priv *owner,
                             struct ra_hwdec_mapper *mapper,
                             const char *stage, HRESULT hr)
{
    owner->cache_errors++;
    int64_t now = mp_time_ns();
    if (owner->last_cache_error_log != INT64_MIN &&
        now - owner->last_cache_error_log < MP_TIME_S_TO_NS(1))
        return;
    owner->last_cache_error_log = now;
    MP_ERR(mapper, "d3d11va cache open failed at %s (MiscFlags 0x%x): %s "
           "(%d errors total%s)\n", stage, owner->share_flags,
           mp_HRESULT_to_str(hr), owner->cache_errors,
           owner->cache_errors > 1 ? "; repeats suppressed" : "");
}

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
    HRESULT hr = S_OK;
    HANDLE handle = create_shared_handle(texture, owner->share_flags,
                                        &handle_owned, &hr);
    if (!handle) {
        cache_open_error(owner, mapper, "CreateSharedHandle/GetSharedHandle", hr);
        return NULL;
    }
    ID3D12Resource *opened = NULL;
    hr = ID3D12Device_OpenSharedHandle(owner->d3d12->device, handle,
                                       &IID_ID3D12Resource, (void **)&opened);
    if (handle_owned)
        CloseHandle(handle);
    if (SUCCEEDED(hr) && !opened)
        hr = E_FAIL;
    if (FAILED(hr)) {
        if (opened)
            ID3D12Resource_Release(opened);
        cache_open_error(owner, mapper, "ID3D12Device_OpenSharedHandle", hr);
        return NULL;
    }
    owner->handle_opens++;

    // Without a frames context the opened reference is the caller's, which is
    // exactly the one OpenSharedHandle returned; caching needs a second.
    if (!frames_ref)
        return opened;

    // Allocate the cache reference before taking any additional texture or
    // resource references. On OOM, return the original opened reference via
    // the existing uncached path instead of appending a NULL frames_ref.
    AVBufferRef *cache_ref = av_buffer_ref(frames_ref);
    if (!cache_ref) {
        cache_open_error(owner, mapper, "av_buffer_ref", E_OUTOFMEMORY);
        return opened;
    }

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
                         .frames_ref = cache_ref,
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
               "resources (MiscFlags 0x%x, %d cache errors)\n",
               p->handle_opens, p->num_cache, p->share_flags, p->cache_errors);
    cache_flush_pool(p, NULL);
    // Drain in-flight GPU work before releasing opened shared resources and
    // interop fences so the DIRECT queue cannot still reference them.
    if (p->num_pending > 0 && p->gpu)
        pl_gpu_finish(p->gpu);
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
    p->last_cache_error_log = INT64_MIN;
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
    // renderer. Probe the common decode/output formats with their actual bind
    // classes and the production handle/open path. Prefer the most decode
    // formats, then the most output formats, retaining NT handles on a tie.
    // Other formats are probed with their actual bind flags on first map.
    // DecoderBeginFrame and real codec submission are deliberately not claimed
    // to be covered by these probes.
    UINT nt_flags = D3D11_RESOURCE_MISC_SHARED |
                    D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    UINT legacy_flags = D3D11_RESOURCE_MISC_SHARED;
    struct share_probe_error nt_error = {0}, legacy_error = {0};
    struct share_probe_score nt_score =
        probe_common_share_flags(p, hw, nt_flags, &nt_error);
    struct share_probe_score legacy_score =
        probe_common_share_flags(p, hw, legacy_flags, &legacy_error);
    bool use_nt = nt_score.decode > 0 &&
        (nt_score.decode > legacy_score.decode ||
         (nt_score.decode == legacy_score.decode &&
          nt_score.output >= legacy_score.output));
    if (!use_nt && legacy_score.decode == 0) {
        if (nt_error.stage) {
            MP_MSG(hw, level, "D3D11VA NT share probe failed for format %d, "
                   "bind 0x%x at %s: %s\n", (int)nt_error.format,
                   nt_error.bind_flags, nt_error.stage,
                   mp_HRESULT_to_str(nt_error.hr));
        }
        if (legacy_error.stage) {
            MP_MSG(hw, level, "D3D11VA legacy share probe failed for format %d, "
                   "bind 0x%x at %s: %s\n", (int)legacy_error.format,
                   legacy_error.bind_flags, legacy_error.stage,
                   mp_HRESULT_to_str(legacy_error.hr));
        }
        MP_MSG(hw, level, "No D3D11VA decode format passed the shared-surface "
               "creation/handle/D3D12-open probes. Use --hwdec=d3d11va-copy "
               "or different hardware/a driver with working shared decode "
               "surfaces. DecoderBeginFrame is not covered by these probes.\n");
        av_buffer_unref(&device_ref);
        return -1;
    }
    p->share_flags = use_nt ? nt_flags : legacy_flags;
    MP_VERBOSE(hw, "Sharing decoder surfaces with MiscFlags 0x%x "
               "(NT decode/output %d/%d, legacy decode/output %d/%d)\n",
               p->share_flags, nt_score.decode, nt_score.output,
               legacy_score.decode, legacy_score.output);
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
    struct owner_priv *owner = mapper->owner->priv;
    struct mapper_priv *p = mapper->priv;
    p->last_err_log = INT64_MIN;
    p->last_behind_log = INT64_MIN;
    p->last_probe_log = INT64_MIN;
    p->share_probe_done = false;
    p->share_probe_ok = false;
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
    p->counted = true;
    owner->num_mappers++;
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
                    .defer_submit = i != last,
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
        // If mapping failed halfway, the last plane has no ra_tex owning it.
        if (!mapper->tex[i])
            pl_tex_destroy(owner->gpu, &p->pltex[i]);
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
    struct owner_priv *owner = mapper->owner->priv;
    struct mapper_priv *p = mapper->priv;
    if (!p->counted || --owner->num_mappers > 0)
        return;

    // Surfaces that are still being rendered are kept alive by `pending`, which
    // is otherwise only retired by the next unmap. This happens on format
    // changes at most, so waiting for the last frame is fine.
    if (owner->num_pending) {
        pl_gpu_finish(owner->gpu);
        retire_pending(owner);
    }
    if (owner->num_cache) {
        MP_VERBOSE(mapper, "d3d11va interop: releasing %d cached resources\n",
                   owner->num_cache);
    }
    cache_flush_pool(owner, NULL);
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
    uint64_t decode_completed = device->sync_decode_fence ?
        ID3D11Fence_GetCompletedValue(device->sync_decode_fence) : 0;
    if (device->sync_decode_fence && decode_completed < decode_value) {
        struct vo *vo = mapper->owner->ra_ctx ? mapper->owner->ra_ctx->vo : NULL;
        if (vo) {
            perfprofiling_frame_decode(vo,
                (int64_t)(decode_value - decode_completed));
        }
        int64_t now = mp_time_ns();
        if (p->last_behind_log == INT64_MIN ||
            now - p->last_behind_log >= MP_TIME_S_TO_NS(1))
        {
            p->last_behind_log = now;
            MP_VERBOSE(mapper, "d3d11va: decode fence not signaled at map "
                       "(%llu/%llu); render queue will wait\n",
                       (unsigned long long)decode_completed,
                       (unsigned long long)decode_value);
            if (vo) {
                perfprofiling_event(vo, PP_EVENT_DECODE_BEHIND,
                    "d3d11va: decode fence %llu/%llu not signaled at map "
                    "(renderer stall)",
                    (unsigned long long)decode_completed,
                    (unsigned long long)decode_value);
            }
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

    if (!p->share_probe_done) {
        p->share_probe_done = true;
        // Probe only 64x64 with one or two slices. Format, bind flags and the
        // handle/open path are exact, but production dimensions and array
        // counts are not: size-dependent allocation failures (including 8K
        // 30-slice pools and real codec submission) remain a hardware residual.
        UINT probe_slices = texdesc.ArraySize > 1 ? 2 : 1;
        p->share_probe_ok = probe_share_format(owner->device,
            owner->d3d12->device, texdesc.Format, texdesc.BindFlags,
            probe_slices, owner->share_flags, &p->share_error);
    }
    if (!p->share_probe_ok) {
        int64_t now = mp_time_ns();
        if (p->last_probe_log == INT64_MIN ||
            now - p->last_probe_log >= MP_TIME_S_TO_NS(1))
        {
            p->last_probe_log = now;
            MP_ERR(mapper, "D3D11VA shared-surface probe failed for format %d, "
                   "bind flags 0x%x, MiscFlags 0x%x at %s: %s. Zero-copy cannot "
                   "map this surface; use --hwdec=d3d11va-copy or select a "
                   "supported format/driver. DecoderBeginFrame is not covered "
                   "by this probe.\n", (int)p->share_error.format,
                   p->share_error.bind_flags, owner->share_flags,
                   p->share_error.stage, mp_HRESULT_to_str(p->share_error.hr));
        }
        return -1;
    }

    // Opened once per pool texture/resource and reused for every array slice
    // and frame that decodes into it (cache_open). The reference handed to us
    // here is held until the render fence passes (see mapper_unmap_locked), so
    // the resource cannot be released while the GPU still samples it.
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
