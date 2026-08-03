/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "config.h"

#include <windows.h>
#include <dxgi1_6.h>

#include "common/common.h"
#include "options/m_config.h"
#include "osdep/io.h"
#include "osdep/timer.h"
#include "osdep/windows_utils.h"
#include "video/out/gpu/context.h"
#include "video/out/gpu/d3d11_helpers.h"
#include "video/out/placebo/ra_pl.h"
#include "video/out/placebo/utils.h"
#include "video/out/w32_common.h"
#include "video/out/dxgi_present_sync.h"

#include "context.h"

struct d3d12_opts {
    int feature_level;
    int warp;
    int sync_interval;
    char *adapter_name;
    int output_format;
    int color_space;
    int output_mode;
};

#define OPT_BASE_STRUCT struct d3d12_opts
const struct m_sub_options d3d12_conf = {
    .opts = (const struct m_option[]) {
        {"d3d12-adapter",
            OPT_STRING_VALIDATE(adapter_name, mp_dxgi_validate_adapter),
            .flags = UPDATE_VO},
        {"d3d12-warp", OPT_CHOICE(warp,
            {"auto", -1},
            {"no", 0},
            {"yes", 1}),
            .flags = UPDATE_VO},
        {"d3d12-feature-level", OPT_CHOICE(feature_level,
            {"11_0", D3D_FEATURE_LEVEL_11_0},
            {"11_1", D3D_FEATURE_LEVEL_11_1},
            {"12_0", D3D_FEATURE_LEVEL_12_0},
            {"12_1", D3D_FEATURE_LEVEL_12_1},
            {"12_2", D3D_FEATURE_LEVEL_12_2}),
            .flags = UPDATE_VO},
        {"d3d12-sync-interval", OPT_INT(sync_interval), M_RANGE(0, 4),
            .flags = UPDATE_VO},
        {"d3d12-output-format", OPT_CHOICE(output_format,
            {"auto",     DXGI_FORMAT_UNKNOWN},
            {"rgba8",    DXGI_FORMAT_R8G8B8A8_UNORM},
            {"bgra8",    DXGI_FORMAT_B8G8R8A8_UNORM},
            {"rgb10_a2", DXGI_FORMAT_R10G10B10A2_UNORM},
            {"rgba16f",  DXGI_FORMAT_R16G16B16A16_FLOAT}),
            .flags = UPDATE_VO},
        {"d3d12-output-csp", OPT_CHOICE(color_space,
            {"auto",    DXGI_COLOR_SPACE_CUSTOM},
            {"srgb",    DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709},
            {"linear",  DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709},
            {"pq",      DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020},
            {"bt.2020", DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020}),
            .flags = UPDATE_VO},
        {"d3d12-output-mode", OPT_CHOICE(output_mode,
            {"auto", -1},
            {"window", 0},
            {"composition", 1}),
            .flags = UPDATE_VO},
        {0}
    },
    .defaults = &(const struct d3d12_opts) {
        .feature_level = D3D_FEATURE_LEVEL_11_0,
        .warp = -1,
        .sync_interval = 1,
        .output_format = DXGI_FORMAT_UNKNOWN,
        .color_space = DXGI_COLOR_SPACE_CUSTOM,
        .output_mode = -1,
    },
    .size = sizeof(struct d3d12_opts),
};

struct priv {
    struct mp_d3d12_ctx public;
    struct d3d12_opts *opts;
    struct m_config_cache *opts_cache;
    struct mp_dxgi_factory_ctx dxgi_ctx;
    IDXGISwapChain3 *dxgi_swapchain;
    struct ra_tex proxy_tex;
    bool frame_active;

    int64_t perf_freq;
    unsigned last_sync_refresh_count;
    int64_t last_sync_qpc_time;
    int64_t vsync_duration_qpc;
    int64_t last_submit_qpc;
    int64_t last_display_qpc;
    struct mp_dxgi_present_sync present_sync;

    bool windows_output_valid;
    DXGI_OUTPUT_DESC1 windows_output;
    float windows_sdr_white;
};

static const struct ra_swapchain_fns d3d12_swapchain;

struct mp_d3d12_ctx *ra_d3d12_ctx_get(struct ra_ctx *ctx)
{
    if (!ctx || !ctx->swapchain || ctx->swapchain->fns != &d3d12_swapchain)
        return NULL;
    struct priv *p = ctx->priv;
    return &p->public;
}

static int format_depth(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return 8;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return 10;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return 16;
    default:
        return 0;
    }
}

static int color_depth(struct ra_swapchain *sw)
{
    struct priv *p = sw->priv;
    int monitor_depth = 0;
    if (!sw->ctx->opts.composition) {
        DXGI_OUTPUT_DESC1 output;
        if (mp_dxgi_output_desc_from_hwnd(&p->dxgi_ctx,
                                          vo_w32_hwnd(sw->ctx->vo), &output))
            monitor_depth = output.BitsPerColor;
    }

    DXGI_SWAP_CHAIN_DESC1 desc;
    int swapchain_depth = 0;
    if (SUCCEEDED(IDXGISwapChain3_GetDesc1(p->dxgi_swapchain, &desc)))
        swapchain_depth = format_depth(desc.Format);
    if (!monitor_depth)
        return swapchain_depth;
    if (!swapchain_depth)
        return monitor_depth;
    return MPMIN(monitor_depth, swapchain_depth);
}

static const char *windows_hdr_mode(DXGI_COLOR_SPACE_TYPE color_space)
{
    switch (color_space) {
    case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
        return "HDR10/PQ";
    case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
        return "HDR/scRGB";
    default:
        return "SDR";
    }
}

static bool update_windows_output(struct ra_swapchain *sw,
                                  struct pl_color_space *color,
                                  float *sdr_white)
{
    if (sw->ctx->opts.composition)
        return false;

    struct priv *p = sw->priv;
    DXGI_OUTPUT_DESC1 desc = {0};
    HWND window = vo_w32_hwnd(sw->ctx->vo);
    if (!mp_dxgi_output_desc_from_hwnd(&p->dxgi_ctx, window, &desc))
        return false;

    float white = mp_dxgi_sdr_white_level_from_hwnd(&p->dxgi_ctx, window);
    bool changed = !p->windows_output_valid ||
                   memcmp(&p->windows_output, &desc, sizeof(desc)) != 0 ||
                   p->windows_sdr_white != white;
    if (changed) {
        char *name = mp_to_utf8(NULL, desc.DeviceName);
        MP_INFO(sw->ctx, "Windows HDR auto-detect: %s, mode %s, %u-bit, "
                "DXGI color space %d, SDR white %.1f nits, "
                "min/max/full-frame %.4f/%.1f/%.1f nits\n",
                name ? name : "unknown display",
                windows_hdr_mode(desc.ColorSpace), desc.BitsPerColor,
                (int) desc.ColorSpace, white, desc.MinLuminance,
                desc.MaxLuminance, desc.MaxFullFrameLuminance);
        talloc_free(name);
        p->windows_output = desc;
        p->windows_sdr_white = white;
        p->windows_output_valid = true;
    }

    struct pl_color_space detected = mp_dxgi_desc_to_color_space(&desc);
    if (pl_color_transfer_is_hdr(detected.transfer) && white > 0 &&
        detected.hdr.max_luma > 0 && detected.hdr.max_luma < white)
    {
        if (changed) {
            MP_WARN(sw->ctx, "Windows reported HDR peak %.1f nits below its "
                    "%.1f-nit SDR-white setting; using SDR white as the "
                    "minimum automatic HDR target\n",
                    detected.hdr.max_luma, white);
        }
        detected.hdr.max_luma = white;
        if (detected.hdr.max_fall > 0 && detected.hdr.max_fall < white)
            detected.hdr.max_fall = white;
    }

    if (color)
        *color = detected;
    if (sdr_white)
        *sdr_white = white;
    return true;
}

static struct pl_color_space target_csp(struct ra_swapchain *sw)
{
    struct pl_color_space color = {0};
    update_windows_output(sw, &color, NULL);
    return color;
}

static float target_ref_luma(struct ra_swapchain *sw)
{
    float sdr_white = 0;
    update_windows_output(sw, NULL, &sdr_white);
    return sdr_white;
}

static bool start_frame(struct ra_swapchain *sw, struct ra_fbo *out_fbo)
{
    struct priv *p = sw->priv;
    if (!out_fbo)
        return true;
    mp_assert(!p->frame_active);

    struct pl_swapchain_frame frame;
    if (!pl_swapchain_start_frame(p->public.swapchain, &frame))
        return false;
    if (!mppl_wrap_tex(sw->ctx->ra, frame.fbo, &p->proxy_tex)) {
        pl_swapchain_submit_frame(p->public.swapchain);
        return false;
    }
    p->frame_active = true;
    *out_fbo = (struct ra_fbo) {
        .tex = &p->proxy_tex,
        .flip = frame.flipped,
        .color_space = frame.color_space,
    };
    return true;
}

static bool submit_frame(struct ra_swapchain *sw, const struct vo_frame *frame)
{
    struct priv *p = sw->priv;
    if (!p->frame_active)
        return false;
    p->frame_active = false;
    return pl_swapchain_submit_frame(p->public.swapchain);
}

static int64_t qpc_to_ns(struct priv *p, int64_t qpc)
{
    return qpc / p->perf_freq * INT64_C(1000000000) +
           qpc % p->perf_freq * INT64_C(1000000000) / p->perf_freq;
}

static int64_t qpc_ns_now(struct priv *p)
{
    LARGE_INTEGER count;
    QueryPerformanceCounter(&count);
    return qpc_to_ns(p, count.QuadPart);
}

static void reset_vsync_statistics(struct priv *p)
{
    p->last_sync_refresh_count = 0;
    p->last_sync_qpc_time = 0;
    p->vsync_duration_qpc = 0;
    p->last_submit_qpc = 0;
    p->last_display_qpc = 0;
    mp_dxgi_present_sync_reset(&p->present_sync);
}

static void swap_buffers(struct ra_swapchain *sw)
{
    struct priv *p = sw->priv;
    LARGE_INTEGER count;
    QueryPerformanceCounter(&count);
    p->last_submit_qpc = count.QuadPart;
    pl_swapchain_swap_buffers(p->public.swapchain);
}

static void get_vsync(struct ra_swapchain *sw, struct vo_vsync_info *info)
{
    struct priv *p = sw->priv;
    m_config_cache_update(p->opts_cache);
    if (p->present_sync.sync_interval != p->opts->sync_interval)
        mp_dxgi_present_sync_init(&p->present_sync, p->opts->sync_interval);
    if (p->opts->sync_interval != 1)
        return;

    UINT submit_count;
    if (FAILED(IDXGISwapChain3_GetLastPresentCount(p->dxgi_swapchain,
                                                   &submit_count)))
        return;
    DXGI_FRAME_STATISTICS stats;
    HRESULT hr = IDXGISwapChain3_GetFrameStatistics(p->dxgi_swapchain, &stats);
    if (hr == DXGI_ERROR_FRAME_STATISTICS_DISJOINT) {
        // The counters and QPC timestamp are no longer on one timeline.
        // Discard this sample instead of feeding a wrapped estimate into the
        // display-sync clock.
        reset_vsync_statistics(p);
        return;
    }
    if (FAILED(hr))
        return;

    int skipped = mp_dxgi_present_sync_update(&p->present_sync, submit_count,
                                              stats.PresentCount,
                                              stats.PresentRefreshCount);
    if (skipped < 0) {
        reset_vsync_statistics(p);
        return;
    }
    info->skipped_vsyncs = skipped;
    if (skipped > 0) {
        MP_VERBOSE(sw->ctx, "D3D12 present feedback: confirmed %d skipped "
                   "vsync(s)\n", skipped);
    }

    uint64_t refreshes = 0;
    if (stats.SyncRefreshCount && p->last_sync_refresh_count) {
        if (stats.SyncRefreshCount < p->last_sync_refresh_count) {
            // DXGI may reset the counters during a mode/output change
            // without returning FRAME_STATISTICS_DISJOINT.
            reset_vsync_statistics(p);
            return;
        }
        refreshes = (uint64_t)stats.SyncRefreshCount -
                    (uint64_t)p->last_sync_refresh_count;
    }
    p->last_sync_refresh_count = stats.SyncRefreshCount;

    int64_t elapsed = 0;
    if (stats.SyncQPCTime.QuadPart && p->last_sync_qpc_time) {
        if (stats.SyncQPCTime.QuadPart < p->last_sync_qpc_time) {
            reset_vsync_statistics(p);
            return;
        }
        elapsed = stats.SyncQPCTime.QuadPart - p->last_sync_qpc_time;
    }
    p->last_sync_qpc_time = stats.SyncQPCTime.QuadPart;
    if (refreshes && elapsed) {
        int64_t sample_duration = elapsed / (int64_t)refreshes;
        if (!p->vsync_duration_qpc) {
            p->vsync_duration_qpc = sample_duration;
        } else {
            // Frame statistics occasionally report a partial/jittered QPC
            // interval even though the refresh counter advanced normally.
            // Reject large outliers and gently follow valid measurements so
            // the predicted queue deadline cannot jump by whole refreshes.
            int64_t lower = p->vsync_duration_qpc * 99 / 100;
            int64_t upper = p->vsync_duration_qpc * 101 / 100;
            if (sample_duration >= lower && sample_duration <= upper) {
                p->vsync_duration_qpc =
                    (p->vsync_duration_qpc * 7 + sample_duration) / 8;
            }
        }
    }
    if (p->vsync_duration_qpc)
        info->vsync_duration = qpc_to_ns(p, p->vsync_duration_qpc);

    int64_t queued = INT64_MIN;
    int64_t display_qpc = 0;
    if (p->vsync_duration_qpc && stats.PresentCount &&
        stats.PresentRefreshCount && stats.SyncRefreshCount &&
        stats.SyncQPCTime.QuadPart)
    {
        if (stats.SyncRefreshCount < stats.PresentRefreshCount)
            return;
        int64_t sync_present = (int64_t)stats.PresentCount +
            (int64_t)stats.SyncRefreshCount -
            (int64_t)stats.PresentRefreshCount;
        queued = (int64_t)submit_count - sync_present;
        // A flip-model queue is small; reject stale or wrapped DXGI samples.
        if (queued < -64 || queued > 64)
            return;
        display_qpc = stats.SyncQPCTime.QuadPart +
                      queued * p->vsync_duration_qpc;
        if (display_qpc > 0) {
            if (p->last_display_qpc) {
                display_qpc = p->last_display_qpc +
                              p->vsync_duration_qpc;
                // A confirmed display gap shifts the whole presentation
                // sequence back, so the sequential deadline must absorb the
                // skipped refreshes or the next predictions stay one vsync
                // too early.
                if (skipped > 0)
                    display_qpc += skipped * p->vsync_duration_qpc;
            }
            // If the submission itself happened after the predicted refresh,
            // the frame can no longer land on that refresh. Advance by the
            // smallest whole number of refreshes instead of discarding the
            // continuous DXGI timestamp and falling back to mp_time_ns().
            if (display_qpc < p->last_submit_qpc) {
                int64_t late = p->last_submit_qpc - display_qpc;
                int64_t advance = late / p->vsync_duration_qpc + 1;
                display_qpc += advance * p->vsync_duration_qpc;
            }
            if (display_qpc >= p->last_submit_qpc) {
                p->last_display_qpc = display_qpc;
                info->last_queue_display_time = mp_time_ns() +
                    qpc_to_ns(p, display_qpc) - qpc_ns_now(p);
            }
        }
    }
}

static const struct ra_swapchain_fns d3d12_swapchain = {
    .color_depth = color_depth,
    .target_csp = target_csp,
    .target_ref_luma = target_ref_luma,
    .start_frame = start_frame,
    .submit_frame = submit_frame,
    .swap_buffers = swap_buffers,
    .get_vsync = get_vsync,
};

static bool resize(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv;
    int width = ctx->vo->dwidth;
    int height = ctx->vo->dheight;
    bool ok = pl_swapchain_resize(p->public.swapchain, &width, &height);
    ctx->vo->dwidth = width;
    ctx->vo->dheight = height;
    return ok;
}

static bool reconfig(struct ra_ctx *ctx)
{
    if (ctx->opts.composition)
        vo_w32_composition_size(ctx->vo);
    else
        vo_w32_config(ctx->vo);
    return resize(ctx);
}

static int control(struct ra_ctx *ctx, int *events, int request, void *arg)
{
    int ret = ctx->opts.composition
            ? VO_TRUE
            : vo_w32_control(ctx->vo, events, request, arg);
    if (*events & VO_EVENT_RESIZE) {
        if (!resize(ctx))
            return VO_ERROR;
    }
    return ret;
}

static void update_render_opts(struct ra_ctx *ctx)
{
    if (!ctx->opts.composition)
        vo_w32_set_transparency(ctx->vo, ctx->opts.want_alpha);
}

static void uninit(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv;
    if (!p)
        return;

    if (ctx->opts.composition)
        vo_w32_swapchain(ctx->vo, NULL);

    SAFE_RELEASE(p->dxgi_swapchain);
    if (p->public.swapchain)
        pl_swapchain_destroy(&p->public.swapchain);
    if (!ctx->opts.composition)
        vo_w32_uninit(ctx->vo);
    if (ctx->ra) {
        ctx->ra->fns->destroy(ctx->ra);
        ctx->ra = NULL;
    }
    if (p->public.d3d12)
        pl_d3d12_destroy(&p->public.d3d12);
    if (p->public.pllog)
        pl_log_destroy(&p->public.pllog);
    mp_dxgi_factory_uninit(&p->dxgi_ctx);
}

static void set_output_precision(struct ra_ctx *ctx,
                                 struct pl_d3d12_swapchain_params *params)
{
    struct priv *p = ctx->priv;
    switch ((DXGI_FORMAT) p->opts->output_format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        params->color_bits = 8;
        params->alpha_bits = 8;
        break;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        params->color_bits = 10;
        params->alpha_bits = 2;
        break;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        params->color_bits = 16;
        params->alpha_bits = 16;
        break;
    default:
        params->alpha_bits = ctx->opts.want_alpha ? 8 : 0;
        break;
    }
}

static bool init(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv = talloc_zero(ctx, struct priv);
    p->opts_cache = m_config_cache_alloc(ctx, ctx->global, &d3d12_conf);
    p->opts = p->opts_cache->opts;
    mp_dxgi_present_sync_init(&p->present_sync, p->opts->sync_interval);

    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    p->perf_freq = frequency.QuadPart;

    p->public.pllog = mppl_log_create(ctx, ctx->log);
    if (!p->public.pllog)
        goto error;
    mppl_log_set_probing(p->public.pllog, ctx->opts.probing);

    IDXGIAdapter1 *adapter = NULL;
    if (p->opts->adapter_name && p->opts->adapter_name[0]) {
        adapter = mp_get_dxgi_adapter(ctx->log,
                                      bstr0(p->opts->adapter_name), NULL);
        if (!adapter)
            goto error;
    }

    p->public.d3d12 = pl_d3d12_create(p->public.pllog, pl_d3d12_params(
        .adapter = adapter,
        .allow_software = p->opts->warp != 0,
        .force_software = p->opts->warp == 1,
        .debug = ctx->opts.debug,
        .min_feature_level = p->opts->feature_level,
        .max_frame_latency = MPMAX(ctx->vo->opts->swapchain_depth, 1)));
    SAFE_RELEASE(adapter);
    if (!p->public.d3d12)
        goto error;
    mppl_log_set_probing(p->public.pllog, false);

    ctx->ra = ra_create_pl(p->public.d3d12->gpu, ctx->log);
    if (!ctx->ra)
        goto error;

    ctx->opts.composition = p->opts->output_mode == 1;
    if (ctx->opts.composition) {
        if (!vo_w32_composition_size(ctx->vo))
            goto error;
    } else {
        if (!vo_w32_init(ctx->vo))
            goto error;
        if (ctx->opts.want_alpha)
            vo_w32_set_transparency(ctx->vo, true);
    }

    int latency = MPMAX(ctx->vo->opts->swapchain_depth, 1);
    struct pl_d3d12_swapchain_params params = *pl_d3d12_swapchain_params(
        .width = MPMAX(ctx->vo->dwidth, 1),
        .height = MPMAX(ctx->vo->dheight, 1),
        .window = ctx->opts.composition ? NULL : vo_w32_hwnd(ctx->vo),
        .buffer_count = latency + 1,
        .max_frame_latency = latency,
        .sync_interval = p->opts->sync_interval,
        // DXGI VRR requires a tearing-enabled swapchain. Keep it unavailable
        // for synchronized/display-resample presentation and expose it only
        // through the explicit sync-interval=0 opt-in.
        .allow_tearing = p->opts->sync_interval == 0,
        .format = p->opts->output_format,
        .color_space = p->opts->color_space);
    set_output_precision(ctx, &params);
    p->public.swapchain = pl_d3d12_create_swapchain(p->public.d3d12, &params);
    if (!p->public.swapchain)
        goto error;

    p->dxgi_swapchain = pl_d3d12_swapchain_unwrap(p->public.swapchain);
    if (!p->dxgi_swapchain)
        goto error;
    if (ctx->opts.composition)
        vo_w32_swapchain(ctx->vo, p->dxgi_swapchain);

    struct ra_swapchain *sw = ctx->swapchain =
        talloc_zero(ctx, struct ra_swapchain);
    sw->ctx = ctx;
    sw->priv = p;
    sw->fns = &d3d12_swapchain;

    // Seed an automatic swapchain with the current Windows display mode now,
    // rather than briefly creating an SDR surface until the first video frame.
    // target_csp() keeps supplying fresh values afterwards, so moving the
    // window or changing the Windows HDR setting updates the same auto path.
    if (!ctx->opts.composition &&
        (p->opts->output_format == DXGI_FORMAT_UNKNOWN ||
         p->opts->color_space == DXGI_COLOR_SPACE_CUSTOM))
    {
        struct pl_color_space color;
        if (update_windows_output(sw, &color, NULL) &&
            color.transfer != PL_COLOR_TRC_UNKNOWN)
            pl_swapchain_colorspace_hint(p->public.swapchain, &color);
    }
    return true;

error:
    uninit(ctx);
    return false;
}

const struct ra_ctx_fns ra_ctx_d3d12 = {
    .type = "d3d12",
    .name = "d3d12",
    .description = "Direct3D 12",
    .explicit_only = true,
    .reconfig = reconfig,
    .control = control,
    .update_render_opts = update_render_opts,
    .init = init,
    .uninit = uninit,
};
