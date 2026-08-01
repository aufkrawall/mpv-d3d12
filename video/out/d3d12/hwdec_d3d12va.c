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
#include <d3d12.h>

#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d12va.h>
#include <libavutil/version.h>
#include <libplacebo/d3d12.h>

#include "common/common.h"
#include "video/fmt-conversion.h"
#include "video/hwdec.h"
#include "video/img_format.h"
#include "video/mp_image.h"
#include "video/out/d3d12/context.h"
#include "video/out/gpu/hwdec.h"
#include "video/out/placebo/ra_pl.h"

struct d3d12va_format {
    enum AVPixelFormat pixfmt;
    DXGI_FORMAT resource_format;
    int num_planes;
    DXGI_FORMAT plane_formats[2];
};

static const struct d3d12va_format formats[] = {
    { AV_PIX_FMT_NV12, DXGI_FORMAT_NV12, 2,
      { DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM } },
    { AV_PIX_FMT_P010, DXGI_FORMAT_P010, 2,
      { DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM } },
    { AV_PIX_FMT_P012, DXGI_FORMAT_P016, 2,
      { DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM } },
};

struct owner_priv {
    struct mp_hwdec_ctx hwctx;
    pl_gpu gpu;
    pl_d3d12 d3d12;
    int supported_formats[MP_ARRAY_SIZE(formats) + 1];
};

struct mapper_priv {
    const struct d3d12va_format *format;
    AVD3D12VAFrame *frame;
    pl_tex pltex[4];
};

static int d3d12_imgfmt(int index)
{
    return index == 0 ? pixfmt2imgfmt(AV_PIX_FMT_D3D12) : IMGFMT_NONE;
}

static const struct d3d12va_format *find_format(int imgfmt)
{
    for (int i = 0; i < MP_ARRAY_SIZE(formats); i++) {
        if (pixfmt2imgfmt(formats[i].pixfmt) == imgfmt)
            return &formats[i];
    }
    return NULL;
}

static bool format_is_sampleable(ID3D12Device *device,
                                 const struct d3d12va_format *format)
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

static void uninit(struct ra_hwdec *hw)
{
    struct owner_priv *p = hw->priv;
    hwdec_devices_remove(hw->devs, &p->hwctx);
    av_buffer_unref(&p->hwctx.av_device_ref);
}

static int init(struct ra_hwdec *hw)
{
    struct owner_priv *p = hw->priv;
    int level = hw->probing ? MSGL_V : MSGL_ERR;
    struct mp_d3d12_ctx *ctx = ra_d3d12_ctx_get(hw->ra_ctx);
    if (!ctx) {
        MP_MSG(hw, level, "This is not a native D3D12 GPU context.\n");
        return -1;
    }
    if (ctx->d3d12->software) {
        MP_MSG(hw, level, "Native D3D12VA is disabled on WARP.\n");
        return -1;
    }

    p->gpu = ra_pl_get(hw->ra_ctx->ra);
    p->d3d12 = pl_d3d12_get(p->gpu);
    if (!p->d3d12 || p->d3d12 != ctx->d3d12)
        return -1;

    AVBufferRef *device_ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D12VA);
    if (!device_ref)
        return -1;
    AVHWDeviceContext *device_ctx = (void *) device_ref->data;
    AVD3D12VADeviceContext *device_hwctx = device_ctx->hwctx;
    device_hwctx->device = p->d3d12->device;
    ID3D12Device_AddRef(device_hwctx->device);

    if (av_hwdevice_ctx_init(device_ref) < 0) {
        MP_MSG(hw, level, "Failed initializing FFmpeg's D3D12VA device.\n");
        av_buffer_unref(&device_ref);
        return -1;
    }

    int num_formats = 0;
    for (int i = 0; i < MP_ARRAY_SIZE(formats); i++) {
        if (format_is_sampleable(p->d3d12->device, &formats[i]))
            p->supported_formats[num_formats++] =
                pixfmt2imgfmt(formats[i].pixfmt);
    }
    p->supported_formats[num_formats] = IMGFMT_NONE;
    if (!num_formats) {
        MP_MSG(hw, level, "The D3D12 device has no sampleable D3D12VA formats.\n");
        av_buffer_unref(&device_ref);
        return -1;
    }

    p->hwctx = (struct mp_hwdec_ctx) {
        .driver_name = hw->driver->name,
        .av_device_ref = device_ref,
        .supported_formats = p->supported_formats,
        .hw_imgfmt = d3d12_imgfmt(0),
    };
    hwdec_devices_add(hw->devs, &p->hwctx);
    return 0;
}

static int mapper_init(struct ra_hwdec_mapper *mapper)
{
    struct mapper_priv *p = mapper->priv;
    mapper->dst_params = mapper->src_params;
    mapper->dst_params.imgfmt = mapper->src_params.hw_subfmt;
    mapper->dst_params.hw_subfmt = IMGFMT_NONE;
    p->format = find_format(mapper->dst_params.imgfmt);
    if (!p->format) {
        MP_ERR(mapper, "Unsupported D3D12VA surface format: %s\n",
               mp_imgfmt_to_name(mapper->dst_params.imgfmt));
        return -1;
    }
    return 0;
}

static void mapper_unmap(struct ra_hwdec_mapper *mapper)
{
    struct owner_priv *owner = mapper->owner->priv;
    struct mapper_priv *p = mapper->priv;

    int last = -1;
    int num_planes = p->format ? p->format->num_planes : 0;
    for (int i = 0; i < num_planes; i++) {
        if (p->pltex[i])
            last = i;
    }

    if (p->frame && last >= 0) {
        uint64_t signal_value = p->frame->sync_ctx.fence_value + 1;
        bool signaled = false;
        for (int i = 0; i < num_planes; i++) {
            if (!p->pltex[i])
                continue;
            bool ok = pl_d3d12_hold_ex(owner->gpu, pl_d3d12_hold_params(
                .tex = p->pltex[i],
                .state = D3D12_RESOURCE_STATE_COMMON,
                .signal = i == last ? (pl_d3d12_fence) {
                    .fence = p->frame->sync_ctx.fence,
                    .value = signal_value,
                } : (pl_d3d12_fence) {0}));
            if (i == last)
                signaled = ok;
            p->pltex[i] = NULL;
        }
        if (signaled)
            p->frame->sync_ctx.fence_value = signal_value;
    }

    for (int i = 0; i < 4; i++) {
        ra_tex_free(mapper->ra, &mapper->tex[i]);
        p->pltex[i] = NULL;
    }
    p->frame = NULL;
}

static void mapper_uninit(struct ra_hwdec_mapper *mapper)
{
}

static D3D12_RESOURCE_DESC resource_desc(ID3D12Resource *resource)
{
    D3D12_RESOURCE_DESC desc;
    ID3D12Resource_GetDesc(resource, &desc);
    return desc;
}

static int mapper_map(struct ra_hwdec_mapper *mapper)
{
    struct owner_priv *owner = mapper->owner->priv;
    struct mapper_priv *p = mapper->priv;
    if (!mapper->src || !mapper->src->hwctx || !mapper->src->planes[0])
        return -1;

    AVD3D12VAFrame *frame = (void *) mapper->src->planes[0];
    if (!frame->texture || !frame->sync_ctx.fence)
        return -1;

    D3D12_RESOURCE_DESC desc = resource_desc(frame->texture);
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc.Format != p->format->resource_format)
    {
        MP_ERR(mapper, "Unexpected D3D12VA resource format (%d).\n",
               (int) desc.Format);
        return -1;
    }

    unsigned array_slice = 0;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 12, 100)
    if (frame->flags & AV_D3D12VA_FRAME_FLAG_TEXTURE_ARRAY)
        array_slice = frame->subresource_index;
#endif
    if (array_slice >= desc.DepthOrArraySize)
        return -1;
    if (desc.Width > INT_MAX || desc.Height > INT_MAX)
        return -1;

    struct mp_image layout = {0};
    mp_image_setfmt(&layout, mapper->dst_params.imgfmt);
    mp_image_set_size(&layout, (int) desc.Width, (int) desc.Height);
    p->frame = frame;

    for (int i = 0; i < p->format->num_planes; i++) {
        p->pltex[i] = pl_d3d12_wrap(owner->gpu, pl_d3d12_wrap_params(
            .resource = frame->texture,
            .format = p->format->plane_formats[i],
            .width = mp_image_plane_w(&layout, i),
            .height = mp_image_plane_h(&layout, i),
            .array_slice = array_slice,
            .plane_slice = i));
        if (!p->pltex[i])
            goto error;

        pl_d3d12_release_ex(owner->gpu, pl_d3d12_release_params(
            .tex = p->pltex[i],
            .state = D3D12_RESOURCE_STATE_COMMON,
            .wait = i == 0 ? (pl_d3d12_fence) {
                .fence = frame->sync_ctx.fence,
                .value = frame->sync_ctx.fence_value,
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
    mapper_unmap(mapper);
    return -1;
}

const struct ra_hwdec_driver ra_hwdec_d3d12va = {
    .name = "d3d12va",
    .get_imgfmt = d3d12_imgfmt,
    .device_type = AV_HWDEVICE_TYPE_D3D12VA,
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
