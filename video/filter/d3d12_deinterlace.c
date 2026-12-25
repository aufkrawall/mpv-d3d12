/*
 * This file is part of mpv.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include <limits.h>
#include <math.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/deinterlacing.h>

#include "common/common.h"
#include "video/fmt-conversion.h"
#include "video/out/placebo/utils.h"
#include "d3d12_deinterlace_internal.h"

struct output_pool {
    ID3D12Device *device;
    D3D12_RESOURCE_DESC desc;
};

static void free_frame(void *opaque, uint8_t *data)
{
    AVD3D12VAFrame *frame = (void *)data;
    if (frame->texture)
        ID3D12Resource_Release(frame->texture);
    if (frame->sync_ctx.fence)
        ID3D12Fence_Release(frame->sync_ctx.fence);
    av_free(frame);
}

static AVBufferRef *alloc_frame(void *opaque, size_t size)
{
    struct output_pool *pool = opaque;
    AVD3D12VAFrame *frame = av_mallocz(sizeof(*frame));
    if (!frame)
        return NULL;
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    HRESULT hr = ID3D12Device_CreateCommittedResource(pool->device, &heap,
        D3D12_HEAP_FLAG_NONE, &pool->desc, D3D12_RESOURCE_STATE_COMMON, NULL,
        &IID_ID3D12Resource, (void **)&frame->texture);
    if (SUCCEEDED(hr)) {
        hr = ID3D12Device_CreateFence(pool->device, 0, D3D12_FENCE_FLAG_NONE,
            &IID_ID3D12Fence, (void **)&frame->sync_ctx.fence);
    }
    AVBufferRef *buf = SUCCEEDED(hr) ? av_buffer_create((uint8_t *)frame,
        sizeof(*frame), free_frame, NULL, 0) : NULL;
    if (!buf)
        free_frame(NULL, (uint8_t *)frame);
    return buf;
}

static void free_pool(void *opaque)
{
    struct output_pool *pool = opaque;
    ID3D12Device_Release(pool->device);
    av_free(pool);
}

static struct mp_image *new_output(struct mp_d3d12_deint *p, struct mp_image *in)
{
    AVFrame *frame = av_frame_alloc();
    if (!frame)
        return NULL;
    frame->format = AV_PIX_FMT_D3D12;
    frame->width = in->w;
    frame->height = in->h;
    frame->hw_frames_ctx = av_buffer_ref(p->hwframes);
    frame->buf[0] = av_buffer_pool_get(p->pool);
    if (frame->hw_frames_ctx && frame->buf[0])
        frame->data[0] = frame->buf[0]->data;
    struct mp_image *out = frame->data[0] ? mp_image_from_av_frame(frame) : NULL;
    av_frame_free(&frame);
    if (out) {
        mp_image_copy_attributes(out, in);
        out->params = in->params;
        out->fields = 0;
    }
    return out;
}

struct mp_d3d12_deint *mp_d3d12_deint_create(struct mp_log *log,
    AVBufferRef *hwframes, ID3D12CommandQueue *queue,
    const struct mp_image *format, bool force_bwdif)
{
    if (!hwframes || !queue || !format->planes[0])
        return NULL;
    AVHWFramesContext *frames = (void *)hwframes->data;
    if (frames->format != AV_PIX_FMT_D3D12)
        return NULL;
    struct mp_d3d12_deint *p = talloc_zero(NULL, struct mp_d3d12_deint);
    p->log = log;
    p->hwframes = av_buffer_ref(hwframes);
    if (!p->hwframes)
        goto error;
    p->device = frames->device_ctx->hwctx;
    p->past = p->future = 1; // BWDIF, including native stream boundaries
    p->fps = format->nominal_fps;
    if (!(p->fps > 0) && format->pkt_duration > 0)
        p->fps = 1 / format->pkt_duration;
    if (!isfinite(p->fps) || p->fps <= 0 || p->fps > 240)
        p->fps = 0; // no guessed native rate; BWDIF uses timestamps instead

    enum AVPixelFormat sw = imgfmt2pixfmt(format->params.hw_subfmt);
    switch (sw) {
    case AV_PIX_FMT_NV12:
        p->resource_format = DXGI_FORMAT_NV12;
        p->depth = 8;
        p->plane_formats[0] = DXGI_FORMAT_R8_UNORM;
        p->plane_formats[1] = DXGI_FORMAT_R8G8_UNORM;
        break;
    case AV_PIX_FMT_P010:
    case AV_PIX_FMT_P012:
        p->resource_format = sw == AV_PIX_FMT_P010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_P016;
        p->depth = sw == AV_PIX_FMT_P010 ? 10 : 12;
        p->plane_formats[0] = DXGI_FORMAT_R16_UNORM;
        p->plane_formats[1] = DXGI_FORMAT_R16G16_UNORM;
        break;
    default:
        goto error;
    }

    D3D12_RESOURCE_DESC desc;
    ID3D12Resource_GetDesc(mp_d3d12_deint_frame((struct mp_image *)format)->texture, &desc);
    if (desc.Format != p->resource_format || desc.Width > INT_MAX)
        goto error;
    p->width = desc.Width;
    p->height = desc.Height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
                 D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    struct output_pool *pool = av_mallocz(sizeof(*pool));
    if (!pool)
        goto error;
    pool->device = p->device->device;
    ID3D12Device_AddRef(pool->device);
    pool->desc = desc;
    p->pool = av_buffer_pool_init2(sizeof(AVD3D12VAFrame), pool, alloc_frame, free_pool);
    if (!p->pool) {
        free_pool(pool);
        goto error;
    }
    p->pllog = mppl_log_create(p, log);
    p->d3d12 = pl_d3d12_create(p->pllog, pl_d3d12_params(
        .device = p->device->device, .queue = queue));
    if (!p->d3d12)
        goto error;
    p->dispatch = pl_dispatch_create(p->pllog, p->d3d12->gpu);
    if (!p->dispatch)
        goto error;
    if (!force_bwdif)
        p->vpp = mp_d3d12_vpp_create(p, format);
    if (!p->vpp) {
        p->past = p->future = 1;
        MP_VERBOSE(p, "D3D12 deinterlace: GPU BWDIF (native CUSTOM unavailable%s).\n",
                   force_bwdif ? " or explicitly disabled" : "");
    }
    return p;
error:
    mp_d3d12_deint_destroy(&p);
    return NULL;
}

void mp_d3d12_deint_refs(struct mp_d3d12_deint *p, int *past, int *future)
{
    *past = p->past;
    *future = p->future;
}

struct mp_d3d12_deint_stats mp_d3d12_deint_get_stats(struct mp_d3d12_deint *p)
{
    return p->stats;
}

void mp_d3d12_deint_reset(struct mp_d3d12_deint *p)
{
    if (!p)
        return;
    p->field_index = 0;
    mp_d3d12_vpp_reset(p->vpp);
}

struct mapped_frame {
    struct mp_image *image;
    pl_tex planes[2];
    bool borrowed;
};

static bool map_frame(struct mp_d3d12_deint *p, struct mapped_frame *map,
                      struct mp_image *image)
{
    if (!image)
        return true;
    map->image = image;
    AVD3D12VAFrame *frame = mp_d3d12_deint_frame(image);
    for (int n = 0; n < 2; n++) {
        map->planes[n] = pl_d3d12_wrap(p->d3d12->gpu, pl_d3d12_wrap_params(
            .resource = frame->texture, .format = p->plane_formats[n],
            .width = p->width >> n, .height = p->height >> n,
            .array_slice = mp_d3d12_deint_slice(frame), .plane_slice = n));
        if (!map->planes[n])
            return false;
        pl_d3d12_release_ex(p->d3d12->gpu, pl_d3d12_release_params(
            .tex = map->planes[n], .state = D3D12_RESOURCE_STATE_COMMON,
            .wait = n == 0 ? (pl_d3d12_fence) {
                .fence = frame->sync_ctx.fence,
                .value = frame->sync_ctx.fence_value,
            } : (pl_d3d12_fence){0}));
    }
    return true;
}

static bool unmap_frame(struct mp_d3d12_deint *p, struct mapped_frame *map)
{
    if (map->borrowed)
        return true;
    bool ok = true;
    AVD3D12VAFrame *frame = mp_d3d12_deint_frame(map->image);
    int last = map->planes[1] ? 1 : 0;
    for (int n = 0; n < 2; n++) {
        if (!map->planes[n])
            continue;
        uint64_t value = frame->sync_ctx.fence_value + 1;
        bool held = pl_d3d12_hold_ex(p->d3d12->gpu, pl_d3d12_hold_params(
            .tex = map->planes[n], .state = D3D12_RESOURCE_STATE_COMMON,
            .defer_submit = n != last,
            .signal = n == last ? (pl_d3d12_fence) {
                .fence = frame->sync_ctx.fence, .value = value,
            } : (pl_d3d12_fence){0}));
        if (n == last && held)
            frame->sync_ctx.fence_value = value;
        ok &= held;
        pl_tex_destroy(p->d3d12->gpu, &map->planes[n]);
    }
    return ok;
}

static bool render_bwdif(struct mp_d3d12_deint *p,
    const struct mp_d3d12_deint_source *src, struct mp_image *out)
{
    struct mapped_frame maps[4] = {0};
    struct mp_image *images[4] = {src->cur, src->past[0], src->future[0], out};
    bool ok = true;
    for (int i = 0; i < 4; i++) {
        for (int j = 0; images[i] && j < i; j++) {
            if (mp_d3d12_deint_frame(images[i]) == mp_d3d12_deint_frame(images[j])) {
                // Repeated frames can alias a temporal reference. libplacebo
                // permits only one wrapper per resource subresource.
                maps[i] = maps[j];
                maps[i].borrowed = true;
                break;
            }
        }
        if (maps[i].borrowed)
            continue;
        if (!(ok = map_frame(p, &maps[i], images[i])))
            goto done;
    }
    pl_dispatch_reset_frame(p->dispatch);
    for (int n = 0; n < 2; n++) {
        pl_shader sh = pl_dispatch_begin(p->dispatch);
        enum pl_field first = src->top_first ? PL_FIELD_TOP : PL_FIELD_BOTTOM;
        pl_shader_deinterlace(sh, pl_deinterlace_source(
            .cur.top = maps[0].planes[n],
            .prev.top = maps[1].planes[n], .next.top = maps[2].planes[n],
            .first_field = first,
            .field = src->second_field ? pl_field_other(first) : first,
            .component_mask = n ? 3 : 1), pl_deinterlace_params(
                .algo = PL_DEINTERLACE_BWDIF));
        // P010/P012 store their samples in the high bits of 16-bit UNORM.
        // Preserve that layout, including the zero low bits on new lines.
        int bits = p->depth == 8 ? 8 : 16;
        int step = 1 << (bits - p->depth);
        char body[192];
        snprintf(body, sizeof(body),
            "color.xy = clamp(round(color.xy * %.1f), vec2(0.0), vec2(%.1f)) * %.12f;",
            ((1 << bits) - 1.0) / step, (1 << p->depth) - 1.0,
            step / ((1 << bits) - 1.0));
        ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
            .input = PL_SHADER_SIG_COLOR, .output = PL_SHADER_SIG_COLOR,
            .body = body,
        });
        if (ok)
            ok = pl_dispatch_finish(p->dispatch, pl_dispatch_params(
                .shader = &sh, .target = maps[3].planes[n]));
        if (sh)
            pl_dispatch_abort(p->dispatch, &sh);
        if (!ok)
            break;
    }
done:
    for (int i = 0; i < 4; i++)
        ok = unmap_frame(p, &maps[i]) && ok;
    return ok;
}

struct mp_image *mp_d3d12_deint_render(struct mp_d3d12_deint *p,
    const struct mp_d3d12_deint_source *src)
{
    if (p->failed)
        return NULL;
    struct mp_image *out = new_output(p, src->cur);
    if (!out)
        return NULL;
    p->device->lock(p->device->lock_ctx);
    int native = p->vpp ? mp_d3d12_vpp_render(p, src, out) : 0;
    p->field_index++;
    bool ok = native > 0;
    if (ok)
        p->stats.native_fields++;
    if (native == 0) {
        ok = render_bwdif(p, src, out);
        if (ok)
            p->stats.bwdif_fields++;
        if (ok && !p->shader_logged) {
            MP_VERBOSE(p, "D3D12 deinterlace: GPU BWDIF, %d-bit, field-rate, no download.\n",
                       p->depth);
            p->shader_logged = true;
        }
    }
    p->device->unlock(p->device->lock_ctx);
    if (!ok) {
        p->failed = true;
        MP_ERR(p, "D3D12 GPU deinterlacing failed; refusing a CPU/bob fallback.\n");
        mp_image_unrefp(&out);
    }
    return out;
}

void mp_d3d12_deint_destroy(struct mp_d3d12_deint **ptr)
{
    struct mp_d3d12_deint *p = *ptr;
    if (!p)
        return;
    MP_VERBOSE(p, "D3D12 deinterlace totals: native=%"PRIu64" BWDIF=%"PRIu64" fields.\n",
               p->stats.native_fields, p->stats.bwdif_fields);
    mp_d3d12_vpp_destroy(&p->vpp);
    pl_dispatch_destroy(&p->dispatch);
    pl_d3d12_destroy(&p->d3d12);
    pl_log_destroy(&p->pllog);
    av_buffer_pool_uninit(&p->pool);
    av_buffer_unref(&p->hwframes);
    talloc_free(p);
    *ptr = NULL;
}
