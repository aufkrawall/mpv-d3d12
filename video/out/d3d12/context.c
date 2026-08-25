/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "config.h"

#include <math.h>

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
#include "video/out/dxgi_vsync.h"
#include "video/out/perfprofiling.h"

#include "context.h"

struct d3d12_opts {
    int feature_level;
    int warp;
    int sync_interval;
    char *adapter_name;
    int output_format;
    int color_space;
    int output_mode;
    bool dxil;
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
        {"d3d12-dxil", OPT_BOOL(dxil), .flags = UPDATE_VO},
        {0}
    },
    .defaults = &(const struct d3d12_opts) {
        .feature_level = D3D_FEATURE_LEVEL_11_0,
        .warp = -1,
        .sync_interval = 1,
        .output_format = DXGI_FORMAT_UNKNOWN,
        .color_space = DXGI_COLOR_SPACE_CUSTOM,
        .output_mode = -1,
        .dxil = false,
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
    struct mp_dxgi_vsync vsync;
    int64_t last_submit_qpc;
    int64_t last_vsync_relock_time;
    int64_t last_deadline_fallback_log;
    int vsync_relocks;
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

// Auto mode (`--d3d12-output-format=auto`): follow the desktop bit depth,
// mirroring the D3D11 auto path. When Windows actually runs the desktop at
// >8 bpc (e.g. "10 bpc" selected in the driver control panel), request a
// 10-bit swapchain so DWM keeps the full depth and dithering targets 10
// bits; otherwise leave the precision unset and let libplacebo pick its
// SDR default. Transparency (alpha) and composition mode always stay 8-bit.
static int auto_output_color_bits(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv;
    if (ctx->opts.want_alpha || ctx->opts.composition)
        return 0;

    DXGI_OUTPUT_DESC1 output;
    if (!mp_dxgi_output_desc_from_hwnd(&p->dxgi_ctx,
                                       vo_w32_hwnd(ctx->vo), &output))
        return 0;

    if (output.BitsPerColor > 8) {
        MP_INFO(ctx, "D3D12 output: desktop is %u-bit, auto-selecting a "
                "10-bit swapchain\n", output.BitsPerColor);
        return 10;
    }
    MP_VERBOSE(ctx, "D3D12 output: desktop is %u-bit, keeping the default "
               "swapchain precision\n", output.BitsPerColor);
    return 0;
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
        // Windows only has a meaningful SDR white level in an advanced color
        // mode; on an SDR desktop there is no system reference white to
        // follow (see mp_dxgi_sdr_white_level_from_hwnd).
        char white_str[32];
        if (white > 0) {
            snprintf(white_str, sizeof(white_str), "%.1f nits", white);
        } else {
            snprintf(white_str, sizeof(white_str), "n/a (SDR desktop)");
        }
        MP_INFO(sw->ctx, "Windows HDR auto-detect: %s, mode %s, %u-bit, "
                "DXGI color space %d, SDR white %s, "
                "min/max/full-frame %.4f/%.1f/%.1f nits\n",
                name ? name : "unknown display",
                windows_hdr_mode(desc.ColorSpace), desc.BitsPerColor,
                (int) desc.ColorSpace, white_str, desc.MinLuminance,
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
    p->last_submit_qpc = 0;
    p->last_vsync_relock_time = 0;
    p->vsync_relocks = 0;
    mp_dxgi_vsync_reset(&p->vsync);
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

// Record a DXGI presentation snapshot for --perfprofiling (no-op when the
// profiler is inactive). est == -1 marks a reset branch.
static void profiling_dxgi_sample(struct ra_swapchain *sw, struct priv *p,
                                  int skipped, int est, UINT submit_count,
                                  const DXGI_FRAME_STATISTICS *stats)
{
    struct vo *vo = sw->ctx->vo;
    if (!perfprofiling_get(vo))
        return;
    struct pp_dxgi_sample s = {
        .now = mp_time_ns(),
        .perf_freq = p->perf_freq,
        .sync_qpc_time = stats ? stats->SyncQPCTime.QuadPart : 0,
        .submit_qpc = p->last_submit_qpc,
        .sync_refresh_count = stats ? stats->SyncRefreshCount : 0,
        .present_refresh_count = stats ? stats->PresentRefreshCount : 0,
        .present_count = stats ? stats->PresentCount : 0,
        .submit_count = submit_count,
        .measured_duration_qpc = p->vsync.duration_qpc,
        .nominal_duration_qpc = p->vsync.nominal_duration_qpc,
        .skipped = skipped,
        .est = est,
        .vsync_relocks = p->vsync_relocks,
        .vsync_armed = mp_dxgi_present_sync_armed(&p->present_sync),
    };
    perfprofiling_dxgi(vo, &s);
}

static void get_vsync(struct ra_swapchain *sw, struct vo_vsync_info *info)
{
    struct priv *p = sw->priv;
    m_config_cache_update(p->opts_cache);
    if (p->present_sync.sync_interval != p->opts->sync_interval)
        mp_dxgi_present_sync_init(&p->present_sync, p->opts->sync_interval);
    if (p->opts->sync_interval != 1)
        return;

    // Keep the estimator's alias sanity check in sync with the system
    // reported refresh rate. A deliberate --display-fps-override only delays
    // an aliased-looking seed by a few re-measure windows; the measured
    // sample stream always wins over the nominal.
    double fps = vo_get_display_fps(sw->ctx->vo);
    mp_dxgi_vsync_set_nominal(&p->vsync,
        fps > 0 ? (int64_t) ((double) p->perf_freq / fps) : 0);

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
        profiling_dxgi_sample(sw, p, 0, -1, submit_count, NULL);
        return;
    }
    if (FAILED(hr))
        return;

    int skipped = mp_dxgi_present_sync_update(&p->present_sync, submit_count,
                                              stats.PresentCount,
                                              stats.PresentRefreshCount);
    if (skipped < 0) {
        reset_vsync_statistics(p);
        profiling_dxgi_sample(sw, p, 0, -1, submit_count, &stats);
        return;
    }
    // Only claim a confirmed "no skip" once the detector has an armed
    // baseline; while it is arming (startup, after resets), let mpv's
    // generic vsync-skip detection handle gaps.
    info->skipped_vsyncs = mp_dxgi_present_sync_armed(&p->present_sync) ?
                           skipped : -1;
    info->skipped_vsyncs_confirmed = info->skipped_vsyncs >= 0;
    if (skipped > 0) {
        MP_VERBOSE(sw->ctx, "D3D12 present feedback: confirmed %d skipped "
                   "vsync(s)\n", skipped);
    }

    int est = mp_dxgi_vsync_update(&p->vsync, stats.SyncRefreshCount,
                                   stats.SyncQPCTime.QuadPart);
    if (est < 0) {
        reset_vsync_statistics(p);
        profiling_dxgi_sample(sw, p, 0, -1, submit_count, &stats);
        return;
    }
    if (est == 2) {
        // Repeated re-measurements mean the fixed-rate assumptions do not
        // hold: the display is in variable refresh mode (G-Sync/FreeSync)
        // or its vsync clock is otherwise unstable.
        int64_t now = mp_time_ns();
        if (p->last_vsync_relock_time &&
            now - p->last_vsync_relock_time < MP_TIME_S_TO_NS(3))
            p->vsync_relocks++;
        else
            p->vsync_relocks = 1;
        p->last_vsync_relock_time = now;
        if (p->vsync_relocks >= 3) {
            MP_WARN(sw->ctx, "D3D12 display sync: vsync clock is unstable "
                    "(variable refresh rate?); fixed-rate display sync is "
                    "unreliable. Disable G-Sync/FreeSync/VRR for this "
                    "application, or use --d3d12-sync-interval=0\n");
            perfprofiling_event(sw->ctx->vo, PP_EVENT_VRR_WARN,
                                "vsync clock unstable (variable refresh "
                                "rate?); fixed-rate display sync unreliable");
            p->vsync_relocks = 0;
        }
    }
    if (est == 2 && p->vsync.duration_qpc) {
        double measured = (double) p->perf_freq / p->vsync.duration_qpc;
        double nominal = p->vsync.nominal_duration_qpc ?
            (double) p->perf_freq / p->vsync.nominal_duration_qpc : 0;
        if (nominal > 0 && fabs(measured - nominal) / nominal > 0.05) {
            MP_WARN(sw->ctx, "D3D12 display sync: measured %.3f Hz differs "
                    "from the reported %.3f Hz; trusting the measured "
                    "rate\n", measured, nominal);
        } else if (nominal > 0) {
            // Log every (re)lock deterministically at info: the acceptance
            // harness needs the measured rate even when it matches the
            // reported one (previously this only appeared after a relock,
            // making the check depend on incidental timing).
            MP_INFO(sw->ctx, "D3D12 display sync: measured %.3f Hz "
                    "(reported %.3f Hz)\n", measured, nominal);
        } else {
            MP_INFO(sw->ctx, "D3D12 display sync: measured %.3f Hz "
                    "(reported rate not known yet)\n", measured);
        }
    }
    profiling_dxgi_sample(sw, p, skipped, est, submit_count, &stats);
    if (p->vsync.duration_qpc)
        info->vsync_duration = qpc_to_ns(p, p->vsync.duration_qpc);

    // Re-anchor the display deadline to the fresh DXGI snapshot on every
    // call (like the proven D3D11 path) instead of integrating a synthetic
    // timeline. Confirmed delays are already reflected in the queue depth
    // (PresentRefreshCount lagging SyncRefreshCount), so the deadline cannot
    // drift away from the real presentation sequence.
    if (p->vsync.duration_qpc && stats.PresentCount &&
        stats.PresentRefreshCount && stats.SyncRefreshCount &&
        stats.SyncQPCTime.QuadPart)
    {
        if (stats.SyncRefreshCount < stats.PresentRefreshCount)
            return;
        int64_t sync_present = (int64_t)stats.PresentCount +
            (int64_t)stats.SyncRefreshCount -
            (int64_t)stats.PresentRefreshCount;
        int64_t queued = (int64_t)submit_count - sync_present;
        // A flip-model queue is small; reject stale or wrapped DXGI samples.
        if (queued < -64 || queued > 64) {
            // GetLastPresentCount can be stuck (constant value) on some
            // driver/swapchain states. Without a sane submit count the
            // deadline would silently degrade to mpv's wall-clock fallback,
            // which breaks the display-sync estimator. Use the configured
            // frame latency as the queue depth instead: the deadline stays
            // anchored to the fresh SyncQPCTime (the real display grid)
            // with only a constant phase offset.
            //
            // This fallback is safe because:
            // 1. The configured swapchain_depth is the nominal latency
            // 2. The SyncQPCTime is still fresh and accurate
            // 3. The phase offset is constant and doesn't affect jitter
            if (p->last_deadline_fallback_log == INT64_MIN ||
                mp_time_ns() - p->last_deadline_fallback_log >=
                    MP_TIME_S_TO_NS(1))
            {
                p->last_deadline_fallback_log = mp_time_ns();
                MP_VERBOSE(sw->ctx, "D3D12 display sync: GetLastPresentCount "
                           "unreliable (%" PRIu32 " vs %" PRIu32 " presented); "
                           "using latency %d as queue depth\n",
                           submit_count, stats.PresentCount,
                           (int) MPMAX(sw->ctx->vo->opts->swapchain_depth, 1));
            }
            queued = MPMAX(sw->ctx->vo->opts->swapchain_depth, 1);
        }
        int64_t display_qpc = stats.SyncQPCTime.QuadPart +
                              queued * p->vsync.duration_qpc;
        // If the submission itself happened after the predicted refresh, the
        // frame can no longer land on that refresh. Advance by the smallest
        // whole number of refreshes instead of discarding the continuous
        // DXGI timestamp and falling back to mp_time_ns().
        if (display_qpc < p->last_submit_qpc) {
            int64_t late = p->last_submit_qpc - display_qpc;
            int64_t advance = late / p->vsync.duration_qpc + 1;
            display_qpc += advance * p->vsync.duration_qpc;
        }
        if (display_qpc >= p->last_submit_qpc) {
            info->last_queue_display_time = mp_time_ns() +
                qpc_to_ns(p, display_qpc) - qpc_ns_now(p);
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
                                 struct pl_d3d12_swapchain_params *params,
                                 int auto_color_bits)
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
        params->color_bits = auto_color_bits;
        break;
    }
}

static bool init(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv = talloc_zero(ctx, struct priv);
    p->opts_cache = m_config_cache_alloc(ctx, ctx->global, &d3d12_conf);
    p->opts = p->opts_cache->opts;
    mp_dxgi_present_sync_init(&p->present_sync, p->opts->sync_interval);
    mp_dxgi_vsync_init(&p->vsync, 0);
    p->last_deadline_fallback_log = INT64_MIN;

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
        .use_dxil = p->opts->dxil,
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
    set_output_precision(ctx, &params, auto_output_color_bits(ctx));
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
