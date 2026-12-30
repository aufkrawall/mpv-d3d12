/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "config.h"

#include <inttypes.h>
#include <math.h>
#include <stdlib.h>

#include <windows.h>
#include <dxgi1_6.h>

#include "common/common.h"
#include "common/msg_control.h"
#include "input/input.h"
#include "options/m_config.h"
#include "osdep/io.h"
#include "osdep/timer.h"
#include "osdep/windows_utils.h"
#include "video/out/gpu/context.h"
#include "video/out/gpu/d3d11_helpers.h"
#include "video/out/placebo/ra_pl.h"
#include "video/out/placebo/utils.h"
#include "video/out/w32_common.h"
#include "video/out/win32/edid.h"
#include "video/out/dxgi_present_sync.h"
#include "video/out/dxgi_vsync.h"
#include "video/out/late_frames.h"
#include "video/out/perfprofiling.h"

#include "context.h"
#include "test_swapchain.h"
#include "vblank.h"
#include "vrr.h"
#include "vrr_events.h"
#include "vrr_report.h"

enum {
    TEST_VRR_NO,        // states no range
    TEST_VRR_RANGE,     // states the range of its fixed modes only
    TEST_VRR_IGNORED,   // states a VRR range, but keeps its fixed rate
    TEST_VRR_YES,
};

struct d3d12_opts {
    int feature_level;
    int warp;
    int sync_interval;
    int vrr_mode;
    bool vrr_focus_only;
    double vrr_min_rate;
    int pause_refresh;
    bool vrr_report;
    char *adapter_name;
    int output_format;
    int color_space;
    int output_mode;
    bool dxil;
    double test_display;
    int test_display_vrr;
    double test_display_dynamic;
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
        {"d3d12-vrr", OPT_CHOICE(vrr_mode,
            {"no", VRR_MODE_NO},
            {"yes", VRR_MODE_YES},
            {"auto", VRR_MODE_AUTO})},
        {"d3d12-vrr-focus-only", OPT_BOOL(vrr_focus_only)},
        {"d3d12-vrr-min-rate", OPT_DOUBLE(vrr_min_rate), M_RANGE(0, 1000)},
        {"d3d12-vrr-pause-refresh", OPT_CHOICE(pause_refresh,
            {"no", PAUSE_REFRESH_NO},
            {"yes", PAUSE_REFRESH_YES},
            {"auto", PAUSE_REFRESH_AUTO})},
        {"d3d12-vrr-report", OPT_BOOL(vrr_report), .flags = UPDATE_VO},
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
        {"d3d12-test-display", OPT_DOUBLE(test_display), M_RANGE(0, 1000),
            .flags = UPDATE_VO},
        {"d3d12-test-display-vrr", OPT_CHOICE(test_display_vrr,
            {"no", TEST_VRR_NO},
            {"range", TEST_VRR_RANGE},
            {"ignored", TEST_VRR_IGNORED},
            {"yes", TEST_VRR_YES}),
            .flags = UPDATE_VO},
        {"d3d12-test-display-dynamic", OPT_DOUBLE(test_display_dynamic),
            M_RANGE(0, 1000), .flags = UPDATE_VO},
        {0}
    },
    .defaults = &(const struct d3d12_opts) {
        .feature_level = D3D_FEATURE_LEVEL_11_0,
        .warp = -1,
        .sync_interval = 1,
        .vrr_mode = VRR_MODE_NO,
        .vrr_focus_only = true,
        .vrr_min_rate = 0,
        .pause_refresh = PAUSE_REFRESH_AUTO,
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
    bool frame_started;
    bool resize_pending;
    int64_t last_resize_failure_log;
    double test_display; // simulated refresh rate, 0 if the display is real

    int64_t perf_freq;
    struct mp_dxgi_vsync vsync;
    struct mp_dxgi_deadline fixed_deadline;
    uint64_t submit_serial;
    int64_t last_submit_qpc;
    int64_t submit_qpc[DXGI_MAX_SWAP_CHAIN_BUFFERS]; // by submit_serial
    int64_t last_vsync_relock_time;
    int64_t last_deadline_fallback_log;
    int vsync_relocks;
    struct mp_dxgi_present_sync present_sync;
    // Refreshes skipped on purpose, see skip_vsyncs()
    int planned_skips;          // before the next present
    int reported_skips;         // before the last one, for get_vsync()
    bool present_sync_rearming; // present_sync was reset because of those
    bool timing_discontinuity;  // emit timing_discontinuity on next get_vsync()
    bool redraw_timing_dirty;   // out-of-band redraw ran without get_vsync()
    bool timing_occluded;
    int64_t occlusion_rearm_until;

    // Variable refresh rate state. All of it is touched from the VO thread
    // only (swap_buffers / get_vsync / control).
    struct {
        bool capable;            // swapchain has DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING
        bool warned_incappable;  // one-shot warn for a vrr mode without capability
        // One-shot auto-refusal note, per monitor identity: bit (id-1) for
        // known ids, the bool for unknown identity. A->B->A does not re-warn.
        uint16_t warned_no_range_mask;
        bool warned_no_range_unknown;
        bool active;             // tearing presents + declared target rate
        bool confirmed;          // (auto) display verified to follow the presents
        struct mp_d3d12_vrr_evidence evidence; // what the refresh clock says
        int64_t evidence_time;   // mp_time_ns() of the last complete window
        struct mp_d3d12_vblank *vblank; // measures the refreshes while active
        int64_t last_refresh_log; // mp_time_ns() of the last refresh rate trace
        uint32_t log_refresh_count, log_present_count; // DXGI counters at that time
        int evidence_retries;    // since the last confirmation
        bool reporting;          // --d3d12-vrr-report, the rest is only for this:
        struct mp_d3d12_vrr_report *report;
        struct mp_log_buffer *report_log; // latest messages
        struct mp_d3d12_vrr_events *events;
        char last_event[120];
        bool reported_ok, reported_refusal;
        struct vrr_sample {
            int64_t time;
            UINT submits;
            DXGI_FRAME_STATISTICS stats;
        } samples[512];          // of the last presents
        uint64_t num_samples;
        // (auto) failed signatures, per monitor (see vrr.h): an A->B->A
        // oscillation must not grant a fresh attempt on every visit.
        struct mp_d3d12_vrr_blocked_set blocked_set;
        unsigned monitor_id;     // monitor the window is on (0 = unknown)
        unsigned engage_monitor_id; // monitor captured at engage time
        bool last_focus;         // last queried window focus state
        struct mp_d3d12_vrr_sync_state sync; // debounced display-sync state
        double target;           // declared presentation rate while active
        double display_rate;     // nominal refresh rate captured at engage time
        double real_display_rate; // physical rate, tracked in control()
        int fixed_divisor;       // synchronized logical grid after auto refusal
        double fixed_rate;       // rate exposed by the synchronized fallback
        bool fixed_settling;     // Present(1) is waiting for physical mode lock
        bool fixed_hold;         // focus-loss settling bridge; clear once settled
        bool fixed_dynamic;      // fixed_rate is from mp_d3d12_dynamic_rate()
        double dynamic_hz;       // see struct voctrl_vrr_range
        double dynamic_max_hz;
        int64_t fixed_settle_start;  // mp_time_ns() when settling started
        int64_t fixed_nominal_since; // physical nominal-rate lock start
        int64_t fixed_last_submit_qpc; // logical fallback feedback timeline
        struct mp_d3d12_vrr_rate_filter rate; // per-video-frame median rate
        int64_t engage_time;     // mp_time_ns(), plus time spent being late
        int64_t last_present;    // mp_time_ns() of the last paced present
        uint32_t confirm_samples;// DXGI samples with new presents since engage
        uint32_t last_submit;    // GetLastPresentCount at the previous sample
        bool have_last_submit;
        int64_t last_block_log;  // mp_time_ns() of the last not-engaging trace
        struct mp_d3d12_vrr_pacer pacer; // declared-grid present pacing
        int64_t last_slot_qpc;   // slot the last present was paced to
        int64_t last_slot_index; // its index on the declared grid
        bool last_slot_valid;    // last_slot_qpc is the previous present's slot
        bool timing_jump;        // grid re-anchored; report discontinuity once
        int64_t last_reported_slot_index; // grid index of the last reported sample
        bool have_reported_slot;
        HANDLE timer;            // persistent hi-res timer for present pacing
        bool timer_failed;       // no hi-res timer; fall back to mp_sleep_ns
        struct mp_d3d12_vrr_spin spin; // adaptive busy-wait tail of that wait
        struct mp_d3d12_vrr_scanout scanout; // which presents may tear
        int64_t synced_count;    // presents since last_pace_log which may not
        int64_t backlog_wait;    // time waited for the GPU since then, QPC ticks
        bool paused_off;         // the last disengage was the pause suspension
        int64_t last_pace_log;   // mp_time_ns() of the last pacing-error trace
        int64_t pace_err_sum;    // |present - slot| since then, QPC ticks
        int64_t pace_err_max;
        int64_t pace_err_count;
        int64_t last_skip_log;   // mp_time_ns() of the last unfilled-slot log
        int skip_events;         // unfilled-slot reports since that log
        int skip_slots;          // slots they add up to
    } vrr;

    // Last answer to VOCTRL_GET_PAUSED_REFRESH, logged on change only.
    bool pause_refresh;
    bool pause_refresh_logged;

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

#define TEST_DISPLAY_MIN_HZ 48.0

static bool get_output_desc(struct ra_ctx *ctx, DXGI_OUTPUT_DESC1 *desc)
{
    struct priv *p = ctx->priv;
    if (p->test_display) {
        *desc = (DXGI_OUTPUT_DESC1) {
            .DeviceName = L"simulated display",
            .AttachedToDesktop = TRUE,
            .BitsPerColor = 8,
            .ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
            .RedPrimary = {0.64, 0.33},
            .GreenPrimary = {0.30, 0.60},
            .BluePrimary = {0.15, 0.06},
            .WhitePoint = {0.3127, 0.3290},
            .MinLuminance = 0.5,
            .MaxLuminance = 270,
            .MaxFullFrameLuminance = 270,
        };
        return true;
    }
    return mp_dxgi_output_desc_from_hwnd(&p->dxgi_ctx, vo_w32_hwnd(ctx->vo), desc);
}

// The window is real even if the display is simulated.
static int window_control(struct ra_ctx *ctx, int *events, int request, void *arg)
{
    struct priv *p = ctx->priv;
    int ret = vo_w32_control(ctx->vo, events, request, arg);
    if (!p->test_display)
        return ret;
    switch (request) {
    case VOCTRL_GET_DISPLAY_FPS:
        *(double *)arg = p->opts->test_display_dynamic > 0
            ? p->opts->test_display_dynamic : p->test_display;
        return VO_TRUE;
    case VOCTRL_GET_DISPLAY_VRR_RANGE: {
        struct voctrl_vrr_range *range = arg;
        *range = (struct voctrl_vrr_range) { .monitor_id = 1 };
        if (p->opts->test_display_vrr != TEST_VRR_NO) {
            range->max_hz = p->test_display;
            range->min_hz = MPMIN(TEST_DISPLAY_MIN_HZ, p->test_display);
            range->source = p->opts->test_display_vrr == TEST_VRR_RANGE
                ? MP_EDID_VRR_SOURCE_RANGE_LIMITS
                : MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC;
        }
        if (p->opts->test_display_dynamic > 0) {
            range->dynamic_hz = p->opts->test_display_dynamic;
            range->dynamic_max_hz = p->test_display;
        }
        return VO_TRUE;
    }
    }
    return ret;
}

static int color_depth(struct ra_swapchain *sw)
{
    struct priv *p = sw->priv;
    int monitor_depth = 0;
    if (!sw->ctx->opts.composition) {
        DXGI_OUTPUT_DESC1 output;
        if (get_output_desc(sw->ctx, &output))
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
    if (ctx->opts.want_alpha || ctx->opts.composition)
        return 0;

    DXGI_OUTPUT_DESC1 output;
    if (!get_output_desc(ctx, &output))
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
    if (!get_output_desc(sw->ctx, &desc))
        return false;

    float white = p->test_display ? 0 : mp_dxgi_sdr_white_level_from_hwnd(
        &p->dxgi_ctx, vo_w32_hwnd(sw->ctx->vo));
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

static bool resize(struct ra_ctx *ctx);
static void reset_vsync_statistics(struct priv *p);
static void reset_after_resize(struct ra_swapchain *sw);

static bool start_frame(struct ra_swapchain *sw, struct ra_fbo *out_fbo)
{
    struct priv *p = sw->priv;
    if (p->frame_started) {
        // The previous started frame never reached swap_buffers() (e.g.
        // pl_swapchain_start_frame or submit_frame failed); reset stale timing
        // so the next swap re-anchors cleanly instead of diffing across a gap.
        reset_vsync_statistics(p);
        p->timing_discontinuity = true;
        p->vrr.have_reported_slot = false;
        p->vrr.fixed_last_submit_qpc = 0;
    }
    p->frame_started = false;
    // A failed ResizeBuffers call leaves the old HWND backbuffer intact. Do
    // not hand that stale target to the renderer (DXGI would otherwise scale
    // it to the fullscreen client area); retry at the next frame boundary,
    // where no swapchain image is active.
    if (p->resize_pending) {
        if (!resize(sw->ctx)) {
            p->timing_discontinuity = true;
            return false;
        }
    }
    if (!out_fbo) {
        p->frame_started = true;
        return true;
    }
    mp_assert(!p->frame_active);

    struct pl_swapchain_frame frame;
    if (!pl_swapchain_start_frame(p->public.swapchain, &frame))
        return false;
    if (!mppl_wrap_tex(sw->ctx->ra, frame.fbo, &p->proxy_tex)) {
        pl_swapchain_submit_frame(p->public.swapchain);
        return false;
    }
    p->frame_active = true;
    p->frame_started = true;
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
    if (!p->frame_active) {
        p->frame_started = false;
        return false;
    }
    p->frame_active = false;
    bool ok = pl_swapchain_submit_frame(p->public.swapchain);
    if (!ok)
        p->frame_started = false;
    return ok;
}

static int64_t qpc_to_ns(struct priv *p, int64_t qpc)
{
    return qpc / p->perf_freq * INT64_C(1000000000) +
           qpc % p->perf_freq * INT64_C(1000000000) / p->perf_freq;
}

static int64_t ns_to_qpc(struct priv *p, int64_t ns)
{
    return ns / INT64_C(1000000000) * p->perf_freq +
           ns % INT64_C(1000000000) * p->perf_freq / INT64_C(1000000000);
}

static int64_t qpc_now(struct priv *p)
{
    LARGE_INTEGER count;
    QueryPerformanceCounter(&count);
    return count.QuadPart;
}

static int64_t qpc_ns_now(struct priv *p)
{
    return qpc_to_ns(p, qpc_now(p));
}

static void reset_vsync_statistics(struct priv *p)
{
    p->last_submit_qpc = 0;
    p->last_vsync_relock_time = 0;
    p->vsync_relocks = 0;
    p->planned_skips = 0;
    p->reported_skips = 0;
    p->present_sync_rearming = false;
    mp_dxgi_vsync_reset(&p->vsync);
    mp_dxgi_deadline_reset(&p->fixed_deadline);
    mp_dxgi_present_sync_reset(&p->present_sync);
    mp_d3d12_vrr_evidence_break(&p->vrr.evidence);
}

// Measure the refreshes of the display that the window is on.
static void vrr_measure_refreshes(struct ra_ctx *ctx, bool enable)
{
    struct priv *p = ctx->priv;
    IDXGIOutput *output = NULL;
    // A simulated display only exists in the frame statistics.
    if (enable && !p->test_display) {
        if (!p->vrr.vblank)
            p->vrr.vblank = mp_d3d12_vblank_create();
        HRESULT hr = IDXGISwapChain3_GetContainingOutput(p->dxgi_swapchain, &output);
        if (FAILED(hr) || !p->vrr.vblank) {
            MP_WARN(ctx, "D3D12 VRR: can't measure the refreshes of the display "
                    "(%s), using the frame statistics\n", mp_HRESULT_to_str(hr));
        }
    }
    mp_d3d12_vblank_set_output(p->vrr.vblank, output);
    SAFE_RELEASE(output);
}

// The presents change, so whatever the display did before means nothing anymore.
static void vrr_reset_evidence(struct priv *p)
{
    p->vrr.evidence = (struct mp_d3d12_vrr_evidence){0};
    p->vrr.evidence_time = mp_time_ns();
}

// --- Variable refresh rate (VRR) presentation ------------------------------
//
// A tearing-enabled swapchain presenting with sync interval 0 makes a VRR
// display follow mpv's presents instead of the other way round. The missing
// piece is pacing: display-sync fills every vsync slot with (repeated) frames,
// which under VRR just saturates the panel at its maximum rate. While VRR is
// engaged we therefore *declare* the target rate as the display rate (via
// VOCTRL_GET_DISPLAY_FPS), so the scheduler places m whole vsync slots per
// video frame, each slot presents the (cached) frame once, and the display
// refreshes at exactly m x video_rate - driver-LFC style frame doubling,
// without blending (interpolation is suppressed while engaged).
//
// This is verified by measuring the real refresh stream. Auto mode reverts to
// synchronized presentation if the display keeps refreshing at its fixed rate
// (e.g. VRR disabled for mpv in the driver profile), because it would show genuine
// tearing. See struct mp_d3d12_vrr_evidence.

// Defined with the pacer below; disengaging reports whatever pacing error has
// accumulated so far, so a short engagement still leaves a measurement.
static void vrr_pace_flush(struct ra_ctx *ctx, struct priv *p);

static int fixed_grid_interval(struct priv *p)
{
    return !p->vrr.active && p->vrr.fixed_divisor > 1
        ? p->vrr.fixed_divisor : p->opts->sync_interval;
}

// While engaged, vrr_present_mode() chooses the interval of every present.
static void vrr_switch_present_mode(struct ra_ctx *ctx, bool tearing)
{
    struct priv *p = ctx->priv;
    p->vrr.scanout = (struct mp_d3d12_vrr_scanout){0};
    pl_d3d12_swapchain_set_sync_interval(p->public.swapchain,
                                         tearing ? 0 : p->opts->sync_interval);
}

static void vrr_report_rate(struct ra_swapchain *sw)
{
    // update_display_fps() re-queries VOCTRL_GET_DISPLAY_FPS on this event;
    // control() returns the declared target or synchronized fallback grid, so
    // the scheduler switches immediately (no estimator wait). The old A/V
    // phase belongs to the old presentation timeline and must not cause an
    // immediate drop/repeat correction on the first frame after this switch.
    vo_event(sw->ctx->vo, VO_EVENT_WIN_STATE | VO_EVENT_TIMING_RESET);
}

// Reads whether Windows varies the refresh rate. Cheap, see VOCTRL_GET_DISPLAY_VRR_RANGE.
static void update_dynamic_info(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv;
    struct voctrl_vrr_range range = {0};
    int events = 0;
    if (ctx->opts.composition ||
        window_control(ctx, &events, VOCTRL_GET_DISPLAY_VRR_RANGE, &range) < 1)
        range = (struct voctrl_vrr_range){0};
    p->vrr.dynamic_hz = range.dynamic_hz;
    p->vrr.dynamic_max_hz = range.dynamic_max_hz;
    if (range.dynamic_max_hz > 0)
        p->vrr.real_display_rate = range.dynamic_max_hz;
}

// Presents don't wait for the refreshes that Windows reports if it varies the refresh
// rate, so pace them. Uses the same path as the synchronized fallback of managed VRR,
// whose reasons to start and end don't apply here. See struct mp_d3d12_dynamic_input.
// Returns whether the exposed rate has changed.
static bool set_dynamic_rate(struct ra_swapchain *sw)
{
    struct ra_ctx *ctx = sw->ctx;
    struct priv *p = ctx->priv;
    double rate = mp_d3d12_dynamic_rate(&(struct mp_d3d12_dynamic_input) {
        .reported_hz = p->vrr.dynamic_hz,
        .max_hz = p->vrr.dynamic_max_hz,
        .fps_override = ctx->vo->opts->display_fps_override,
        .sync_interval = p->opts->sync_interval,
        .vrr_active = p->vrr.active,
        .display_synced = p->vrr.sync.synced,
    });
    if (rate <= 0 ? !p->vrr.fixed_dynamic
                  : p->vrr.fixed_dynamic && rate == p->vrr.fixed_rate)
        return false;

    p->vrr.fixed_dynamic = rate > 0;
    p->vrr.fixed_rate = MPMAX(rate, 0);
    p->vrr.fixed_divisor = 0;
    p->vrr.fixed_settling = false;
    p->vrr.fixed_hold = false;
    p->vrr.fixed_settle_start = 0;
    p->vrr.fixed_nominal_since = 0;
    p->vrr.fixed_last_submit_qpc = 0;
    p->vrr.pacer = (struct mp_d3d12_vrr_pacer){0};
    reset_vsync_statistics(p);
    p->timing_discontinuity = true;
    if (rate > 0) {
        MP_VERBOSE(ctx, "D3D12 display sync: Windows varies the refresh rate up to "
                   "%.3f Hz, pacing presents at %.3f Hz\n", p->vrr.dynamic_max_hz, rate);
    } else {
        MP_VERBOSE(ctx, "D3D12 display sync: not pacing for a dynamic refresh rate "
                   "anymore\n");
    }
    return true;
}

static void update_dynamic_rate(struct ra_swapchain *sw)
{
    if (!set_dynamic_rate(sw))
        return;
    vo_discard_timing_info(sw->ctx->vo);
    vrr_report_rate(sw);
}

static void vrr_prepare_fixed_fallback(struct priv *p, double target,
                                       double measured_rate)
{
    if (p->vrr.dynamic_max_hz > 0)
        return; // set_dynamic_rate() is the fallback
    int divisor = p->opts->sync_interval == 1
        ? mp_d3d12_vrr_fixed_divisor(target, p->vrr.display_rate) : 1;
    // Prefer the settled crystal rate when available so a whole-vblank divisor
    // stays phase-matched to physical vblanks instead of drifting on nominal
    // rounding error. When divisor == 1, return to the native physical grid
    // (fixed_rate = 0) rather than pacing Present(1) off-grid with judder.
    double grid_base = (isfinite(measured_rate) && measured_rate > 0)
        ? measured_rate : p->vrr.display_rate;
    p->vrr.target = target;
    p->vrr.fixed_divisor = divisor > 1 ? divisor : 0;
    p->vrr.fixed_rate = (p->opts->sync_interval == 1 && divisor > 1 &&
                         isfinite(grid_base) && grid_base > 0)
        ? grid_base / divisor : 0;
    p->vrr.fixed_settling = false;
    p->vrr.fixed_hold = false;
    p->vrr.fixed_settle_start = 0;
    p->vrr.fixed_nominal_since = 0;
    p->vrr.fixed_last_submit_qpc = 0;
    p->vrr.pacer = (struct mp_d3d12_vrr_pacer){0};
}

static void vrr_prepare_settling_fallback(struct priv *p, double target,
                                          bool hold)
{
    if (p->vrr.dynamic_max_hz > 0)
        return; // the display does not return to a fixed rate
    p->vrr.target = target;
    p->vrr.fixed_divisor = 0;
    p->vrr.fixed_rate = p->opts->sync_interval == 1 && target > 0 ? target : 0;
    p->vrr.fixed_settling = p->vrr.fixed_rate > 0;
    p->vrr.fixed_hold = p->vrr.fixed_rate > 0 && hold;
    p->vrr.fixed_settle_start = p->vrr.fixed_settling ? mp_time_ns() : 0;
    p->vrr.fixed_nominal_since = 0;
    p->vrr.fixed_last_submit_qpc = 0;
    p->vrr.pacer = (struct mp_d3d12_vrr_pacer){0};
}

static void vrr_clear_fixed_fallback(struct ra_swapchain *sw,
                                     const char *reason)
{
    struct priv *p = sw->ctx->priv;
    if (p->vrr.fixed_rate <= 0 || p->vrr.fixed_dynamic)
        return;

    p->vrr.fixed_divisor = 0;
    p->vrr.fixed_rate = 0;
    p->vrr.fixed_settling = false;
    p->vrr.fixed_hold = false;
    p->vrr.fixed_settle_start = 0;
    p->vrr.fixed_nominal_since = 0;
    p->vrr.fixed_last_submit_qpc = 0;
    p->vrr.pacer = (struct mp_d3d12_vrr_pacer){0};
    reset_vsync_statistics(p);
    p->timing_discontinuity = true;
    vo_discard_timing_info(sw->ctx->vo);
    MP_VERBOSE(sw->ctx, "D3D12 VRR: leaving synchronized logical-grid "
               "fallback (%s)\n", reason);
    vrr_report_rate(sw);
}

static void vrr_retarget_fixed_fallback(struct ra_swapchain *sw,
                                        double target)
{
    struct priv *p = sw->ctx->priv;
    if (target <= 0 || p->vrr.fixed_dynamic)
        return;
    if (fabs(target - p->vrr.target) < 0.001)
        return;

    int old_divisor = p->vrr.fixed_divisor;
    double old_rate = p->vrr.fixed_rate;
    bool was_settling = p->vrr.fixed_settling;
    bool hold = p->vrr.fixed_hold;
    if (was_settling)
        vrr_prepare_settling_fallback(p, target, hold);
    else
        vrr_prepare_fixed_fallback(p, target, 0);
    if (old_divisor == p->vrr.fixed_divisor &&
        fabs(old_rate - p->vrr.fixed_rate) < 0.001)
        return;

    reset_vsync_statistics(p);
    p->timing_discontinuity = true;
    vo_discard_timing_info(sw->ctx->vo);
    if (p->vrr.fixed_settling) {
        MP_INFO(sw->ctx, "D3D12 VRR: synchronized transition retargeted to "
                "%.3f Hz while the physical display settles\n",
                p->vrr.fixed_rate);
    } else if (p->vrr.fixed_divisor > 1) {
        MP_INFO(sw->ctx, "D3D12 VRR: synchronized fallback retargeted to "
                "%.3f Hz (every %dth physical vblank)\n", p->vrr.fixed_rate,
                p->vrr.fixed_divisor);
    } else {
        MP_INFO(sw->ctx, "D3D12 VRR: synchronized fallback retargeted to "
                "the physical display grid\n");
    }
    vrr_report_rate(sw);
}

static void vrr_engage(struct ra_swapchain *sw, double target)
{
    struct ra_ctx *ctx = sw->ctx;
    struct priv *p = ctx->priv;
    p->vrr.fixed_divisor = 0;
    p->vrr.fixed_rate = 0;
    p->vrr.fixed_settling = false;
    p->vrr.fixed_hold = false;
    p->vrr.fixed_settle_start = 0;
    p->vrr.fixed_nominal_since = 0;
    p->vrr.fixed_last_submit_qpc = 0;
    p->vrr.fixed_dynamic = false;
    p->vrr.active = true;
    p->vrr.confirmed = false;
    p->vrr.target = target;
    // The physical rate, not vo_get_display_fps(): from the next present on,
    // the core's reported rate is the target we are about to declare.
    p->vrr.display_rate = p->vrr.real_display_rate > 0
                        ? p->vrr.real_display_rate
                        : vo_get_display_fps(ctx->vo);
    p->vrr.engage_monitor_id = p->vrr.monitor_id;
    p->vrr.engage_time = mp_time_ns();
    p->vrr.confirm_samples = 0;
    vrr_reset_evidence(p);
    p->vrr.have_last_submit = false;
    p->vrr.pacer = (struct mp_d3d12_vrr_pacer){0};
    p->vrr.scanout = (struct mp_d3d12_vrr_scanout){0};
    p->vrr.last_slot_valid = false;
    p->vrr.have_reported_slot = false;
    p->vrr.timing_jump = false;
    p->vrr.skip_events = p->vrr.skip_slots = 0;
    p->vrr.spin.margin = ns_to_qpc(p, MP_D3D12_VRR_SPIN_MIN_NS);
    p->vrr.pace_err_sum = p->vrr.pace_err_max = p->vrr.pace_err_count = 0;
    p->vrr.synced_count = p->vrr.backlog_wait = 0;
    p->vrr.last_pace_log = mp_time_ns();
    p->vrr.last_refresh_log = 0;
    vrr_switch_present_mode(ctx, true);
    vrr_measure_refreshes(ctx, true);
    vo_set_vrr_active(ctx->vo, true);
    reset_vsync_statistics(p);
    // Pause/resume is a routine transition the user drives many times per
    // session (and once per frame step); it does not deserve the full report.
    int level = p->vrr.paused_off ? MSGL_V : MSGL_INFO;
    p->vrr.paused_off = false;
    MP_MSG(ctx, level, "D3D12 VRR: engaged, declaring %.3f Hz presentation "
           "rate (display reported %.3f Hz, sync interval 0 + ALLOW_TEARING, "
           "monitor %u)\n",
           target, p->vrr.display_rate, p->vrr.monitor_id);
    perfprofiling_event(ctx->vo, PP_EVENT_VRR_ENGAGE,
                        "target %.3f Hz, display reported %.3f Hz",
                        target, p->vrr.display_rate);
    vrr_report_rate(sw);
}

static void vrr_disengage_at(struct ra_swapchain *sw, int level,
                             const char *reason)
{
    struct ra_ctx *ctx = sw->ctx;
    struct priv *p = ctx->priv;
    if (!p->vrr.active)
        return;
    p->vrr.active = false;
    p->vrr.confirmed = false;
    vrr_reset_evidence(p);
    p->vrr.pacer = (struct mp_d3d12_vrr_pacer){0};
    p->vrr.scanout = (struct mp_d3d12_vrr_scanout){0};
    p->vrr.last_slot_valid = false;
    p->vrr.have_reported_slot = false;
    p->vrr.timing_jump = false;
    vrr_pace_flush(ctx, p);
    vrr_switch_present_mode(ctx, false);
    vrr_measure_refreshes(ctx, false);
    vo_set_vrr_active(ctx->vo, false);
    reset_vsync_statistics(p);
    MP_MSG(ctx, level, "D3D12 VRR: disengaged (%s), back to sync interval %d "
           "(monitor %u)\n",
           reason, p->opts->sync_interval, p->vrr.monitor_id);
    perfprofiling_event(ctx->vo, PP_EVENT_VRR_DISENGAGE, "%s", reason);
    set_dynamic_rate(sw);
    vrr_report_rate(sw);
}

static void vrr_disengage(struct ra_swapchain *sw, const char *reason)
{
    vrr_disengage_at(sw, MSGL_INFO, reason);
}

// ResizeBuffers drains the GPU queue and interrupts the presentation timeline
// in every mode (fixed-rate, synchronized fallback, and managed VRR). Keep
// managed VRR engaged on a same-display resize (and preserve an already
// confirmed lock so interactive dragging does not restart the 3 s confirmation
// window), reset stale DXGI/pacer state, and report a timing discontinuity on
// the next get_vsync() instead of calling vo_discard_timing_info() (which
// clears expecting_vsync and triggers an out-of-turn redraw during playback).
static void reset_after_resize(struct ra_swapchain *sw)
{
    if (!sw)
        return;
    struct ra_ctx *ctx = sw->ctx;
    struct priv *p = ctx->priv;

    reset_vsync_statistics(p);
    p->timing_discontinuity = true;
    p->redraw_timing_dirty = false;

    if (p->vrr.active) {
        vrr_pace_flush(ctx, p);
        if (!p->vrr.confirmed) {
            p->vrr.engage_time = mp_time_ns();
            p->vrr.confirm_samples = 0;
        }
        p->vrr.have_last_submit = false;
        p->vrr.pacer = (struct mp_d3d12_vrr_pacer){0};
        p->vrr.scanout = (struct mp_d3d12_vrr_scanout){0};
        p->vrr.last_slot_valid = false;
        p->vrr.have_reported_slot = false;
        p->vrr.timing_jump = true;
        p->vrr.skip_events = p->vrr.skip_slots = 0;
        MP_VERBOSE(ctx, "D3D12 VRR: presentation timeline reset after window "
                   "resize; keeping managed VRR engaged\n");
    } else if (p->vrr.fixed_rate > 0) {
        p->vrr.pacer = (struct mp_d3d12_vrr_pacer){0};
        p->vrr.fixed_last_submit_qpc = 0;
        p->vrr.fixed_nominal_since = 0;
        if (p->vrr.fixed_settling)
            p->vrr.fixed_settle_start = mp_time_ns();
        MP_VERBOSE(ctx, "D3D12 display sync: synchronized fallback timeline "
                   "reset after window resize\n");
    } else {
        MP_VERBOSE(ctx, "D3D12 display sync: presentation timeline reset after "
                   "window resize\n");
    }
}

// Per-present state machine. Runs on the VO thread before the present so the
// new mode applies to the frame being submitted. Focus and frame-generation
// state are queried through the VO driver directly: going through
// vo_control() would deadlock on our own dispatch queue (we are on the VO
// thread); the driver re-queues any window events it receives, so none are
// lost.
static void update_vrr_state(struct ra_swapchain *sw)
{
    struct ra_ctx *ctx = sw->ctx;
    struct priv *p = ctx->priv;
    struct vo *vo = ctx->vo;
    struct d3d12_opts *opts = p->opts;
    m_config_cache_update(p->opts_cache);
    update_dynamic_info(ctx);

    // Is the core placing frames on a vsync grid at all? Debounced: the
    // signal is per frame but the question is about the sync *mode*, and a
    // seek legitimately produces a frame or two that are not display-synced.
    bool display_synced =
        mp_d3d12_vrr_sync_update(&p->vrr.sync, vo_get_display_synced(vo));

    if (opts->vrr_mode == VRR_MODE_NO) {
        vrr_disengage(sw, "--d3d12-vrr=no");
        vrr_clear_fixed_fallback(sw, "--d3d12-vrr=no");
        // An explicit off/on cycle is a user-requested retry boundary.
        mp_d3d12_vrr_blocked_clear(&p->vrr.blocked_set);
        return;
    }

    bool focused = true;
    // Only ask when focus can change the decision: this runs on every
    // present, and VOCTRL_GET_FOCUSED reaches the windowing backend.
    // The VO driver re-queues any window events this produces, and runs on
    // this thread, so a direct call is safe (vo_control() would deadlock on
    // our own dispatch queue).
    if (opts->vrr_focus_only &&
        vo->driver->control(vo, VOCTRL_GET_FOCUSED, &focused) < 1)
        focused = true;
    p->vrr.last_focus = focused;
    // The panel's own variable-refresh range, read from its EDID and cached
    // per monitor by the windowing backend (one atomic load here, no round
    // trip). Zeroed when unknown, which is the "guess the floor" case. The
    // snapshot carries the range's EDID source and the monitor identity, so
    // per-monitor state (the retry block, the one-shot refusal note) never
    // pairs fields from two different monitors.
    struct voctrl_vrr_range vrr_range = {0};
    if (vo->driver->control(vo, VOCTRL_GET_DISPLAY_VRR_RANGE, &vrr_range) < 1)
        vrr_range = (struct voctrl_vrr_range){0};
    p->vrr.monitor_id = vrr_range.monitor_id;
    struct voctrl_frame_gen_status fg;
    bool frame_gen = vo->driver->control(vo, VOCTRL_GET_FRAME_GEN_STATUS,
                                         &fg) >= 1 && fg.configured;

    if (!display_synced) {
        // Frame timing is only meaningful to managed VRR while the display-
        // sync scheduler consumes it. Do not retain a stale cadence across a
        // runtime --video-sync switch.
        p->vrr.rate = (struct mp_d3d12_vrr_rate_filter){0};
    }

    // Sample each real video frame once. Repeated presents share frame_id;
    // counting them made a nominal "frames" EMA converge five times faster
    // on 24 fps/120 Hz content and walk through dozens of transient targets
    // at a VFR cadence transition.
    uint64_t frame_id = 0;
    double dur = 0;
    vo_get_current_frame_timing(vo, &frame_id, &dur);
    double video_rate = display_synced
        ? mp_d3d12_vrr_rate_update(&p->vrr.rate, frame_id, dur) : 0;

    struct mp_d3d12_vrr_input in = {
        .mode = opts->vrr_mode,
        .focus_only = opts->vrr_focus_only,
        .min_rate = opts->vrr_min_rate,
        .capable = p->vrr.capable,
        .focused = focused,
        .frame_gen = frame_gen,
        .video_rate = video_rate,
        .display_rate = p->vrr.active ? p->vrr.display_rate
            : (p->vrr.fixed_rate > 0 || p->vrr.dynamic_max_hz > 0) &&
              p->vrr.real_display_rate > 0
                ? p->vrr.real_display_rate : vo_get_display_fps(vo),
        .fps_override = vo->opts->display_fps_override > 0,
        .display_synced = display_synced,
        .vrr_floor = vrr_range.min_hz,
        .vrr_source = vrr_range.source,
        .paused = vo_get_paused(vo),
        .minimized = vo->opts->window_minimized,
    };

    if (p->vrr.active) {
        // The panel's own refresh rate is frozen at engage time: while
        // engaged the core's reported rate is our declared target, so it
        // cannot be re-read from there. control() keeps tracking the real
        // one, and moving to another display (or a mode change) invalidates
        // both the eligibility decision and the multiple the target is built
        // from. A different monitor identity invalidates everything too: the
        // new panel was never verified, so engagement must not carry over
        // between same-rate monitors. Start over from a clean slate rather
        // than patching it up.
        if (mp_d3d12_vrr_display_changed(p->vrr.display_rate,
                                         p->vrr.real_display_rate,
                                         p->vrr.engage_monitor_id,
                                         vrr_range.monitor_id))
        {
            vrr_disengage(sw, p->vrr.engage_monitor_id != vrr_range.monitor_id
                          ? "display monitor changed"
                          : "display refresh rate changed");
            return;
        }
        double target = mp_d3d12_vrr_target(&in);
        if (target <= 0) {
            // Pause is the one routine reason: it is expected, reversible on
            // the next frame, and the user triggers it constantly.
            if (in.paused) {
                p->vrr.paused_off = true;
                vrr_disengage_at(sw, MSGL_V, "playback paused");
                return;
            }
            if (in.minimized) {
                vrr_disengage_at(sw, MSGL_V, "window minimized");
                return;
            }
            if (opts->vrr_focus_only && !in.focused) {
                // Hold the old managed rate briefly while Present(1) takes the
                // panel out of VRR so the scheduler does not jump ahead during
                // the transition. Once the physical refresh rate settles (or
                // the settle timeout expires), vrr_finish_fixed_settle()
                // clears the bridge and returns unfocused playback to the
                // physical display grid with regular interpolation.
                vrr_prepare_settling_fallback(p, p->vrr.target, true);
                vrr_disengage(sw, "window is not focused");
                return;
            }
            vrr_disengage(sw, frame_gen ? "frame generation active"
                          : in.fps_override ? "--display-fps-override is set"
                          : !in.display_synced ? "display sync is off"
                                            : "no longer eligible");
            return;
        }
        // Content rate changes re-declare the target; the estimator handles
        // the rate change like any other display mode switch.
        if (fabs(target - p->vrr.target) / p->vrr.target > 0.02) {
            bool was_confirmed = p->vrr.confirmed;
            p->vrr.target = target;
            p->vrr.confirmed = false;
            // An unconfirmed VFR stream may retarget repeatedly. Preserve the
            // original attempt's progress so those changes cannot postpone
            // the three-second safety fallback forever. A display that was
            // already confirmed gets a fresh window for its new cadence.
            if (was_confirmed) {
                p->vrr.engage_time = mp_time_ns();
                p->vrr.confirm_samples = 0;
                vrr_reset_evidence(p);
            }
            p->vrr.have_last_submit = false;
            p->vrr.pacer = (struct mp_d3d12_vrr_pacer){0};
            p->vrr.last_slot_valid = false;
            reset_vsync_statistics(p);
            vo_discard_timing_info(vo);
            MP_INFO(ctx, "D3D12 VRR: retargeting to %.3f Hz for %.3f fps "
                    "content\n", target, in.video_rate);
            perfprofiling_event(vo, PP_EVENT_VRR_ENGAGE, "retarget %.3f Hz",
                                target);
            vrr_report_rate(sw);
        }
        return;
    }

    if (!p->vrr.capable) {
        vrr_clear_fixed_fallback(sw, "swapchain is not tearing capable");
        if (!p->vrr.warned_incappable) {
            p->vrr.warned_incappable = true;
            MP_WARN(ctx, "D3D12 VRR: --d3d12-vrr=%s ignored, the swapchain "
                    "was created without ALLOW_TEARING support; recreate the "
                    "video output to enable it\n",
                    opts->vrr_mode == VRR_MODE_AUTO ? "auto" : "yes");
        }
        return;
    }

    // After a failed auto engagement, changing videos or a VFR cadence must
    // not retry tearing on a display which already ignored us. Blocks are
    // per monitor (see vrr.h), so moving to another monitor permits a fresh
    // attempt there while the failed monitor stays blocked.
    if (opts->vrr_mode != VRR_MODE_AUTO) {
        // `yes` is the explicitly unverified mode. Previous auto refusals
        // must not keep it blocked after a runtime option switch.
        mp_d3d12_vrr_blocked_clear(&p->vrr.blocked_set);
        vrr_clear_fixed_fallback(sw, "switch to forced VRR mode");
    }
    // Retain an active focus-loss settling bridge only while focus is the sole
    // disqualifier; once vrr_finish_fixed_settle() clears it (or pausing,
    // minimizing, frame-gen, fps-override, or leaving display-sync triggers),
    // unfocused playback stays on the physical display grid.
    bool keep_focus_hold = p->vrr.fixed_hold && opts->vrr_focus_only &&
                           !focused && !in.paused && !in.minimized &&
                           !in.frame_gen && !in.fps_override &&
                           in.display_synced;
    if (mp_d3d12_vrr_retry_blocked(&p->vrr.blocked_set, vrr_range.monitor_id,
                                   in.display_rate, focused)) {
        // VFR and playlist cadence changes must not re-enter tearing on
        // a display which already ignored us. Retarget only the safe
        // synchronized logical grid, or clear it if managed VRR is no longer
        // eligible (while preserving the monitor's retry block).
        double target = mp_d3d12_vrr_target(&in);
        if (target > 0) {
            vrr_retarget_fixed_fallback(sw, target);
        } else if (p->vrr.fixed_rate > 0 && !keep_focus_hold) {
            vrr_clear_fixed_fallback(sw, "managed VRR is no longer eligible");
        }
        return;
    }
    // Not blocked on this signature: a valid rate/focus change on this monitor
    // is the fresh-attempt permit, so drop its old entry (other monitors'
    // blocks survive - an A->B->A oscillation must not re-open A). Invalid
    // rates must not erase an existing block.
    if (mp_d3d12_vrr_retry_clear_allowed(in.display_rate))
        mp_d3d12_vrr_blocked_transition(&p->vrr.blocked_set, vrr_range.monitor_id,
                                        in.display_rate, focused);
    // Drop a stale synchronized fallback unless a focus transition
    // deliberately retains it.
    if (p->vrr.fixed_rate > 0 && !keep_focus_hold)
        vrr_clear_fixed_fallback(sw, "VRR retry inputs changed");

    double target = mp_d3d12_vrr_target(&in);
    if (target > 0) {
        vrr_engage(sw, target);
        return;
    }

    // auto refuses to tear-present unless the display states an adaptive-sync
    // range (see mp_d3d12_vrr_target): the base block's range-limits
    // descriptor states only the mode range, which fixed-refresh panels carry
    // too, and a DisplayID 2.0 Adaptive-Sync block is detected but unparsed.
    // Say it once per monitor identity: otherwise the refusal is invisible
    // and looks like a driver or cable problem, and an A->B->A oscillation
    // must not re-warn on every visit.
    if (opts->vrr_mode == VRR_MODE_AUTO &&
        (in.vrr_source != MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC ||
         !(in.vrr_floor > 0)))
    {
        uint16_t bit = vrr_range.monitor_id >= 1 &&
                       vrr_range.monitor_id <= MP_D3D12_VRR_MAX_MONITORS
                     ? (uint16_t) (1u << (vrr_range.monitor_id - 1)) : 0;
        bool seen = bit ? (p->vrr.warned_no_range_mask & bit) != 0
                        : p->vrr.warned_no_range_unknown;
        if (!seen) {
            if (bit)
                p->vrr.warned_no_range_mask |= bit;
            else
                p->vrr.warned_no_range_unknown = true;
            const char *reason =
                in.vrr_source == MP_EDID_VRR_SOURCE_DISPLAYID
                    ? "the monitor states its adaptive-sync range only in a "
                      "DisplayID 2.0 block, which mpv does not parse"
                    : in.vrr_source == MP_EDID_VRR_SOURCE_RANGE_LIMITS
                        ? "the monitor's EDID states only a mode range "
                          "(base-block range limits), not an adaptive-sync "
                          "range"
                        : "the monitor states no variable-refresh range "
                          "in its EDID";
            MP_INFO(ctx, "D3D12 VRR: auto not engaging, %s (monitor %u, range "
                   "%.1f-%.1f Hz); --d3d12-vrr=yes forces managed VRR\n",
                   reason, vrr_range.monitor_id, vrr_range.min_hz,
                   vrr_range.max_hz);
        }
    }

    // A focus transition deliberately retains the logical grid until focus
    // returns. Any other gate makes that stale grid inappropriate.
    if (p->vrr.fixed_rate > 0 && !keep_focus_hold)
        vrr_clear_fixed_fallback(sw, "managed VRR is no longer eligible");

    // Rate-limited trace of the gate that currently blocks engagement, so a
    // field log can answer "why is VRR not engaging?".
    int64_t now = mp_time_ns();
    if (now - p->vrr.last_block_log >= MP_TIME_S_TO_NS(1)) {
        p->vrr.last_block_log = now;
        MP_VERBOSE(ctx, "D3D12 VRR: not engaging (mode=%s capable=%d "
                "focused=%d paused=%d minimized=%d frame_gen=%d fps_override=%d "
                "display_synced=%d video_rate=%.3f display_rate=%.3f "
                "vrr_range=%.1f-%.1f source=%s monitor=%u frame_dur=%.3f ms)\n",
                opts->vrr_mode == VRR_MODE_AUTO ? "auto" : "yes",
                p->vrr.capable, focused, in.paused, in.minimized, frame_gen,
                in.fps_override,
                in.display_synced, in.video_rate, in.display_rate,
                vrr_range.min_hz, vrr_range.max_hz,
                mp_edid_vrr_source_name(vrr_range.source),
                vrr_range.monitor_id, dur * 1e3);
    }
}

// Take a new measurement of the refreshes into account. `stats` are the current frame
// statistics.
static void vrr_update_evidence(struct ra_swapchain *sw,
                                const DXGI_FRAME_STATISTICS *stats, int64_t now)
{
    struct ra_ctx *ctx = sw->ctx;
    struct priv *p = ctx->priv;
    struct mp_d3d12_vrr_evidence *ev = &p->vrr.evidence;
    if (!mp_d3d12_vblank_running(p->vrr.vblank)) {
        if (mp_d3d12_vrr_evidence_update(ev, stats->SyncRefreshCount,
                                         stats->SyncQPCTime.QuadPart, p->perf_freq,
                                         p->vrr.active ? p->vrr.target : 0,
                                         p->vrr.active ? p->vrr.display_rate
                                                       : p->vrr.real_display_rate))
            p->vrr.evidence_time = now;
        return;
    }

    double rate = mp_d3d12_vblank_poll(p->vrr.vblank);
    if (rate <= 0)
        return;
    if (p->vrr.dynamic_max_hz > 0) {
        mp_d3d12_vrr_evidence_dynamic(ev, rate, p->vrr.target, p->vrr.dynamic_hz,
                                      p->vrr.dynamic_max_hz);
    } else {
        mp_d3d12_vrr_evidence_window(ev, rate, p->vrr.target, p->vrr.display_rate);
    }
    p->vrr.evidence_time = now;
    if (!p->vrr.last_refresh_log ||
        now - p->vrr.last_refresh_log >= MP_TIME_S_TO_NS(2))
    {
        // The counter can stand still while the presents control the display.
        if (p->vrr.last_refresh_log) {
            MP_VERBOSE(ctx, "D3D12 VRR: the display refreshes at %.3f Hz (target "
                       "%.3f Hz), DXGI counted %" PRIu32 " refreshes for %" PRIu32
                       " presents\n", rate, p->vrr.target,
                       (uint32_t) (stats->SyncRefreshCount - p->vrr.log_refresh_count),
                       (uint32_t) (stats->PresentCount - p->vrr.log_present_count));
        }
        p->vrr.last_refresh_log = now;
        p->vrr.log_refresh_count = stats->SyncRefreshCount;
        p->vrr.log_present_count = stats->PresentCount;
    }
}

// (auto) A refused display has proven that its refresh rate is variable after all.
// For example, the driver may have needed longer to switch modes than it was given.
// Otherwise it is tried again from time to time: what prevented it may be gone, and
// synchronized presents don't show that.
static void vrr_retry_check(struct ra_swapchain *sw, int64_t now)
{
    struct ra_ctx *ctx = sw->ctx;
    struct priv *p = ctx->priv;
    if (p->vrr.active || p->opts->vrr_mode != VRR_MODE_AUTO ||
        p->vrr.fixed_settling ||
        !mp_d3d12_vrr_retry_blocked(&p->vrr.blocked_set, p->vrr.monitor_id,
                                    p->vrr.real_display_rate, p->vrr.last_focus))
        return;
    // A dynamic refresh rate follows synchronized presents as well, so that says nothing.
    bool variable = p->vrr.dynamic_max_hz <= 0 &&
        p->vrr.evidence_retries < MP_D3D12_VRR_EVIDENCE_RETRIES &&
        mp_d3d12_vrr_evidence_verdict(&p->vrr.evidence) == VRR_VERDICT_FOLLOWS;
    if (!variable && !mp_d3d12_vrr_retry_due(&p->vrr.blocked_set, p->vrr.monitor_id,
                                             p->vrr.real_display_rate,
                                             p->vrr.last_focus, now))
        return;
    mp_d3d12_vrr_blocked_reopen(&p->vrr.blocked_set, p->vrr.monitor_id,
                                p->vrr.real_display_rate, p->vrr.last_focus);
    if (!variable) {
        MP_VERBOSE(ctx, "D3D12 VRR: checking again whether the display follows "
                   "(monitor %u)\n", p->vrr.monitor_id);
        return;
    }
    p->vrr.evidence_retries++;
    MP_INFO(ctx, "D3D12 VRR: the refresh rate is variable after all (measured "
            "%.3f Hz, panel nominal %.3f Hz, monitor %u), trying again\n",
            p->vrr.evidence.rate, p->vrr.real_display_rate, p->vrr.monitor_id);
}

// Only with --d3d12-vrr-report: the folder of mpv.exe
static void vrr_report_dir(wchar_t dir[MAX_PATH])
{
    memset(dir, 0, MAX_PATH * sizeof(dir[0]));
    GetModuleFileNameW(NULL, dir, MAX_PATH - 1);
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (slash)
        *slash = 0;
}

// Only with --d3d12-vrr-report: record when something changes that decides about VRR.
static void vrr_record_state(struct ra_swapchain *sw)
{
    struct vo *vo = sw->ctx->vo;
    struct priv *p = sw->ctx->priv;
    char text[sizeof(p->vrr.last_event)];
    snprintf(text, sizeof(text), "mpv: VRR %s, focused %d, paused %d, target %.3f Hz",
             !p->vrr.active ? "off" : p->vrr.confirmed ? "confirmed" : "on",
             p->vrr.last_focus, vo_get_paused(vo), p->vrr.active ? p->vrr.target : 0);
    if (strcmp(text, p->vrr.last_event) == 0)
        return;
    strcpy(p->vrr.last_event, text);
    mp_d3d12_vrr_events_add(p->vrr.events, text);
    // It does not show the working state if VRR ended while it was measured
    if (!p->vrr.active && mp_d3d12_vrr_report_running(p->vrr.report))
        p->vrr.reported_ok = false;
}

static void vrr_report_done(void *arg)
{
    struct vo *vo = arg;
    mp_input_run_cmd(vo->input_ctx, (const char *[]){"quit", "4", NULL});
}

// Only with --d3d12-vrr-report. The presents continue unchanged while the report is
// written, so that it shows the system while the display does not follow.
static void vrr_report(struct ra_swapchain *sw, bool refused, const char *reason)
{
    struct ra_ctx *ctx = sw->ctx;
    struct priv *p = ctx->priv;
    bool *reported = refused ? &p->vrr.reported_refusal : &p->vrr.reported_ok;
    if (*reported || p->vrr.reported_refusal)
        return;
    *reported = true;

    void *tmp = talloc_new(NULL);
    HWND hwnd = vo_w32_hwnd(ctx->vo);
    RECT rc = {0};
    GetWindowRect(hwnd, &rc);
    BOOL exclusive = FALSE;
    IDXGISwapChain3_GetFullscreenState(p->dxgi_swapchain, &exclusive, NULL);
    DXGI_SWAP_CHAIN_DESC1 desc = {0};
    IDXGISwapChain3_GetDesc1(p->dxgi_swapchain, &desc);
    char *state = talloc_asprintf(tmp,
        "%s\n%s\ntarget %.3f Hz, measured %.3f Hz, nominal %.3f Hz, monitor %u\n"
        "engaged for %.3f s, focused %d, window %ld,%ld-%ld,%ld\n"
        "swapchain %ux%u, format %d, buffers %u, scaling %d, effect %d, flags 0x%x, "
        "exclusive %d\nmpv process %lu, priority class 0x%lx\n"
        "ms, submits, presents, present refresh, sync refresh, sync ms\n",
        mpv_version, reason, p->vrr.target, p->vrr.evidence.rate, p->vrr.display_rate,
        p->vrr.monitor_id, MP_TIME_NS_TO_S(mp_time_ns() - p->vrr.engage_time),
        p->vrr.last_focus, rc.left, rc.top, rc.right, rc.bottom, desc.Width,
        desc.Height, desc.Format, desc.BufferCount, desc.Scaling, desc.SwapEffect,
        desc.Flags, exclusive, GetCurrentProcessId(),
        GetPriorityClass(GetCurrentProcess()));
    uint64_t num = MPMIN(p->vrr.num_samples, MP_ARRAY_SIZE(p->vrr.samples));
    struct vrr_sample *first = NULL;
    for (uint64_t i = p->vrr.num_samples - num; i < p->vrr.num_samples; i++) {
        struct vrr_sample *s = &p->vrr.samples[i % MP_ARRAY_SIZE(p->vrr.samples)];
        first = first ? first : s;
        state = talloc_asprintf_append_buffer(state, "%.3f %u %u %u %u %.3f\n",
            (s->time - first->time) / 1e6, s->submits, s->stats.PresentCount,
            s->stats.PresentRefreshCount, s->stats.SyncRefreshCount,
            (s->stats.SyncQPCTime.QuadPart - first->stats.SyncQPCTime.QuadPart) *
            1e3 / p->perf_freq);
    }
    // Reading removes them, so keep them for the refusal. Other modules log file names.
    struct mp_log_buffer_entry *e;
    if (refused) {
        state = talloc_asprintf_append_buffer(state, "\n[log]\n");
        while ((e = mp_msg_log_buffer_read(p->vrr.report_log))) {
            if (strncmp(e->prefix, "vo/", 3) == 0 || strcmp(e->prefix, "overflow") == 0)
                state = talloc_asprintf_append_buffer(state, "[%s] %s", e->prefix,
                                                      e->text);
            talloc_free(e);
        }
    }

    // Next to mpv.exe
    wchar_t exe[MAX_PATH], path[MAX_PATH + 80], message[MAX_PATH + 400];
    vrr_report_dir(exe);
    SYSTEMTIME t;
    GetLocalTime(&t);
    if (refused) {
        swprintf(path, MP_ARRAY_SIZE(path),
                 L"%ls\\vrr-report-REFUSED-%04d%02d%02d-%02d%02d%02d.txt", exe,
                 t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    } else {
        // Only the latest one is of interest
        swprintf(path, MP_ARRAY_SIZE(path), L"%ls\\vrr-report-ok.txt", exe);
    }
    swprintf(message, MP_ARRAY_SIZE(message),
             L"The display does not follow mpv (VRR). This is checked because of "
             L"--d3d12-vrr-report.\n\nReport:\n%ls\n\nPlease leave the other programs "
             L"open until it was looked at. mpv closes now.", path);
    IDXGIOutput *output = NULL;
    IDXGISwapChain3_GetContainingOutput(p->dxgi_swapchain, &output);
    mp_d3d12_vrr_report_destroy(p->vrr.report);
    p->vrr.report = mp_d3d12_vrr_report_start(&(struct mp_d3d12_vrr_report_info){
        .path = path,
        .state = state,
        .output = output,
        .events = p->vrr.events,
        .message = refused ? message : NULL,
        .done = refused ? vrr_report_done : NULL,
        .done_ctx = ctx->vo,
    });
    SAFE_RELEASE(output);
    if (!refused) {
        MP_VERBOSE(ctx, "D3D12 VRR: %s, writing a report\n", reason);
    } else {
        MP_FATAL(ctx, "D3D12 VRR: %s, writing a report (measured %.3f Hz, target "
                 "%.3f Hz)\n", reason, p->vrr.evidence.rate, p->vrr.target);
    }
    talloc_free(tmp);
}

// (auto) Verify that the display follows the presents. Runs in get_vsync(); only
// samples with new presents count, so the timeout measures playback time and a
// paused player never trips it.
static void vrr_confirm_check(struct ra_swapchain *sw, UINT submit_count)
{
    struct ra_ctx *ctx = sw->ctx;
    struct priv *p = ctx->priv;
    if (p->vrr.reporting && p->vrr.active && p->vrr.confirmed &&
        mp_d3d12_vrr_evidence_verdict(&p->vrr.evidence) == VRR_VERDICT_IGNORES)
        vrr_report(sw, true, "the display stopped following");
    if (!p->vrr.active || p->opts->vrr_mode != VRR_MODE_AUTO ||
        p->vrr.confirmed)
        return;

    if (!p->vrr.have_last_submit || submit_count != p->vrr.last_submit) {
        p->vrr.have_last_submit = true;
        p->vrr.last_submit = submit_count;
        p->vrr.confirm_samples++;
    }

    double measured = p->vrr.evidence.rate;
    enum mp_d3d12_vrr_verdict verdict =
        mp_d3d12_vrr_evidence_verdict(&p->vrr.evidence);
    if (verdict == VRR_VERDICT_FOLLOWS) {
        p->vrr.confirmed = true;
        p->vrr.evidence_retries = 0;
        mp_d3d12_vrr_blocked_clear_monitor(&p->vrr.blocked_set, p->vrr.monitor_id);
        mp_d3d12_vrr_blocked_clear_monitor(&p->vrr.blocked_set, 0);
        if (mp_d3d12_vrr_confirmed(measured, p->vrr.target,
                                   p->vrr.display_rate))
        {
            MP_INFO(ctx, "D3D12 VRR: display locked at %.3f Hz (target "
                    "%.3f Hz, monitor %u)\n", measured, p->vrr.target,
                    p->vrr.monitor_id);
        } else {
            MP_INFO(ctx, "D3D12 VRR: display follows the presents, measured "
                    "%.3f Hz (target %.3f Hz, panel nominal %.3f Hz, monitor "
                    "%u)\n", measured, p->vrr.target, p->vrr.display_rate,
                    p->vrr.monitor_id);
        }
        perfprofiling_event(ctx->vo, PP_EVENT_VRR_ENGAGE,
                            "confirmed at %.3f Hz (target %.3f Hz)",
                            measured, p->vrr.target);
        if (p->vrr.reporting)
            vrr_report(sw, false, "the display follows");
        return;
    }

    // Wall-clock revert: only counts time during which presents actually
    // happened, so a paused player never trips it. Being late is not a reason.
    // Without any measurement it can't be verified, though.
    int64_t now = mp_time_ns();
    bool blind = now - MPMAX(p->vrr.engage_time, p->vrr.evidence_time) >=
                 MP_D3D12_VRR_CONFIRM_TIME_NS;
    if (p->vrr.confirm_samples >= MP_D3D12_VRR_CONFIRM_MIN_SAMPLES &&
        now - p->vrr.engage_time >= MP_D3D12_VRR_CONFIRM_TIME_NS &&
        (verdict == VRR_VERDICT_IGNORES || blind))
    {
        if (p->vrr.reporting) {
            vrr_report(sw, true, verdict == VRR_VERDICT_IGNORES
                       ? "the display did not follow" : "nothing was measured");
            return;
        }
        int64_t delay = mp_d3d12_vrr_block(&p->vrr.blocked_set, p->vrr.monitor_id,
                                           p->vrr.display_rate, p->vrr.last_focus,
                                           now);
        // Warn only once, not for each retry
        MP_MSG(ctx, delay > MP_D3D12_VRR_RETRY_MIN_NS ? MSGL_V : MSGL_WARN,
               "D3D12 VRR: display did not follow the declared %.3f Hz "
               "(measured %.3f Hz, panel nominal %.3f Hz, monitor %u); VRR may "
               "be disabled for mpv in the driver profile, or something else "
               "prevents it. Reverting to synchronized presentation, next "
               "attempt in %.0f s\n",
               p->vrr.target, measured, p->vrr.display_rate,
               p->vrr.monitor_id, MP_TIME_NS_TO_S(delay));
        // Even one nominal-looking sample can be a transient while the panel
        // is still leaving the managed cadence. Hold the old logical rate
        // until the fixed physical clock has stayed locked for 500 ms.
        vrr_prepare_settling_fallback(p, p->vrr.target, false);
        vrr_disengage(sw, "display did not follow the presented rate");
        if (p->vrr.fixed_settling) {
            MP_INFO(ctx, "D3D12 VRR: synchronized transition holds %.3f Hz "
                    "while Present(1) restores the %.3f Hz physical grid\n",
                    p->vrr.fixed_rate, p->vrr.display_rate);
            perfprofiling_event(ctx->vo, PP_EVENT_VSYNC_RESET,
                                "VRR fallback settling at %.3f Hz",
                                p->vrr.fixed_rate);
        } else if (p->vrr.fixed_divisor > 1) {
            MP_INFO(ctx, "D3D12 VRR: synchronized fallback uses %.3f Hz "
                    "logical grid (every %dth %.3f Hz vblank, Present sync "
                    "interval remains 1)\n", p->vrr.fixed_rate,
                    p->vrr.fixed_divisor, p->vrr.display_rate);
            perfprofiling_event(ctx->vo, PP_EVENT_VSYNC_RESET,
                                "VRR fallback %.3f Hz fixed grid, divisor %d",
                                p->vrr.fixed_rate, p->vrr.fixed_divisor);
        } else {
            MP_INFO(ctx, "D3D12 VRR: synchronized fallback uses the physical "
                    "display grid with Present(%d)\n",
                    p->opts->sync_interval);
        }
    }
}

// Wait until `target_qpc`, as precisely as Windows allows. mp_sleep_ns()
// creates and destroys a waitable timer and toggles the system timer
// resolution on every call; at the declared rate that is a kernel round trip
// per present, on the thread whose jitter the pacing exists to remove. Keep
// one high-resolution timer instead.
//
// Even that timer returns a few hundred microseconds late, and under VRR that
// is not a rounding error: the panel refreshes when the present arrives, so
// the wake-up jitter *is* refresh-rate jitter - a 120 Hz declared grid whose
// presents scatter by +-0.2 ms scans out anywhere between 117 and 122 Hz, and
// the monitor's own OSD reads it back. So sleep to a margin short of the slot
// and spin out the rest, with the margin tracking the timer's observed
// overshoot so it stays as small as this machine allows.
static void vrr_sleep_until(struct priv *p, int64_t target_qpc, double slot_qpc)
{
    if (!p->vrr.timer && !p->vrr.timer_failed) {
        p->vrr.timer = CreateWaitableTimerEx(NULL, NULL,
                                             CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_ALL_ACCESS);
        // Without the high-resolution flag the timer runs at the system
        // resolution (~15.6 ms by default), which is useless for pacing;
        // mp_sleep_ns() at least requests a finer resolution per wait.
        p->vrr.timer_failed = !p->vrr.timer;
    }
    int64_t lo = ns_to_qpc(p, MP_D3D12_VRR_SPIN_MIN_NS);
    int64_t hi = MPMIN(ns_to_qpc(p, MP_D3D12_VRR_SPIN_MAX_NS),
                       (int64_t) (slot_qpc * MP_D3D12_VRR_SPIN_MAX_SLOT_RATIO));
    for (;;) {
        int64_t now = qpc_now(p);
        int64_t left = target_qpc - now;
        if (left <= 0)
            return;
        if (left <= p->vrr.spin.margin) {
            // The tail. A pause hint costs nothing and keeps the spin from
            // starving the core's other hyperthread.
            YieldProcessor();
            continue;
        }
        int64_t wake_qpc = target_qpc - p->vrr.spin.margin;
        int64_t left_ns = qpc_to_ns(p, wake_qpc - now);
        if (left_ns < 100) {
            YieldProcessor();
            continue;
        }
        if (!p->vrr.timer) {
            mp_sleep_ns(left_ns);
            continue;
        }
        LARGE_INTEGER due = { .QuadPart = -(left_ns / 100) };
        if (!SetWaitableTimer(p->vrr.timer, &due, 0, NULL, NULL, FALSE) ||
            WaitForSingleObject(p->vrr.timer, INFINITE) != WAIT_OBJECT_0)
        {
            CloseHandle(p->vrr.timer);
            p->vrr.timer = NULL;
            p->vrr.timer_failed = true;
            continue;
        }
        mp_d3d12_vrr_spin_update(&p->vrr.spin, qpc_now(p) - wake_qpc, lo, hi);
    }
}

// Summary of how well the presents actually landed on the declared grid.
// This is the number that answers "why does the monitor report a fluctuating
// refresh rate?": under VRR the spacing of these presents *is* the panel's
// refresh interval, so a mean error of tens of microseconds is a locked rate
// and one of hundreds is visible jitter. Note that the profiler's
// `present_interval` cannot answer it - while engaged that column carries the
// declared slot, which is exact by construction.
static void vrr_pace_flush(struct ra_ctx *ctx, struct priv *p)
{
    if (!p->vrr.pace_err_count)
        return;
    MP_VERBOSE(ctx, "D3D12 VRR pacing: %" PRId64 " presents, mean error "
               "%" PRId64 " us, max %" PRId64 " us, spin margin %" PRId64
               " us, %" PRId64 " late and presented without tearing, waited "
               "%" PRId64 " us for the GPU\n",
               p->vrr.pace_err_count,
               qpc_to_ns(p, p->vrr.pace_err_sum / p->vrr.pace_err_count) / 1000,
               qpc_to_ns(p, p->vrr.pace_err_max) / 1000,
               qpc_to_ns(p, p->vrr.spin.margin) / 1000, p->vrr.synced_count,
               qpc_to_ns(p, p->vrr.backlog_wait) / 1000);
    p->vrr.last_pace_log = mp_time_ns();
    p->vrr.pace_err_sum = p->vrr.pace_err_max = p->vrr.pace_err_count = 0;
    p->vrr.synced_count = p->vrr.backlog_wait = 0;
}

static void vrr_pace_stats(struct ra_ctx *ctx, struct priv *p, int64_t err)
{
    p->vrr.pace_err_sum += llabs(err);
    p->vrr.pace_err_max = MPMAX(p->vrr.pace_err_max, llabs(err));
    p->vrr.pace_err_count++;

    // Short enough that a brief engagement - a few seconds of playback before
    // a pause - still produces a line to read.
    if (mp_time_ns() - p->vrr.last_pace_log >= MP_TIME_S_TO_NS(2))
        vrr_pace_flush(ctx, p);
}

// See MP_D3D12_VRR_MAX_BACKLOG_NS.
static void limit_gpu_backlog(struct priv *p)
{
    int64_t now = qpc_now(p);
    int64_t limit = (p->vrr.pacer.valid ? MPMAX(now, p->vrr.pacer.next) : now) -
                    ns_to_qpc(p, MP_D3D12_VRR_MAX_BACKLOG_NS);
    int max = MPMIN(p->submit_serial, MP_ARRAY_SIZE(p->submit_qpc));
    for (int age = 1; age <= max; age++) {
        uint64_t serial = p->submit_serial - age;
        if (p->submit_qpc[serial % MP_ARRAY_SIZE(p->submit_qpc)] > limit)
            continue;
        // The timeout only matters if the device hangs.
        pl_d3d12_swapchain_frame_done(p->public.swapchain, age,
                                      MP_TIME_S_TO_NS(1));
        p->vrr.backlog_wait += qpc_now(p) - now;
        break;
    }
}

// Presentation pacing. A sync-interval-0 VRR present never blocks, so without
// pacing the render loop free-runs. A synchronized logical-grid fallback has
// the inverse mismatch: Present(1) only waits for one physical vblank, while
// the scheduler was deliberately told that a logical slot is longer. Pace
// both modes on the rate they expose so media time cannot run at the physical
// panel maximum after auto falls back.
static void pace_present(struct ra_swapchain *sw, double rate, bool managed_vrr)
{
    struct priv *p = sw->priv;
    double slot = (double) p->perf_freq / rate;
    int64_t prev_index = p->vrr.last_slot_valid ? p->vrr.last_slot_index : -1;
    mp_d3d12_vrr_pacer_skip(&p->vrr.pacer, p->planned_skips, slot);
    limit_gpu_backlog(p);
    int64_t now_qpc = qpc_now(p);
    int64_t restart = mp_d3d12_vrr_pacer_restart_qpc(slot, p->perf_freq);
    // A fixed-rate display shows a late frame at one of its own refreshes, so there
    // is nothing to smooth.
    int64_t min_gap = managed_vrr
        ? mp_d3d12_vrr_pacer_min_gap(slot, p->perf_freq / p->vrr.display_rate) : 0;
    int64_t slot_qpc = mp_d3d12_vrr_pacer_slot(&p->vrr.pacer, now_qpc, slot,
                                               restart, min_gap);
    vrr_sleep_until(p, slot_qpc, slot);
    if (managed_vrr) {
        vrr_pace_stats(sw->ctx, p, qpc_now(p) - slot_qpc);
        p->vrr.last_slot_qpc = slot_qpc;
        p->vrr.last_slot_index = p->vrr.pacer.index;
        p->vrr.last_slot_valid = true;
        // The display can't follow a rate that the GPU does not deliver. Don't
        // hold this time against it, see vrr_confirm_check().
        int64_t now = mp_time_ns();
        if (prev_index >= 0 && p->vrr.last_present > p->vrr.engage_time &&
            p->vrr.pacer.index != prev_index + 1)
            p->vrr.engage_time += now - p->vrr.last_present;
        p->vrr.last_present = now;
    }
    // A grid anchor/restart changes the declared timeline. Managed VRR
    // reports the pacer slot itself; fixed fallback reports actual submission
    // QPCs, so clearing its previous point makes the same discontinuity
    // explicit there.
    if (p->vrr.pacer.jumped) {
        p->vrr.pacer.jumped = false;
        if (managed_vrr) {
            p->vrr.timing_jump = true;
            // Grid indices restart at the new origin, so the previously
            // reported one describes a timeline that no longer exists.
            p->vrr.have_reported_slot = false;
        } else {
            p->vrr.fixed_last_submit_qpc = 0;
        }
    }
}

// Choose between flipping immediately and flipping at the next vblank for the
// present that was just paced. See mp_d3d12_vrr_may_tear().
static void vrr_present_mode(struct ra_swapchain *sw)
{
    struct priv *p = sw->priv;
    double slot = p->perf_freq / p->vrr.target;
    struct mp_d3d12_vrr_present pr = {
        .now_qpc = qpc_now(p),
        // Not `last_slot_qpc`, which is the time of the present if it was late.
        .slot_qpc = p->vrr.pacer.base + llrint(p->vrr.pacer.index * slot),
        .index = p->vrr.pacer.index,
        .finished = pl_d3d12_swapchain_frame_done(p->public.swapchain, 0, 0),
        .slot_dur = slot,
        .scan_dur = p->perf_freq / p->vrr.display_rate,
    };
    bool tear = mp_d3d12_vrr_may_tear(&p->vrr.scanout, &pr);
    p->vrr.synced_count += !tear;
    pl_d3d12_swapchain_set_sync_interval(p->public.swapchain, tear ? 0 : 1);
}

// Duration of a slot of the fixed-rate grid, or 0 if not known yet.
static int64_t fixed_slot_qpc(struct priv *p)
{
    int64_t refresh = p->vsync.duration_qpc > 0 ? p->vsync.duration_qpc
                                                : p->vsync.nominal_duration_qpc;
    return MPMAX(refresh, 0) * fixed_grid_interval(p);
}

// A queued present becomes visible at the next refresh. If there are some that
// have to be skipped first, wait until the last one of them is over.
static void hold_present(struct priv *p)
{
    int64_t slot = fixed_slot_qpc(p);
    if (slot <= 0)
        return;
    if (!p->fixed_deadline.valid) {
        // No frame statistics, so the last present has to do.
        if (p->last_submit_qpc > 0)
            vrr_sleep_until(p, p->last_submit_qpc + p->planned_skips * slot, slot);
        return;
    }
    mp_dxgi_deadline_skip(&p->fixed_deadline, p->planned_skips, slot);
    vrr_sleep_until(p, p->fixed_deadline.display_qpc +
                       llrint(MP_LATE_FRAMES_REFRESH_MARGIN * slot), slot);
}

static bool can_skip_vsyncs(struct ra_swapchain *sw, bool *paced)
{
    struct priv *p = sw->priv;
    *paced = p->vrr.active || p->vrr.fixed_rate > 0;
    return (p->vrr.active || p->opts->sync_interval == 1) &&
           !p->vrr.fixed_settling && !p->timing_occluded &&
           !p->occlusion_rearm_until && !p->resize_pending;
}

static void skip_vsyncs(struct ra_swapchain *sw, int num)
{
    struct priv *p = sw->priv;
    p->planned_skips += num;
}

static bool frame_done(struct ra_swapchain *sw, int age, int64_t timeout_ns)
{
    struct priv *p = sw->priv;
    return pl_d3d12_swapchain_frame_done(p->public.swapchain, age,
                                         MPMAX(timeout_ns, 0));
}

static bool gpu_idle(struct ra_swapchain *sw)
{
    struct priv *p = sw->priv;
    return pl_d3d12_idle(p->public.d3d12);
}

static void swap_buffers(struct ra_swapchain *sw)
{
    struct priv *p = sw->priv;
    bool started = p->frame_started;
    p->frame_started = false;
    if (!started || p->resize_pending) {
        p->planned_skips = 0;
        p->timing_discontinuity = true;
        return;
    }
    int64_t t0 = mp_time_ns();
    update_vrr_state(sw);
    update_dynamic_rate(sw);
    if (p->vrr.reporting)
        vrr_record_state(sw);
    if (p->vrr.active) {
        pace_present(sw, p->vrr.target, true);
        vrr_present_mode(sw);
    } else if (p->vrr.fixed_rate > 0) {
        pace_present(sw, p->vrr.fixed_rate, false);
    } else if (p->planned_skips > 0) {
        hold_present(p);
    }
    p->reported_skips += p->planned_skips;
    p->planned_skips = 0;
    int64_t t1 = mp_time_ns();
    p->last_submit_qpc = qpc_now(p);
    p->submit_qpc[p->submit_serial++ % MP_ARRAY_SIZE(p->submit_qpc)] =
        p->last_submit_qpc;
    pl_swapchain_swap_buffers(p->public.swapchain);
    // Pacing is a deliberate wait, Present() should never be one: splitting
    // them keeps a blocked present (a full flip queue behind a stalled render
    // queue) from hiding inside the pacing budget.
    perfprofiling_frame_present_phases(sw->ctx->vo, (t1 - t0) / 1000,
                                       (mp_time_ns() - t1) / 1000);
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
        .vrr = p->vrr.active,
    };
    perfprofiling_dxgi(vo, &s);
}

// Present(1) remains the authority that prevents tearing, but during the
// managed-VRR -> fixed-mode handoff the panel can keep scanning at the old
// variable rate for seconds. Feeding that transient physical measurement into
// a whole-vblank divisor turns (for example) 100 Hz into an accidental 50 Hz
// logical report. Instead, report the scheduler timeline we actually control:
// the QPC times at which it submitted each paced Present(1). DXGI remains the
// physical lock detector, not the logical feedback clock during the handoff.
static void fixed_fallback_vsync(struct ra_swapchain *sw,
                                 struct vo_vsync_info *info)
{
    struct priv *p = sw->priv;
    double rate = p->vrr.fixed_rate;
    if (!isfinite(rate) || rate <= 0 || p->last_submit_qpc <= 0)
        return;

    double slot_qpc = (double) p->perf_freq / rate;
    int64_t duration_qpc = (int64_t) llround(slot_qpc);
    int64_t submit_qpc = p->last_submit_qpc;
    bool jump = p->vrr.fixed_last_submit_qpc <= 0 ||
                submit_qpc <= p->vrr.fixed_last_submit_qpc;
    if (!jump) {
        int64_t delta = submit_qpc - p->vrr.fixed_last_submit_qpc;
        int64_t restart = mp_d3d12_vrr_pacer_restart_qpc(slot_qpc,
                                                          p->perf_freq);
        int64_t intervals = (int64_t) llround(delta / slot_qpc);
        // Present(1) keeps the fixed panel scanning the retained image even
        // when a renderer spike misses one *logical* submission. That is not
        // a skipped physical vblank and must not increment vo-delayed. Split
        // feedback around both the overrun and its short catch-up interval so
        // neither can poison the estimator. Buffering/seek gaps take the same
        // path instead of inventing hundreds of missed slots.
        int64_t planned = info->planned_vsyncs;
        jump = delta >= restart + planned * slot_qpc || intervals != 1 + planned;
    }
    p->vrr.fixed_last_submit_qpc = submit_qpc;

    // Every synchronized fallback target is strictly below the physical
    // panel rate. Present(1) therefore drains each paced submission by the
    // next physical vblank; the configured swapchain depth is only a maximum
    // frame-latency limit, not an occupied queue. Treating it as a full queue
    // injected a false depth * logical-slot phase step (60 ms at depth 6 and
    // 100 Hz), which made the A/V controller drop a frame exactly when auto
    // fell back. Keep the logical spacing from the paced submissions, with a
    // one-physical-vblank upper-bound lead for scanout.
    int64_t scanout_lead_qpc = p->vsync.nominal_duration_qpc > 0
        ? p->vsync.nominal_duration_qpc : p->vsync.duration_qpc;
    int64_t display_qpc = submit_qpc + MPMAX(scanout_lead_qpc, 0);
    info->vsync_duration = qpc_to_ns(p, duration_qpc);
    info->last_queue_display_time = mp_time_ns() +
        qpc_to_ns(p, display_qpc) - qpc_ns_now(p);
    info->skipped_vsyncs = 0;
    info->skipped_vsyncs_confirmed = true;
    info->timing_discontinuity = jump;
}

static bool vrr_finish_fixed_settle(struct ra_swapchain *sw, int est,
                                    int64_t now)
{
    struct priv *p = sw->priv;
    if (!p->vrr.fixed_settling || p->vrr.display_rate <= 0)
        return false;

    bool measured_ok = false;
    double measured = 0;
    if (est > 0 && p->vsync.duration_qpc > 0) {
        measured = (double) p->perf_freq / p->vsync.duration_qpc;
        if (fabs(measured - p->vrr.display_rate) <=
            0.02 * p->vrr.display_rate)
        {
            measured_ok = true;
            if (!p->vrr.fixed_nominal_since)
                p->vrr.fixed_nominal_since = now;
        } else {
            p->vrr.fixed_nominal_since = 0;
        }
    }

    bool locked = measured_ok && p->vrr.fixed_nominal_since &&
                  now - p->vrr.fixed_nominal_since >= MP_TIME_MS_TO_NS(500);
    bool timed_out = p->vrr.fixed_settle_start &&
                     now - p->vrr.fixed_settle_start >=
                         MP_D3D12_VRR_CONFIRM_TIME_NS;
    if (!locked && !timed_out)
        return false;

    if (p->vrr.fixed_hold) {
        // Focus-loss settling bridge is done: return unfocused playback to the
        // physical refresh rate, regular interpolation, and late mode.
        vrr_clear_fixed_fallback(sw, locked
            ? "physical display settled after focus loss"
            : "focus-loss settle timeout");
        return true;
    }

    double target = p->vrr.target;
    double settle_rate = locked ? measured : p->vrr.display_rate;
    vrr_prepare_fixed_fallback(p, target, locked ? measured : 0);
    reset_vsync_statistics(p);
    p->timing_discontinuity = true;
    vo_discard_timing_info(sw->ctx->vo);
    if (p->vrr.fixed_divisor > 1) {
        MP_INFO(sw->ctx, "D3D12 VRR: physical display settled at %.3f Hz; "
                "synchronized fallback now uses %.3f Hz (every %dth "
                "vblank)\n", settle_rate, p->vrr.fixed_rate,
                p->vrr.fixed_divisor);
    } else {
        MP_INFO(sw->ctx, "D3D12 VRR: physical display settled at %.3f Hz; "
                "no lower whole-vblank grid fits, returning to the physical "
                "display grid on Present(%d)\n", settle_rate,
                p->opts->sync_interval);
    }
    vrr_report_rate(sw);
    return true;
}

static void report_vsync_discontinuity(struct vo_vsync_info *info)
{
    info->last_queue_display_time = mp_time_ns();
    info->skipped_vsyncs = 0;
    info->skipped_vsyncs_confirmed = true;
    info->timing_discontinuity = true;
}

// There is no deadline for this present. If nothing is reported, the player takes
// the time of the present instead.
static void report_deadline_lost(struct priv *p, struct vo_vsync_info *info,
                                 bool discontinuity, bool disjoint)
{
    if (mp_dxgi_deadline_lost(&p->fixed_deadline, discontinuity, disjoint))
        report_vsync_discontinuity(info);
}

static void fixed_fallback_or_settle(struct ra_swapchain *sw,
                                     struct vo_vsync_info *info,
                                     int est, int64_t now,
                                     bool discontinuity)
{
    struct priv *p = sw->priv;
    bool settled = vrr_finish_fixed_settle(sw, est, now);
    if (p->vrr.fixed_rate > 0) {
        fixed_fallback_vsync(sw, info);
        if (discontinuity)
            info->timing_discontinuity = true;
    } else if (settled) {
        int64_t duration_qpc = p->vsync.nominal_duration_qpc *
                               p->opts->sync_interval;
        if (duration_qpc > 0)
            info->vsync_duration = qpc_to_ns(p, duration_qpc);
        report_vsync_discontinuity(info);
    }
}

static void report_vrr_vsync(struct ra_swapchain *sw,
                             struct vo_vsync_info *info,
                             int planned, bool discontinuity)
{
    struct priv *p = sw->priv;
    if (!p->vrr.last_slot_valid) {
        if (discontinuity || p->vrr.timing_jump) {
            p->vrr.timing_jump = false;
            report_vsync_discontinuity(info);
        }
        return;
    }

    // Declared slots that went by between the previously reported present and
    // this one, minus this frame's own: slots the core did not fill, because
    // the render loop overran its slot or a redraw took one. The core has to
    // see them - a confirmed skip re-anchors its base_vsync onto the present
    // that actually happened.
    //
    // Counted from the pacer's grid *indices*, not from the wall clock: a
    // present that overran its slot is deliberately not on the slot's
    // timestamp, so rounding the elapsed time reported a phantom skip whenever
    // the overrun passed half a slot.
    int unfilled = 0;
    if (p->vrr.have_reported_slot) {
        int64_t gap = p->vrr.last_slot_index -
                      p->vrr.last_reported_slot_index - 1 - planned;
        unfilled = (int) MPCLAMP(gap, 0, 1000);
    }
    p->vrr.last_reported_slot_index = p->vrr.last_slot_index;
    p->vrr.have_reported_slot = true;
    info->last_queue_display_time = mp_time_ns() +
        qpc_to_ns(p, p->vrr.last_slot_qpc) - qpc_ns_now(p);
    info->skipped_vsyncs = unfilled;
    info->skipped_vsyncs_confirmed = true;
    if (discontinuity || p->vrr.timing_jump) {
        // A grid restart / resize / resume is not a skip: the old timeline is
        // gone, so the core must drop its sample history instead of recording
        // the gap (timing_discontinuity wins over skipped_vsyncs in
        // update_vsync_timing_after_swap()).
        info->timing_discontinuity = true;
        info->skipped_vsyncs = 0;
        p->vrr.timing_jump = false;
        return;
    }
    if (unfilled > 0) {
        p->vrr.skip_events++;
        p->vrr.skip_slots += unfilled;
    }
    int64_t now_ns = mp_time_ns();
    if (p->vrr.skip_events &&
        now_ns - p->vrr.last_skip_log >= MP_TIME_S_TO_NS(1))
    {
        MP_VERBOSE(sw->ctx, "D3D12 VRR: %d unfilled declared slot(s) "
                   "in %d present(s) over the last second\n",
                   p->vrr.skip_slots, p->vrr.skip_events);
        p->vrr.last_skip_log = now_ns;
        p->vrr.skip_events = p->vrr.skip_slots = 0;
    }
}

static void get_vsync(struct ra_swapchain *sw, struct vo_vsync_info *info)
{
    struct priv *p = sw->priv;
    m_config_cache_update(p->opts_cache);
    int planned = p->reported_skips;
    p->reported_skips = 0;
    info->planned_vsyncs = planned;
    bool discontinuity = p->timing_discontinuity;
    p->timing_discontinuity = false;
    if (p->redraw_timing_dirty) {
        p->redraw_timing_dirty = false;
        discontinuity = true;
        // Out-of-band redraws (including paused refresh) submit presents
        // without calling get_vsync(). Reset stale fixed-rate counters and
        // drop the prior VRR/fallback slot baseline so the first playback
        // present afterwards re-anchors cleanly without a phantom skip.
        if (!p->vrr.active && p->vrr.fixed_rate <= 0)
            reset_vsync_statistics(p);
        p->vrr.have_reported_slot = false;
        p->vrr.fixed_last_submit_qpc = 0;
    }

    // DXGI frame statistics are not a display timeline while the flip-model
    // swapchain is minimized/occluded. Do not feed their irregular callbacks
    // (or the wall-clock fallback used when they are absent) into skip
    // detection. The first restored buffers and DWM callbacks also arrive in
    // bursts, so give that new timeline a bounded 300 ms to settle, then
    // re-seed both sides once more before accepting strict feedback again.
    bool minimized = sw->ctx->vo->opts->window_minimized;
    int64_t now = mp_time_ns();
    if (minimized) {
        if (!p->timing_occluded) {
            p->timing_occluded = true;
            p->occlusion_rearm_until = 0;
            reset_vsync_statistics(p);
            perfprofiling_event(sw->ctx->vo, PP_EVENT_VSYNC_RESET,
                                "window minimized; timing occluded");
        }
        info->last_queue_display_time = now;
        info->skipped_vsyncs = 0;
        info->skipped_vsyncs_confirmed = true;
        info->timing_discontinuity = true;
        return;
    }
    if (p->timing_occluded) {
        p->timing_occluded = false;
        p->occlusion_rearm_until = now + MP_TIME_MS_TO_NS(300);
        reset_vsync_statistics(p);
        perfprofiling_event(sw->ctx->vo, PP_EVENT_VSYNC_RESET,
                            "window restored; timing settling");
    }
    if (p->occlusion_rearm_until) {
        if (now >= p->occlusion_rearm_until) {
            p->occlusion_rearm_until = 0;
            reset_vsync_statistics(p);
            perfprofiling_event(sw->ctx->vo, PP_EVENT_VSYNC_RESET,
                                "window restore settled; timing rearmed");
        }
        info->last_queue_display_time = now;
        info->skipped_vsyncs = 0;
        info->skipped_vsyncs_confirmed = true;
        info->timing_discontinuity = true;
        return;
    }

    bool vrr = p->vrr.active;
    bool fixed = !vrr && p->vrr.fixed_rate > 0;
    int grid_interval = fixed_grid_interval(p);
    if (p->present_sync.sync_interval != grid_interval)
        mp_dxgi_present_sync_init(&p->present_sync, grid_interval);
    // VRR presents with sync interval 0, but the estimator must keep running:
    // it verifies the declared rate and feeds the display-sync clock, which
    // under VRR tracks the presentation cadence we declare.
    if (p->opts->sync_interval != 1 && !vrr) {
        if (discontinuity)
            report_vsync_discontinuity(info);
        return;
    }

    // Keep the estimator's alias sanity check in sync with the system
    // reported refresh rate. A deliberate --display-fps-override only delays
    // an aliased-looking seed by a few re-measure windows; the measured
    // sample stream always wins over the nominal.
    double fps = vo_get_display_fps(sw->ctx->vo);
    // While VRR is engaged that call returns our own declared target (see
    // control()). The estimator measures the *panel*, so its sanity reference
    // has to stay the physical refresh rate - and the aliased-seed check,
    // which assumes a fixed grid, must be off: a panel following a declared
    // 48 Hz grid on a 144 Hz panel measures exactly 1/3 of nominal, and
    // driver LFC lands on the other whole factors.
    if (vrr && p->vrr.display_rate > 0)
        fps = p->vrr.display_rate;
    if (!vrr && p->vrr.fixed_rate > 0 &&
        p->vrr.real_display_rate > 0)
        fps = p->vrr.real_display_rate;
    mp_dxgi_vsync_set_nominal(&p->vsync,
        fps > 0 ? (int64_t) ((double) p->perf_freq / fps) : 0);
    mp_dxgi_vsync_set_variable(&p->vsync,
                               vrr || p->vrr.fixed_settling);

    UINT submit_count;
    if (FAILED(IDXGISwapChain3_GetLastPresentCount(p->dxgi_swapchain,
                                                   &submit_count))) {
        if (vrr) {
            report_vrr_vsync(sw, info, planned, discontinuity);
        } else if (fixed) {
            fixed_fallback_or_settle(sw, info, 0, now, discontinuity);
        } else {
            report_deadline_lost(p, info, discontinuity, false);
        }
        return;
    }
    DXGI_FRAME_STATISTICS stats;
    HRESULT hr = IDXGISwapChain3_GetFrameStatistics(p->dxgi_swapchain, &stats);
    if (hr == DXGI_ERROR_FRAME_STATISTICS_DISJOINT) {
        // The counters and QPC timestamp are no longer on one timeline.
        // Discard this sample instead of feeding a wrapped estimate into the
        // display-sync clock, and report a discontinuity on the fixed path.
        if (!vrr && !fixed)
            report_deadline_lost(p, info, discontinuity, true);
        reset_vsync_statistics(p);
        profiling_dxgi_sample(sw, p, 0, -1, submit_count, NULL);
        if (vrr) {
            report_vrr_vsync(sw, info, planned, discontinuity);
        } else if (fixed) {
            fixed_fallback_or_settle(sw, info, 0, now, true);
        }
        return;
    }
    if (FAILED(hr)) {
        if (vrr) {
            report_vrr_vsync(sw, info, planned, discontinuity);
        } else if (fixed) {
            fixed_fallback_or_settle(sw, info, 0, now, discontinuity);
        } else {
            report_deadline_lost(p, info, discontinuity, false);
        }
        return;
    }

    if (p->vrr.reporting && vrr) {
        p->vrr.samples[p->vrr.num_samples++ % MP_ARRAY_SIZE(p->vrr.samples)] =
            (struct vrr_sample){now, submit_count, stats};
    }
    vrr_update_evidence(sw, &stats, now);
    vrr_retry_check(sw, now);

    int skipped = 0;
    if (!vrr && !fixed) {
        // This can't tell them from refreshes that were missed. The deadline
        // below does not depend on it.
        if (planned > 0) {
            mp_dxgi_present_sync_reset(&p->present_sync);
            p->present_sync_rearming = true;
        }
        skipped = mp_dxgi_present_sync_update(&p->present_sync, submit_count,
                                              stats.PresentCount,
                                              stats.PresentRefreshCount);
        if (skipped < 0) {
            reset_vsync_statistics(p);
            profiling_dxgi_sample(sw, p, 0, -1, submit_count, &stats);
            report_vsync_discontinuity(info);
            return;
        }
        // Only claim a confirmed "no skip" once the detector has an armed
        // baseline; while it is arming (startup, after resets), let mpv's
        // generic vsync-skip detection handle gaps.
        bool armed = mp_dxgi_present_sync_armed(&p->present_sync);
        p->present_sync_rearming &= !armed;
        info->skipped_vsyncs = armed ? skipped : p->present_sync_rearming ? 0 : -1;
        info->skipped_vsyncs_confirmed = info->skipped_vsyncs >= 0;
        if (skipped > 0) {
            MP_VERBOSE(sw->ctx, "D3D12 present feedback: confirmed %d skipped "
                       "vsync(s)\n", skipped);
        }
    }
    // (VRR reports its skipped_vsyncs and display time authoritatively from
    // the paced declared grid at the end of this function.)

    int est = mp_dxgi_vsync_update(&p->vsync, stats.SyncRefreshCount,
                                   stats.SyncQPCTime.QuadPart);
    if (est < 0) {
        reset_vsync_statistics(p);
        profiling_dxgi_sample(sw, p, 0, -1, submit_count, &stats);
        if (vrr) {
            report_vrr_vsync(sw, info, planned, discontinuity);
        } else if (fixed) {
            fixed_fallback_or_settle(sw, info, 0, now, true);
        } else {
            report_vsync_discontinuity(info);
        }
        return;
    }
    if (est == 2 && !vrr && !fixed) {
        // Repeated re-measurements mean the fixed-rate assumptions do not
        // hold: the display is in variable refresh mode (G-Sync/FreeSync)
        // or its vsync clock is otherwise unstable. While VRR presentation is
        // engaged this is the intended mode of operation, not a fault.
        int64_t relock_now = mp_time_ns();
        if (p->last_vsync_relock_time &&
            relock_now - p->last_vsync_relock_time < MP_TIME_S_TO_NS(3))
            p->vsync_relocks++;
        else
            p->vsync_relocks = 1;
        p->last_vsync_relock_time = relock_now;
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
        // It changes all the time with a dynamic refresh rate, and says nothing.
        int level = p->vrr.dynamic_max_hz > 0 ? MSGL_V : MSGL_INFO;
        // Under VRR the panel may legitimately run at an integer LFC multiple
        // of the declared rate; only the fixed-rate path treats divergence as
        // a fault.
        if (!vrr && !fixed && nominal > 0 &&
            fabs(measured - nominal) / nominal > 0.05) {
            MP_WARN(sw->ctx, "D3D12 display sync: measured %.3f Hz differs "
                    "from the reported %.3f Hz; trusting the measured "
                    "rate\n", measured, nominal);
        } else if (nominal > 0) {
            // Log every (re)lock deterministically at info: the acceptance
            // harness needs the measured rate even when it matches the
            // reported one (previously this only appeared after a relock,
            // making the check depend on incidental timing).
            MP_MSG(sw->ctx, level, "D3D12 display sync: measured %.3f Hz "
                   "(reported %.3f Hz)\n", measured, nominal);
        } else {
            MP_INFO(sw->ctx, "D3D12 display sync: measured %.3f Hz "
                    "(reported rate not known yet)\n", measured);
        }
    }
    profiling_dxgi_sample(sw, p, skipped, est, submit_count, &stats);
    if (vrr)
        vrr_confirm_check(sw, submit_count);
    // vrr_confirm_check() can switch back to synchronized presentation in
    // this call. The local `vrr` snapshot still describes the Present that
    // just happened, but its declared grid was destroyed by disengage. Do not
    // return a mixture of the old VRR slot and the new fixed-rate state.
    if (vrr && !p->vrr.active) {
        if (p->vrr.fixed_rate > 0) {
            fixed_fallback_vsync(sw, info);
        } else {
            int64_t duration_qpc = p->vsync.nominal_duration_qpc *
                                   fixed_grid_interval(p);
            if (duration_qpc > 0)
                info->vsync_duration = qpc_to_ns(p, duration_qpc);
            info->last_queue_display_time = mp_time_ns();
            info->skipped_vsyncs = 0;
            info->skipped_vsyncs_confirmed = true;
            info->timing_discontinuity = true;
        }
        return;
    }

    if (!vrr && p->vrr.fixed_rate > 0) {
        fixed_fallback_or_settle(sw, info, est, now, discontinuity);
        return;
    }

    // A mode transition resets the measured estimator. Fixed presentation
    // must nevertheless provide timing immediately: the system-reported
    // nominal duration is accurate enough to seed the grid until DXGI has
    // accumulated the four refreshes needed for a measured estimate.
    int64_t physical_duration_qpc = p->vsync.duration_qpc;
    if (!vrr && physical_duration_qpc <= 0)
        physical_duration_qpc = p->vsync.nominal_duration_qpc;
    int64_t duration_qpc = physical_duration_qpc;
    if (!vrr && duration_qpc > 0)
        duration_qpc *= grid_interval;
    if (duration_qpc > 0)
        info->vsync_duration = qpc_to_ns(p, duration_qpc);
    if (vrr) {
        report_vrr_vsync(sw, info, planned, discontinuity);
        return;
    }

    // Re-anchor the display deadline to the fresh DXGI snapshot on every
    // call (like the proven D3D11 path) instead of integrating a synthetic
    // timeline. This only determines the phase, so confirmed delays have to be
    // added. Otherwise the player would believe that the frames are displayed as
    // planned until the queue has run dry, and only then hear about the delay (a
    // second time).
    if (duration_qpc > 0) {
        int depth = MPMAX(sw->ctx->vo->opts->swapchain_depth, 1);
        int64_t candidate_qpc = 0;
        if (physical_duration_qpc > 0 && stats.SyncRefreshCount &&
            stats.SyncQPCTime.QuadPart)
        {
            int64_t queued = depth;
            int64_t phase_refreshes = 0;
            bool mapped_present = stats.PresentCount &&
                stats.PresentRefreshCount &&
                stats.SyncRefreshCount >= stats.PresentRefreshCount;
            if (mapped_present) {
                int64_t refresh_delta = (int64_t)stats.SyncRefreshCount -
                                        stats.PresentRefreshCount;
                phase_refreshes = refresh_delta % grid_interval;
                int64_t sync_present = (int64_t)stats.PresentCount +
                    refresh_delta / grid_interval;
                queued = (int64_t)submit_count - sync_present;
            }
            // A flip-model queue is small; reject stale or wrapped DXGI
            // samples.
            if (!mapped_present || queued < -64 || queued > 64) {
                // GetLastPresentCount can be stuck (constant value) on some
                // driver/swapchain states, and GetFrameStatistics can freeze
                // while that count keeps advancing. Use the configured frame
                // latency as the phase offset. mp_dxgi_deadline_update()
                // projects even an old SyncQPCTime onto the next local slot,
                // so it cannot create the 2x/0x interval alternation caused
                // by independent re-anchoring.
                //
                // This fallback is safe because:
                // 1. The configured swapchain_depth is the nominal latency
                // 2. SyncQPCTime still identifies the physical refresh phase
                // 3. The phase offset is constant and doesn't affect spacing
                if (p->last_deadline_fallback_log == INT64_MIN ||
                    mp_time_ns() - p->last_deadline_fallback_log >=
                        MP_TIME_S_TO_NS(1))
                {
                    p->last_deadline_fallback_log = mp_time_ns();
                    MP_VERBOSE(sw->ctx, "D3D12 display sync: "
                               "GetLastPresentCount unreliable (%" PRIu32
                               " vs %" PRIu32 " presented); using latency %d "
                               "as queue depth\n",
                               submit_count, stats.PresentCount, depth);
                }
                queued = depth;
            }
            candidate_qpc = stats.SyncQPCTime.QuadPart -
                            phase_refreshes * physical_duration_qpc +
                            queued * duration_qpc;
        }

        bool was_deadline_valid = p->fixed_deadline.valid;
        int deadline_skipped = 0;
        mp_dxgi_deadline_delay(&p->fixed_deadline, skipped);
        int64_t display_qpc = mp_dxgi_deadline_update(
            &p->fixed_deadline, p->submit_serial, candidate_qpc,
            p->last_submit_qpc, duration_qpc, depth, &deadline_skipped);
        if (display_qpc > 0) {
            info->last_queue_display_time = mp_time_ns() +
                qpc_to_ns(p, display_qpc) - qpc_ns_now(p);
            // A freshly seeded deadline (after startup, resize, DISJOINT,
            // resume, or occlusion) starts a new timeline; flag a
            // discontinuity so vo.c re-anchors directly onto this deadline
            // instead of diffing it against an earlier wall-clock fallback.
            if (discontinuity || !was_deadline_valid) {
                info->timing_discontinuity = true;
                info->skipped_vsyncs = 0;
                info->skipped_vsyncs_confirmed = true;
            } else if (info->skipped_vsyncs_confirmed || deadline_skipped > 0) {
                // How far this has moved is what the player has to know. It is
                // less than what DXGI confirmed if a part of it was reported
                // before.
                info->skipped_vsyncs = deadline_skipped;
                info->skipped_vsyncs_confirmed = true;
            }
        } else {
            report_deadline_lost(p, info, discontinuity, false);
        }
    } else {
        report_deadline_lost(p, info, discontinuity, false);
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
    .can_skip_vsyncs = can_skip_vsyncs,
    .skip_vsyncs = skip_vsyncs,
    .frame_done = frame_done,
    .gpu_idle = gpu_idle,
};

static bool resize(struct ra_ctx *ctx)
{
    struct priv *p = ctx->priv;
    int requested_width = MPMAX(ctx->vo->dwidth, 1);
    int requested_height = MPMAX(ctx->vo->dheight, 1);
    int width = requested_width;
    int height = requested_height;
    DXGI_SWAP_CHAIN_DESC1 before = {0}, after = {0};
    bool have_before = SUCCEEDED(IDXGISwapChain3_GetDesc1(
        p->dxgi_swapchain, &before));
    bool was_pending = p->resize_pending;
    int64_t start = mp_time_ns();
    bool ok = pl_swapchain_resize(p->public.swapchain, &width, &height);
    bool have_after = SUCCEEDED(IDXGISwapChain3_GetDesc1(
        p->dxgi_swapchain, &after));
    bool exact = ok && have_after && width == requested_width &&
                 height == requested_height &&
                 after.Width == requested_width &&
                 after.Height == requested_height;
    if (!exact) {
        p->resize_pending = true;
        int64_t now = mp_time_ns();
        if (!p->last_resize_failure_log ||
            now - p->last_resize_failure_log >= MP_TIME_S_TO_NS(1))
        {
            p->last_resize_failure_log = now;
            if (!ok) {
                MP_ERR(ctx, "D3D12 swapchain resize to %dx%d failed; "
                       "retrying before the next frame\n",
                       requested_width, requested_height);
            } else if (!have_after) {
                MP_ERR(ctx, "D3D12 swapchain resize to %dx%d could not be "
                       "verified; retrying before the next frame\n",
                       requested_width, requested_height);
            } else {
                MP_ERR(ctx, "D3D12 swapchain resize mismatch: requested "
                       "%dx%d, libplacebo returned %dx%d, DXGI reports "
                       "%ux%u; retrying before the next frame\n",
                       requested_width, requested_height, width, height,
                       after.Width, after.Height);
            }
            perfprofiling_event(ctx->vo, PP_EVENT_SWAPCHAIN_RESIZE,
                "failed requested=%dx%d returned=%dx%d actual=%ux%u",
                requested_width, requested_height, width, height,
                have_after ? after.Width : 0, have_after ? after.Height : 0);
        }
        return false;
    }

    p->resize_pending = false;
    ctx->vo->dwidth = width;
    ctx->vo->dheight = height;
    bool changed = !have_before || before.Width != after.Width ||
                   before.Height != after.Height;
    if (changed || was_pending) {
        int64_t elapsed_us = (mp_time_ns() - start) / 1000;
        MP_VERBOSE(ctx, "D3D12 swapchain resize: %ux%u -> %ux%u "
                   "(requested %dx%d, %.3f ms)%s\n",
                   have_before ? before.Width : 0,
                   have_before ? before.Height : 0,
                   after.Width, after.Height, requested_width,
                   requested_height, elapsed_us / 1000.0,
                   was_pending ? ", recovered after retry" : "");
        perfprofiling_event(ctx->vo, PP_EVENT_SWAPCHAIN_RESIZE,
            "requested=%dx%d actual=%ux%u elapsed_us=%" PRId64 "%s",
            requested_width, requested_height, after.Width, after.Height,
            elapsed_us, was_pending ? " recovered" : "");
        reset_after_resize(ctx->swapchain);
    }
    return true;
}

static bool reconfig(struct ra_ctx *ctx)
{
    if (ctx->opts.composition)
        vo_w32_composition_size(ctx->vo);
    else
        vo_w32_config(ctx->vo);
    return resize(ctx);
}

// VOCTRL_GET_PAUSED_REFRESH, asked by the VO loop on every idle iteration
// while paused (see mp_d3d12_pause_refresh()). The window state comes from the
// windowing backend's atomics, so this costs no GUI-thread round trip.
static bool pause_refresh_wanted(struct ra_ctx *ctx, int *events)
{
    struct priv *p = ctx->priv;
    m_config_cache_update(p->opts_cache);
    bool window = !ctx->opts.composition;
    bool focused = false;
    struct voctrl_vrr_range range = {0};
    if (window) {
        if (window_control(ctx, events, VOCTRL_GET_FOCUSED, &focused) < 1)
            focused = false;
        if (window_control(ctx, events, VOCTRL_GET_DISPLAY_VRR_RANGE, &range) < 1)
            range = (struct voctrl_vrr_range){0};
    }
    struct mp_d3d12_pause_refresh_input in = {
        .mode = p->opts->pause_refresh,
        .sync_interval = p->opts->sync_interval,
        .window = window,
        .focused = focused,
        .minimized = ctx->vo->opts->window_minimized,
        .vrr_min_hz = range.min_hz,
        .vrr_max_hz = range.max_hz,
        .vrr_source = range.source,
    };
    bool want = mp_d3d12_pause_refresh(&in);
    if (!p->pause_refresh_logged || want != p->pause_refresh) {
        static const char *const modes[] = {
            [PAUSE_REFRESH_NO] = "no",
            [PAUSE_REFRESH_YES] = "yes",
            [PAUSE_REFRESH_AUTO] = "auto",
        };
        p->pause_refresh_logged = true;
        p->pause_refresh = want;
        MP_VERBOSE(ctx, "D3D12 paused refresh: %s (mode=%s sync_interval=%d "
                   "window=%d focused=%d minimized=%d vrr_range=%.1f-%.1f "
                   "source=%s monitor=%u)\n",
                   want ? "re-presenting every refresh while paused" : "off",
                   in.mode >= 0 && (size_t) in.mode < MP_ARRAY_SIZE(modes)
                       ? modes[in.mode] : "?",
                   in.sync_interval, window, focused, in.minimized,
                   range.min_hz, range.max_hz,
                   mp_edid_vrr_source_name(range.source), range.monitor_id);
    }
    return want;
}

static int control(struct ra_ctx *ctx, int *events, int request, void *arg)
{
    struct priv *p = ctx->priv;
    if (request == VOCTRL_GET_PAUSED_REFRESH) {
        *(bool *)arg = pause_refresh_wanted(ctx, events);
        return VO_TRUE;
    }
    if (request == VOCTRL_RESUME) {
        reset_vsync_statistics(p);
        p->timing_discontinuity = true;
        p->redraw_timing_dirty = false;
        p->vrr.pacer = (struct mp_d3d12_vrr_pacer){0};
        p->vrr.scanout = (struct mp_d3d12_vrr_scanout){0};
        p->vrr.last_slot_valid = false;
        p->vrr.have_reported_slot = false;
        p->vrr.fixed_last_submit_qpc = 0;
        p->vrr.fixed_nominal_since = 0;
        return VO_TRUE;
    }
    if (request == VOCTRL_REDRAW) {
        p->redraw_timing_dirty = true;
        return VO_TRUE;
    }
    int ret = ctx->opts.composition
            ? VO_TRUE
            : window_control(ctx, events, request, arg);
    if (request == VOCTRL_GET_DISPLAY_FPS && !ctx->opts.composition) {
        // Always let the windowing backend answer first: this VOCTRL is the
        // only place the *physical* refresh rate arrives, and while VRR is
        // engaged the value we hand back replaces it everywhere else in the
        // player (vo.c caches it as the reported display rate). Without this
        // the state machine could never notice the window moving to a
        // display with a different refresh rate, and the vsync estimator
        // would have to sanity-check the panel against our declared grid.
        if (ret == VO_TRUE && *(double *)arg > 0)
            p->vrr.real_display_rate = *(double *)arg;
        update_dynamic_info(ctx);
        // While VRR presentation is engaged, the swapchain declares its
        // target rate as the display rate: the scheduler's nominal grid
        // switches to the target immediately, so each video frame occupies m
        // whole vsync slots and the panel refreshes at exactly the declared
        // rate. Disengaging restores the real reported rate.
        if (p->vrr.active) {
            *(double *)arg = p->vrr.target;
            ret = VO_TRUE;
        } else if (p->vrr.fixed_rate > 0) {
            // Keep synchronized Present(1) during the settling bridge or on an
            // exact reduced whole-vblank divisor (e.g. 120 Hz on 240 Hz).
            *(double *)arg = p->vrr.fixed_rate;
            ret = VO_TRUE;
        }
    }
    if (*events & VO_EVENT_RESIZE)
        resize(ctx);
    // A monitor move also delivers VO_EVENT_WIN_STATE. The next physical-rate
    // query updates real_display_rate, and update_vrr_state() performs the
    // full disengage if the new display differs from the engage-time rate.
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

    // The VO object outlives this context on a gpu-context switch, and a
    // stale flag would keep the renderer's interpolation suppressed.
    vo_set_vrr_active(ctx->vo, false);

    mp_d3d12_vrr_report_destroy(p->vrr.report);
    p->vrr.report = NULL;
    mp_d3d12_vrr_events_destroy(p->vrr.events);
    p->vrr.events = NULL;
    mp_msg_log_buffer_destroy(p->vrr.report_log);
    p->vrr.report_log = NULL;
    mp_d3d12_vblank_destroy(p->vrr.vblank);
    p->vrr.vblank = NULL;
    if (p->vrr.timer)
        CloseHandle(p->vrr.timer);
    p->vrr.timer = NULL;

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
    mp_dxgi_deadline_reset(&p->fixed_deadline);
    p->last_deadline_fallback_log = INT64_MIN;
    p->vrr.reporting = p->opts->vrr_report;
    if (p->vrr.reporting) {
        p->vrr.report_log = mp_msg_log_buffer_new(ctx->global, 5000, MSGL_V, NULL,
                                                  NULL);
        wchar_t dir[MAX_PATH], path[MAX_PATH + 80];
        vrr_report_dir(dir);
        swprintf(path, MP_ARRAY_SIZE(path), L"%ls\\vrr-events.log", dir);
        p->vrr.events = mp_d3d12_vrr_events_create(path);
        MP_INFO(ctx, "D3D12 VRR: reports are enabled, and written to the folder of "
                "mpv.exe\n");
    }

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

    p->test_display = p->opts->test_display;
    ctx->opts.composition = p->opts->output_mode == 1 && !p->test_display;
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
    // VRR presentation needs the swapchain created with ALLOW_TEARING (the
    // flag cannot be added later); tearing presents themselves remain gated
    // on the option state machine. Interval 0 keeps its explicit opt-in.
    bool want_tearing = p->opts->sync_interval == 0 ||
                        p->opts->vrr_mode != VRR_MODE_NO;
    struct pl_d3d12_swapchain_params params = *pl_d3d12_swapchain_params(
        .width = MPMAX(ctx->vo->dwidth, 1),
        .height = MPMAX(ctx->vo->dheight, 1),
        .window = ctx->opts.composition ? NULL : vo_w32_hwnd(ctx->vo),
        .buffer_count = latency + 1,
        .max_frame_latency = latency,
        .sync_interval = p->opts->sync_interval,
        // DXGI VRR requires a tearing-enabled swapchain. Synchronized
        // display-resample presentation stays on a fixed VBlank clock unless
        // --d3d12-vrr opts in; the per-present mode is decided at runtime.
        .allow_tearing = want_tearing,
        .format = p->opts->output_format,
        .color_space = p->opts->color_space);
    set_output_precision(ctx, &params, auto_output_color_bits(ctx));
    if (p->test_display) {
        params.swapchain = mp_test_swapchain_create(p->public.d3d12,
            &(struct mp_test_swapchain_params) {
                .min_hz = MPMIN(TEST_DISPLAY_MIN_HZ, p->test_display),
                .max_hz = p->test_display,
                .follows = p->opts->test_display_vrr == TEST_VRR_YES,
                .dynamic = p->opts->test_display_dynamic > 0,
                .width = params.width,
                .height = params.height,
                .buffer_count = params.buffer_count,
                .allow_tearing = params.allow_tearing,
                .format = params.format,
            });
        if (!params.swapchain) {
            MP_ERR(ctx, "Could not create the simulated display\n");
            goto error;
        }
        MP_WARN(ctx, "Presenting to a simulated %.3f Hz display, the window stays "
                "empty (--d3d12-test-display)\n", p->test_display);
    }
    p->public.swapchain = pl_d3d12_create_swapchain(p->public.d3d12, &params);
    SAFE_RELEASE(params.swapchain);
    if (!p->public.swapchain)
        goto error;

    p->dxgi_swapchain = pl_d3d12_swapchain_unwrap(p->public.swapchain);
    if (!p->dxgi_swapchain)
        goto error;
    if (ctx->opts.composition)
        vo_w32_swapchain(ctx->vo, p->dxgi_swapchain);

    // DirectComposition swapchains cannot tear, and a wrapped swapchain may
    // not have been created with the flag: derive the real capability from
    // the swapchain that was actually created.
    if (!ctx->opts.composition && want_tearing) {
        DXGI_SWAP_CHAIN_DESC1 desc;
        p->vrr.capable =
            SUCCEEDED(IDXGISwapChain3_GetDesc1(p->dxgi_swapchain, &desc)) &&
            (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
    }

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
