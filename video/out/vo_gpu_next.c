/*
 * Copyright (C) 2021 Niklas Haas
 *
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <sys/stat.h>
#include <time.h>

#include <libplacebo/colorspace.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/options.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/lut.h>

#include "video/out/fg/model.h"
#include "video/out/fg/net.h"
#include "video/out/fg/ops.h"
#include "video/out/fg/synth.h"
#include "video/out/fg/governor.h"
#include <libplacebo/shaders/icc.h>
#include <libplacebo/utils/libav.h>
#include <libplacebo/utils/frame_queue.h>

#include "config.h"
#include "common/common.h"
#include "common/stats.h"
#include "misc/io_utils.h"
#include "options/m_config.h"
#include "options/options.h"
#include "options/path.h"
#include "osdep/io.h"
#include "osdep/threads.h"
#include "stream/stream.h"
#include "sub/draw_bmp.h"
#include "video/fmt-conversion.h"
#include "video/mp_image.h"
#include "video/out/placebo/ra_pl.h"
#include "placebo/utils.h"
#include "gpu/context.h"
#include "gpu/hwdec.h"
#include "gpu/utils.h"
#include "gpu/video.h"
#include "gpu/range_conversion.h"
#include "gpu/video_shaders.h"
#include "sub/osd.h"
#include "video/out/frame_slots.h"
#include "video/out/late_frames.h"
#include "video/out/perfprofiling.h"
#include "gpu_next/context.h"

#if HAVE_GL && defined(PL_HAVE_OPENGL)
#include <libplacebo/opengl.h>
#include "video/out/opengl/ra_gl.h"
#endif

#if HAVE_D3D11 && defined(PL_HAVE_D3D11)
#include <libplacebo/d3d11.h>
#include "video/out/d3d11/ra_d3d11.h"
#include "osdep/windows_utils.h"
#endif


struct osd_entry {
    pl_tex tex;
    struct pl_overlay_part *parts;
    int num_parts;
    // State of the last successfully uploaded texture. Used to skip
    // re-uploading unchanged OSD atlases on every rendered frame.
    int change_id;
};

struct osd_state {
    struct osd_entry entries[MAX_OSD_PARTS];
    struct pl_overlay *overlays;
    int num_overlays;
};

struct scaler_params {
    struct pl_filter_config config;
};

struct user_hook {
    char *path;
    const struct pl_hook *hook;
};

struct user_lut {
    char *opt;
    char *path;
    int type;
    struct pl_custom_lut *lut;
};

struct frame_info {
    int count;
    struct pl_dispatch_info info[VO_PASS_PERF_MAX];
};

struct cache {
    struct mp_log *log;
    struct mpv_global *global;
    char *dir;
    const char *name;
    size_t size_limit;
    pl_cache cache;
};

// Mapping state of single hwdec frame.
struct hwdec_slot {
    struct ra_hwdec_mapper *mapper;
    struct timer_pool *timer;
    struct mp_pass_perf perf;
    struct mp_image *owner;   // queue entry image that owns the mapping
    bool acquired;            // between acquire and release of a render pass
    pl_tex tex[4];            // plane textures of the current mapping
};

struct priv {
    struct mp_log *log;
    struct mpv_global *global;
    struct stats_ctx *stats;
    struct ra_ctx *ra_ctx;
    struct gpu_ctx *context;
    struct ra_hwdec_ctx hwdec_ctx;
    struct hwdec_slot hwdec;
    struct hwdec_slot el_hwdec;
    struct timer_pool *sw_upload_timer;
    struct mp_pass_perf sw_upload_perf;

    // Allocated DR buffers
    mp_mutex dr_lock;
    pl_buf *dr_buffers;
    int num_dr_buffers;

    pl_log pllog;
    pl_gpu gpu;
    pl_renderer rr;
    pl_queue queue;
    pl_swapchain sw;
    pl_fmt osd_fmt[SUBBITMAP_COUNT];
    pl_tex *sub_tex;
    int num_sub_tex;

    struct mp_rect src, dst;
    struct mp_osd_res osd_res;
    struct osd_state osd_state;

    uint64_t last_id;
    uint64_t osd_sync;
    double last_pts;
    bool is_interpolated;
    bool want_reset;
    bool want_seek_reset;
    bool flush_cache;
    bool flush_peak;
    bool frame_pending;
    bool frame_skipped_swap;
    bool frame_refused;     // the backend did not want the frame to be drawn
    double flip_vsync;      // refresh interval of the drawn frame, 0 if not synced
    int64_t last_flip;      // when the last flip was done
    bool paused;
    int last_ref_white;
    int last_srgb_power22;
    bool vrr_interp_logged;     // vrr_interp_state below has been logged
    bool vrr_interp_state;      // last logged value of vo_get_vrr_active()

    // Source frames pushed to the queue but not yet pre-rendered into the
    // renderer's frame cache. Entries survive across a flip (PRE now, POST on
    // the next one), while the queue is free to discard its own copy at any
    // point in between - a frame pushed with a PTS that is already behind the
    // mix window is culled by the very next pl_queue_update. Each entry
    // therefore holds its own mp_image reference (with its own frame_priv, so
    // it does not depend on the queue's talloc tree) and retires it itself.
    struct pending_prepare {
        struct mp_image *mpi; // owned reference, NULL once retired/failed
        uint64_t queue_signature; // stable queue identity, before OSD mixing
        uint64_t signature;
        uint64_t frame_id; // see vo_frame.frame_id
        struct pl_frame frame; // metadata map reused by PRE and POST
        bool mapped;
        bool pre_done; // PRE phase rendered; POST still pending
    } pending_prepare[4];
    int num_pending_prepare;

    // Snapshot of the last render's target geometry/colorspace and render
    // parameters, used by the ahead-of-time frame prepare in flip_page.
    struct pl_frame prep_target;
    struct pl_render_params prep_params;
    float prep_vsync_duration;
    bool prep_split_phases;
    bool prep_valid;
    struct mp_late_frames late_frames;
    int late_shown, late_dropped; // since late_log_time
    int64_t late_log_time;
    bool warmup_pending; // warm the render pipeline before the first present

    pl_options pars;
    struct m_config_cache *opts_cache;
    struct m_config_cache *next_opts_cache;
    struct gl_next_opts *next_opts;
    struct cache shader_cache, icc_cache;
    struct mp_csp_equalizer_state *video_eq;
    struct scaler_params scalers[SCALER_COUNT];
    const struct pl_hook **hooks; // storage for `params.hooks`
    enum pl_color_levels output_levels;

    struct pl_icc_params icc_params;
    char *icc_path;
    pl_icc_object icc_profile;
    // Output state of the last drawn frame, see update_output_state().
    bool hdr_output;   // the target is encoded as PQ/scRGB
    bool icc_active;   // the display profile is applied to the target
    bool icc_hdr_warned;
    // The display profile programs a hardware transfer LUT, which corrects
    // the desktop's SDR response for everything on screen. See
    // icc_has_display_lut().
    bool icc_display_lut;
    // Last announced SDR source -> output transfer mapping, so that the log
    // line fires on change instead of on every frame.
    enum pl_color_transfer sdr_src_trc, sdr_dst_trc;

    // Cached shaders, preserved across options updates
    struct user_hook *user_hooks;
    int num_user_hooks;

    // Frame generation. `fg_dp` is deliberately separate from the renderer's
    // own dispatch: the synth callback runs inside a renderer pass, and
    // `rr->dp` has its info callback pointed at that pass.
    pl_dispatch fg_dp;
    pl_timer fg_timer;
    struct pl_frame_synth fg_synth;
    // Tensor op context for the learned synthesizer. Created when frame
    // generation is first enabled; its constructor self-tests the compute path
    // so a backend that cannot run it fails loudly at that point instead of
    // producing a subtly wrong picture later.
    struct fg_ops *fg_ops;
    struct fg_model *fg_model;
    struct bstr fg_model_blob;
    struct fg_synth *fg_rife;
    struct fg_governor fg_governor;
    char *fg_model_path;
    char *fg_ort_runtime_path;
    int fg_backend;
    bool fg_backend_valid;
    bool fg_ops_tried;
    uint64_t fg_config;
    uint64_t fg_pending_gpu_ns;
    unsigned fg_pending_gpu_samples;
    // Snapshot for property/stats readers. Written on the VO thread from
    // fg_synth_info(), read from the player thread via VOCTRL_GET_FRAME_GEN_STATUS.
    mp_mutex fg_st_lock;
    struct voctrl_frame_gen_status fg_st;
    // Rate-limited activity report. A silent fall back to presenting real
    // frames looks exactly like working playback, so the count has to be
    // observable - "0 synthesized" is the signature of a broken timestep.
    uint64_t fg_vsync;
    int64_t fg_report_time;
    unsigned fg_count;
    uint64_t fg_gpu_ns;
    unsigned fg_gpu_samples;

    // Performance data of last frame
    struct frame_info perf_fresh;
    struct frame_info perf_redraw;

    struct mp_image_params target_params;
};

static void update_render_options(struct vo *vo);
static void update_lut(struct priv *p, struct user_lut *lut);
static void fg_runtime_destroy(struct priv *p);
static void fg_run_benchmark(struct vo *vo, const char *spec);

static uint64_t fg_bump_config(struct priv *p)
{
    // Zero means "unspecified" in libplacebo, so skip it on wraparound.
    if (!++p->fg_config)
        p->fg_config++;
    return p->fg_config;
}

// --frame-gen: how intermediate frames are generated. Frame generation
// replaces `--interpolation` rather than stacking on it - it synthesizes an
// image for the exact source timestamp each vsync asks for, so there is
// nothing left for a temporal filter to smooth over.
enum {
    FRAME_GEN_OFF = 0,
    FRAME_GEN_BLEND, // linear blend; reference path, no network involved
    FRAME_GEN_RIFE,  // RIFE 4.25 learned arbitrary-timestep interpolation
};

struct gl_next_opts {
    struct pl_tone_map_constants tone_constants;
    bool delayed_peak;
    int sub_hdr_peak;
    int image_subs_hdr_peak;
    int border_background;
    float background_blur_radius;
    float corner_rounding;
    bool inter_preserve;
    int frame_gen;
    int frame_gen_backend;
    float frame_gen_threshold;
    float frame_gen_max_ratio;
    float frame_gen_flow_scale;
    int frame_gen_flow_div;
    bool frame_gen_governor;
    float frame_gen_budget;
    char *frame_gen_model;
    char *frame_gen_ort_runtime;
    char *frame_gen_validate;
    char *frame_gen_benchmark;
    struct user_lut lut;
    struct user_lut image_lut;
    struct user_lut target_lut;
    int target_hint;
    int target_hint_mode;
    bool target_hint_strict;
    char **raw_opts;
};

const struct m_opt_choice_alternatives lut_types[] = {
    {"auto",        PL_LUT_UNKNOWN},
    {"native",      PL_LUT_NATIVE},
    {"normalized",  PL_LUT_NORMALIZED},
    {"conversion",  PL_LUT_CONVERSION},
    {0}
};

#define OPT_BASE_STRUCT struct gl_next_opts
const struct m_sub_options gl_next_conf = {
    .opts = (const struct m_option[]) {
        {"tone-mapping-knee-adaptation", OPT_FLOAT(tone_constants.knee_adaptation), M_RANGE(0, 1)},
        {"tone-mapping-knee-minimum", OPT_FLOAT(tone_constants.knee_minimum), M_RANGE(0, 0.5)},
        {"tone-mapping-knee-maximum", OPT_FLOAT(tone_constants.knee_maximum), M_RANGE(0.5, 1)},
        {"tone-mapping-knee-default", OPT_FLOAT(tone_constants.knee_default), M_RANGE(0, 1)},
        {"tone-mapping-knee-offset", OPT_FLOAT(tone_constants.knee_offset), M_RANGE(0.5, 2)},
        {"tone-mapping-slope-tuning", OPT_FLOAT(tone_constants.slope_tuning), M_RANGE(0, 10)},
        {"tone-mapping-slope-offset", OPT_FLOAT(tone_constants.slope_offset), M_RANGE(0, 1)},
        {"tone-mapping-spline-contrast", OPT_FLOAT(tone_constants.spline_contrast), M_RANGE(0, 1.5)},
        {"tone-mapping-reinhard-contrast", OPT_FLOAT(tone_constants.reinhard_contrast), M_RANGE(0, 1)},
        {"tone-mapping-linear-knee", OPT_FLOAT(tone_constants.linear_knee), M_RANGE(0, 1)},
        {"tone-mapping-exposure", OPT_FLOAT(tone_constants.exposure), M_RANGE(0, 10)},
        {"sub-hdr-peak", OPT_CHOICE(sub_hdr_peak, {"auto", 0}, {"sdr", PL_COLOR_SDR_WHITE}),
            M_RANGE(10, 10000)},
        {"image-subs-hdr-peak", OPT_CHOICE(image_subs_hdr_peak, {"sdr", PL_COLOR_SDR_WHITE},
            {"video", -1}, {"video-static", -2}, {"video-dynamic", -3}),  M_RANGE(10, 10000)},
        {"allow-delayed-peak-detect", OPT_BOOL(delayed_peak)},
        {"border-background", OPT_CHOICE(border_background,
            {"none",  BACKGROUND_NONE},
            {"color", BACKGROUND_COLOR},
            {"tiles", BACKGROUND_TILES}
            ,{"blur", BACKGROUND_BLUR})},
        {"background-blur-radius", OPT_FLOAT(background_blur_radius)},
        {"corner-rounding", OPT_FLOAT(corner_rounding), M_RANGE(0, 1)},
        {"interpolation-preserve", OPT_BOOL(inter_preserve)},
        {"frame-gen", OPT_CHOICE(frame_gen,
            {"no", FRAME_GEN_OFF},
            {"blend", FRAME_GEN_BLEND},
            {"rife", FRAME_GEN_RIFE})},
        {"frame-gen-backend", OPT_CHOICE(frame_gen_backend,
            {"auto", FG_BACKEND_AUTO},
            {"shader", FG_BACKEND_SHADER},
            {"directml", FG_BACKEND_DIRECTML},
            {"ort-dml", FG_BACKEND_ORT_DML},
            {"ffx", FG_BACKEND_FFX},
            {"nvidia-fp4", FG_BACKEND_NVIDIA_FP4})},
        {"frame-gen-threshold", OPT_FLOAT(frame_gen_threshold), M_RANGE(0, 0.5)},
        {"frame-gen-max-ratio", OPT_FLOAT(frame_gen_max_ratio), M_RANGE(1, 8)},
        {"frame-gen-flow-scale", OPT_FLOAT(frame_gen_flow_scale),
            M_RANGE(0.125, 1)},
        {"frame-gen-flow-div", OPT_CHOICE(frame_gen_flow_div,
            {"1", 1}, {"2", 2}, {"4", 4})},
        {"frame-gen-governor", OPT_BOOL(frame_gen_governor)},
        {"frame-gen-budget", OPT_FLOAT(frame_gen_budget), M_RANGE(0.1, 0.9)},
        {"frame-gen-model", OPT_STRING(frame_gen_model), .flags = M_OPT_FILE},
        {"frame-gen-ort-runtime", OPT_STRING(frame_gen_ort_runtime),
            .flags = M_OPT_FILE},
        {"frame-gen-validate", OPT_STRING(frame_gen_validate),
            .flags = M_OPT_FILE},
        {"frame-gen-benchmark", OPT_STRING(frame_gen_benchmark)},
        {"lut", OPT_STRING(lut.opt), .flags = M_OPT_FILE},
        {"lut-type", OPT_CHOICE_C(lut.type, lut_types)},
        {"image-lut", OPT_STRING(image_lut.opt), .flags = M_OPT_FILE},
        {"image-lut-type", OPT_CHOICE_C(image_lut.type, lut_types)},
        {"target-lut", OPT_STRING(target_lut.opt), .flags = M_OPT_FILE},
        {"target-colorspace-hint", OPT_CHOICE(target_hint, {"auto", -1}, {"no", 0}, {"yes", 1})},
        {"target-colorspace-hint-mode", OPT_CHOICE(target_hint_mode, {"target", 0}, {"source", 1}, {"source-dynamic", 2})},
        {"target-colorspace-hint-strict", OPT_BOOL(target_hint_strict)},
        // No `target-lut-type` because we don't support non-RGB targets
        {"libplacebo-opts", OPT_KEYVALUELIST(raw_opts)},
        {0},
    },
    .defaults = &(struct gl_next_opts) {
        .tone_constants = { PL_TONE_MAP_CONSTANTS },
        .border_background = BACKGROUND_COLOR,
        .background_blur_radius = 16.0f,
        .inter_preserve = true,
        .frame_gen = FRAME_GEN_OFF,
        .frame_gen_backend = FG_BACKEND_SHADER,
        .frame_gen_threshold = 0.01f,
        .frame_gen_max_ratio = 3.0f,
        .frame_gen_flow_scale = 1.0f,
        .frame_gen_flow_div = 1,
        .frame_gen_governor = true,
        .frame_gen_budget = 0.5f,
        .image_subs_hdr_peak = 1000,
        .target_hint = -1,
        .target_hint_strict = true,
    },
    .size = sizeof(struct gl_next_opts),
    .change_flags = UPDATE_VIDEO,
};

static pl_buf get_dr_buf(struct priv *p, const uint8_t *ptr)
{
    mp_mutex_lock(&p->dr_lock);

    for (int i = 0; i < p->num_dr_buffers; i++) {
        pl_buf buf = p->dr_buffers[i];
        if (ptr >= buf->data && ptr < buf->data + buf->params.size) {
            mp_mutex_unlock(&p->dr_lock);
            return buf;
        }
    }

    mp_mutex_unlock(&p->dr_lock);
    return NULL;
}

static void free_dr_buf(void *opaque, uint8_t *data)
{
    struct priv *p = opaque;
    mp_mutex_lock(&p->dr_lock);

    for (int i = 0; i < p->num_dr_buffers; i++) {
        if (p->dr_buffers[i]->data == data) {
            pl_buf_destroy(p->gpu, &p->dr_buffers[i]);
            MP_TARRAY_REMOVE_AT(p->dr_buffers, p->num_dr_buffers, i);
            mp_mutex_unlock(&p->dr_lock);
            return;
        }
    }

    MP_ASSERT_UNREACHABLE();
}

static struct mp_image *get_image(struct vo *vo, int imgfmt, int w, int h,
                                  int stride_align, int flags)
{
    struct priv *p = vo->priv;
    pl_gpu gpu = p->gpu;
    if (!gpu->limits.thread_safe || !gpu->limits.max_mapped_size)
        return NULL;

    if ((flags & VO_DR_FLAG_HOST_CACHED) && !gpu->limits.host_cached)
        return NULL;

    stride_align = mp_lcm(stride_align, gpu->limits.align_tex_xfer_pitch);
    stride_align = mp_lcm(stride_align, gpu->limits.align_tex_xfer_offset);
    int size = mp_image_get_alloc_size(imgfmt, w, h, stride_align);
    if (size < 0)
        return NULL;

    pl_buf buf = pl_buf_create(gpu, &(struct pl_buf_params) {
        .memory_type = PL_BUF_MEM_HOST,
        .host_mapped = true,
        .size = size + stride_align,
    });

    if (!buf)
        return NULL;

    struct mp_image *mpi = mp_image_from_buffer(imgfmt, w, h, stride_align,
                                                buf->data, buf->params.size,
                                                p, free_dr_buf);
    if (!mpi) {
        pl_buf_destroy(gpu, &buf);
        return NULL;
    }

    mp_mutex_lock(&p->dr_lock);
    MP_TARRAY_APPEND(p, p->dr_buffers, p->num_dr_buffers, buf);
    mp_mutex_unlock(&p->dr_lock);

    return mpi;
}

static bool upload_overlay_tex(struct vo *vo, struct osd_entry *entry,
                               const struct sub_bitmaps *item)
{
    struct priv *p = vo->priv;
    pl_fmt tex_fmt = p->osd_fmt[item->format];
    if (!entry->tex)
        MP_TARRAY_POP(p->sub_tex, p->num_sub_tex, &entry->tex);
    // pl_tex_recreate() invalidates the texture even when it keeps it, so
    // only call it when the size or format has to change. Textures only
    // ever grow, so a size mismatch means the texture is too small.
    pl_tex tex = entry->tex;
    if (!tex || tex->params.w < item->packed_w ||
        tex->params.h < item->packed_h || tex->params.format != tex_fmt)
    {
        entry->change_id = 0;
        bool ok = pl_tex_recreate(p->gpu, &entry->tex, &(struct pl_tex_params) {
            .format = tex_fmt,
            .w = MPMAX(item->packed_w, tex ? tex->params.w : 0),
            .h = MPMAX(item->packed_h, tex ? tex->params.h : 0),
            .host_writable = true,
            .sampleable = true,
        });
        if (!ok) {
            MP_ERR(vo, "Failed recreating OSD texture!\n");
            return false;
        }
    }
    if (entry->change_id == item->change_id)
        return true;
    struct pl_tex_transfer_params upload_params = {
        .tex        = entry->tex,
        .rc         = { .x1 = item->packed_w, .y1 = item->packed_h, },
        .row_pitch  = item->packed->stride[0],
        .ptr        = item->packed->planes[0],
    };
    // Keep the image alive until it's fully read.
    if (p->gpu->limits.callbacks) {
        upload_params.callback = talloc_free;
        upload_params.priv = mp_image_new_ref(item->packed);
    }
    if (!pl_tex_upload(p->gpu, &upload_params)) {
        MP_ERR(vo, "Failed uploading OSD texture!\n");
        talloc_free(upload_params.priv);
        entry->change_id = 0;
        return false;
    }
    entry->change_id = item->change_id;
    return true;
}

// Duplicate overlay parts for each eye in stereo 3D modes
static void dup_stereo_parts(struct priv *p, struct osd_entry *entry, int start,
                             struct mp_osd_res res, const int div[2])
{
    int num_eye_parts = entry->num_parts - start;
    for (int x = 0; x < div[0]; x++) {
        for (int y = 0; y < div[1]; y++) {
            if (x == 0 && y == 0)
                continue;
            float off_x = res.w * x;
            float off_y = res.h * y;
            for (int i = 0; i < num_eye_parts; i++) {
                struct pl_overlay_part duped = entry->parts[start + i];
                duped.dst.x0 += off_x;
                duped.dst.x1 += off_x;
                duped.dst.y0 += off_y;
                duped.dst.y1 += off_y;
                MP_TARRAY_APPEND(p, entry->parts, entry->num_parts, duped);
            }
        }
    }
}

static struct pl_color_space bgra_overlay_color(struct priv *p,
                                                const struct sub_bitmaps *item,
                                                const struct sub_bitmap *b,
                                                const struct mp_image *src,
                                                float ref_luma)
{
    struct pl_color_space color = pl_color_space_srgb;

    if (src && (item->video_color_space || b->bgra.video_color_space)) {
        // Muxed image subtitles and overlays tagged with video_colorspace
        // are in the video's colorspace
        color = src->params.color;
        if (pl_color_transfer_is_hdr(color.transfer)) {
            // Don't apply `image_subs_hdr_peak` for overlays.
            if (!b->bgra.video_color_space) {
                bool use_static = p->next_opts->image_subs_hdr_peak == -2;
                if (use_static || p->next_opts->image_subs_hdr_peak == -3) {
                    float max;
                    pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
                        .color      = &color,
                        .metadata   = use_static ? PL_HDR_METADATA_HDR10 : PL_HDR_METADATA_ANY,
                        .scaling    = PL_HDR_NITS,
                        .out_max    = &max,
                    ));
                    color.hdr = (struct pl_hdr_metadata) {
                        .max_luma = max,
                    };
                } else if (p->next_opts->image_subs_hdr_peak != -1) {
                    color.hdr = (struct pl_hdr_metadata) {
                        .max_luma = p->next_opts->image_subs_hdr_peak,
                    };
                }
            }
        } else if (ref_luma) {
            color.hdr.max_luma = ref_luma;
        }
    } else {
        // sRGB, unless tagged explicitly
        if (b->bgra.primaries)
            color.primaries = b->bgra.primaries;
        if (b->bgra.transfer)
            color.transfer = b->bgra.transfer;
        if (!pl_color_transfer_is_hdr(color.transfer) && ref_luma)
            color.hdr.max_luma = ref_luma;
    }

    // Explicit luminance peak overrides every other metadata
    if (b->bgra.max_luma) {
        color.hdr = (struct pl_hdr_metadata) {
            .max_luma = b->bgra.max_luma,
        };
    }

    return color;
}

static struct pl_color_space libass_overlay_color(struct priv *p,
                                                  const struct sub_bitmaps *item,
                                                  const struct mp_image *src,
                                                  float ref_luma)
{
    struct pl_color_space color = pl_color_space_srgb;

    if (src && item->video_color_space && !pl_color_transfer_is_hdr(src->params.color.transfer))
        color = src->params.color;
    if (src && pl_color_transfer_is_hdr(src->params.color.transfer) &&
        p->next_opts->sub_hdr_peak)
    {
        color.hdr = (struct pl_hdr_metadata) {
            .max_luma = p->next_opts->sub_hdr_peak,
        };
    } else if (ref_luma && !pl_color_transfer_is_hdr(color.transfer)) {
        color.hdr.max_luma = ref_luma;
    }

    return color;
}

static void add_run_overlay(struct priv *p, struct osd_state *state,
                            const struct osd_entry *entry,
                            const struct sub_bitmaps *item,
                            const struct pl_color_space *color, int start,
                            enum pl_overlay_coords coords)
{
    MP_TARRAY_GROW(p, state->overlays, state->num_overlays);
    struct pl_overlay *ol = &state->overlays[state->num_overlays++];
    *ol = (struct pl_overlay) {
        .tex = entry->tex,
        .parts = entry->parts + start,
        .num_parts = entry->num_parts - start,
        .color = *color,
        .coords = coords,
    };

    switch (item->format) {
    case SUBBITMAP_BGRA:
        ol->mode = PL_OVERLAY_NORMAL;
        ol->repr.alpha = PL_ALPHA_PREMULTIPLIED;
        break;
    case SUBBITMAP_LIBASS:
        ol->mode = PL_OVERLAY_MONOCHROME;
        ol->repr.alpha = PL_ALPHA_INDEPENDENT;
        break;
    }
}

// Whether SDR content should be rendered as-is, i.e. without converting its
// tagged transfer function to the one of the display. See --sdr-adjust-gamma.
static bool sdr_render_as_is(const struct gl_video_opts *opts)
{
    return (opts->sdr_adjust_gamma == 0 && opts->target_trc == PL_COLOR_TRC_UNKNOWN) ||
           opts->sdr_adjust_gamma == -1;
}

// The transfer function an SDR source has to be decoded with, given what the
// output actually does with the values afterwards. Two cases need it, both
// only while rendering as-is (see --sdr-adjust-gamma), and both return
// PL_COLOR_TRC_UNKNOWN when `src_trc` must be kept:
//
// 1. An ICC profile attached to the target takes over the output encode: the
//    renderer overrides the target transfer with the one detected in the
//    profile and encodes through the profile's own tone curve (3DLUT). The
//    --sdr-adjust-gamma target override, which pins the target to the source's
//    transfer, is therefore ineffective as soon as a profile is loaded, and
//    SDR content always ends up converted from its tagged curve to the
//    display's calibrated one (e.g. bt.1886 -> piecewise sRGB, which darkens
//    mid-tones). Decoding with the profile's transfer makes the ICC encode
//    round-trip the tone curve, so only the profile's gamut and grayscale
//    calibration remain.
//
// 2. An HDR target (Windows in HDR mode) has no passthrough at all: the values
//    must be converted into PQ/scRGB, so *some* curve is applied no matter
//    what, and the tagged one is not automatically the right choice. bt.1886
//    (effectively 2.4) reproduces the tag but is darker than the same file in
//    SDR mode, where the values reach a ~2.2 desktop panel untouched, and
//    darker than every other application's SDR content, which Windows
//    converts assuming piecewise sRGB (which is in turn brighter than 2.2).
//    --sdr-in-hdr-transfer picks the curve: 2.2 unless the display pipeline
//    itself corrects the desktop's SDR response, so that switching the desktop
//    between SDR and HDR does not change how a file looks. Its `keep` value,
//    like --sdr-adjust-gamma=yes, restores the colorimetric conversion from
//    the tagged curve.
static enum pl_color_transfer sdr_source_transfer(struct priv *p,
                                                  enum pl_color_transfer src_trc)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    if (!sdr_render_as_is(opts))
        return PL_COLOR_TRC_UNKNOWN;

    switch (src_trc) {
    case PL_COLOR_TRC_BT_1886:
    case PL_COLOR_TRC_GAMMA22:
    case PL_COLOR_TRC_SRGB:
        break;
    default:
        // HDR sources must keep their transfer so that tone mapping runs, and
        // unambiguous SDR curves are left to the colorimetric conversion.
        return PL_COLOR_TRC_UNKNOWN;
    }

    enum pl_color_transfer dst_trc = PL_COLOR_TRC_UNKNOWN;
    const char *reason = NULL;
    if (p->hdr_output) {
        int mode = opts->sdr_in_hdr_transfer;
        if (mode == SDR_IN_HDR_AUTO) {
            // A display LUT profile already re-maps the desktop's SDR curve
            // for everything on screen, and does so assuming Windows' sRGB
            // encode - so match that and let the hardware do the conversion
            // once. Without one, nothing corrects anything and 2.2 is the
            // curve the same file gets on an SDR desktop.
            mode = p->icc_display_lut ? SDR_IN_HDR_SRGB : SDR_IN_HDR_GAMMA22;
        }
        switch (mode) {
        case SDR_IN_HDR_SRGB:   dst_trc = PL_COLOR_TRC_SRGB; break;
        case SDR_IN_HDR_KEEP:   return PL_COLOR_TRC_UNKNOWN;
        default:                dst_trc = PL_COLOR_TRC_GAMMA22; break;
        }
        reason = "on the HDR desktop";
    } else if (p->icc_active) {
        dst_trc = p->icc_profile->csp.transfer;
        reason = "on the profiled display";
        switch (dst_trc) {
        case PL_COLOR_TRC_SRGB:
        case PL_COLOR_TRC_GAMMA22:
        case PL_COLOR_TRC_GAMMA24:
        case PL_COLOR_TRC_BT_1886:
            break;
        default:
            // Only the ambiguous "SDR desktop" curves get this treatment. A
            // profile reporting anything else (DCI 2.6, an old 1.8
            // calibration, ST428, an HDR curve) describes a display that is
            // deliberately not a normal desktop, and there the colorimetric
            // conversion is the better answer. A curve matching no known
            // transfer function at all (PL_COLOR_TRC_UNKNOWN) cannot be
            // expressed as a source transfer.
            return PL_COLOR_TRC_UNKNOWN;
        }
    }

    if (!dst_trc || dst_trc == src_trc)
        return PL_COLOR_TRC_UNKNOWN;

    if (p->sdr_src_trc != src_trc || p->sdr_dst_trc != dst_trc) {
        p->sdr_src_trc = src_trc;
        p->sdr_dst_trc = dst_trc;
        MP_VERBOSE(p, "Rendering SDR as-is %s: decoding %s sources as %s.\n",
                   reason, pl_color_transfer_name(src_trc),
                   pl_color_transfer_name(dst_trc));
    }

    return dst_trc;
}

// Record what the output does with the frames, so that the source-side
// reinterpretation above and the profile attachment stay consistent for every
// consumer (draw, ahead-of-time prepare, screenshots, overlays). Called from
// the draw path with the real swapchain target.
static void update_output_state(struct priv *p,
                                const struct pl_color_space *target_color)
{
    bool hdr_output = pl_color_transfer_is_hdr(target_color->transfer);
    // The display profile describes how the panel responds to SDR values. An
    // HDR target is encoded as PQ/scRGB instead, where that response is
    // neither used nor meaningful: attaching the profile there would make the
    // renderer encode SDR through the profile's tone curve and hand the result
    // to a PQ swapchain. Drop it while the output is HDR.
    bool icc_active = p->icc_profile && !hdr_output;
    if (hdr_output && p->icc_profile && p->icc_path && !p->icc_hdr_warned) {
        p->icc_hdr_warned = true;
        MP_WARN(p, "Ignoring the ICC profile: the output is HDR, where the "
                "profile's SDR response does not apply.\n");
    }
    if (!hdr_output)
        p->icc_hdr_warned = false;

    if (p->hdr_output == hdr_output && p->icc_active == icc_active)
        return;

    p->hdr_output = hdr_output;
    p->icc_active = icc_active;
    p->prep_valid = false;
    // Queued and cached frames were mapped for the previous output.
    p->flush_cache = true;
    p->sdr_src_trc = p->sdr_dst_trc = PL_COLOR_TRC_UNKNOWN;
    MP_VERBOSE(p, "Output state: %s target, display profile %s.\n",
               hdr_output ? "HDR" : "SDR",
               icc_active ? "applied" : (p->icc_profile ? "dropped" : "none"));
}

// `remap_sdr` tells whether the frame these overlays are composited into is
// the real output target, so that overlays inheriting the video's color space
// follow the same SDR reinterpretation as the video itself.
static void update_overlays(struct vo *vo, struct mp_osd_res res,
                            int flags, enum pl_overlay_coords coords,
                            struct osd_state *state, struct pl_frame *frame,
                            struct mp_image *src, int stereo_mode, float ref_luma,
                            bool remap_sdr)
{
    struct priv *p = vo->priv;
    double pts = src ? src->pts : 0;
    int div[2];
    mp_get_3d_side_by_side(stereo_mode, div);
    res.w /= div[0];
    res.h /= div[1];
    struct sub_bitmap_list *subs = osd_render(vo->osd, res, pts, flags, mp_draw_sub_formats);

    state->num_overlays = 0;

    for (int n = 0; n < subs->num_items; n++) {
        const struct sub_bitmaps *item = subs->items[n];
        if (!item->num_parts || !item->packed)
            continue;
        struct osd_entry *entry = &state->entries[item->render_index];
        if (!upload_overlay_tex(vo, entry, item))
            break;

        MP_TARRAY_GROW(p, entry->parts, item->num_parts * div[0] * div[1]);
        entry->num_parts = 0;
        struct pl_color_space color = {0};
        int start = -1;
        for (int i = 0; i < item->num_parts; i++) {
            const struct sub_bitmap *b = &item->parts[i];
            if (b->dw == 0 || b->dh == 0)
                continue;
            struct pl_color_space part_color = item->format == SUBBITMAP_BGRA
                                    ? bgra_overlay_color(p, item, b, src, ref_luma)
                                    : libass_overlay_color(p, item, src, ref_luma);
            if (remap_sdr && src && (item->format == SUBBITMAP_BGRA || item->video_color_space)) {
                enum pl_color_transfer trc = sdr_source_transfer(p, part_color.transfer);
                if (trc)
                    part_color.transfer = trc;
            }
            // Emit pl_overlay per each distinct colorspace run
            if (start >= 0 && !pl_color_space_equal(&color, &part_color)) {
                dup_stereo_parts(p, entry, start, res, div);
                add_run_overlay(p, state, entry, item, &color, start, coords);
                start = -1;
            }
            if (start < 0) {
                start = entry->num_parts;
                color = part_color;
            }
            struct pl_overlay_part part = {
                .src = { b->src_x, b->src_y, b->src_x + b->w, b->src_y + b->h },
                .dst = { b->x, b->y, b->x + b->dw, b->y + b->dh },
            };
            if (item->format == SUBBITMAP_LIBASS) {
                uint32_t c = b->libass.color;
                part.color[0] = (c >> 24) / 255.0f;
                part.color[1] = ((c >> 16) & 0xFF) / 255.0f;
                part.color[2] = ((c >> 8) & 0xFF) / 255.0f;
                part.color[3] = (255 - (c & 0xFF)) / 255.0f;
            }
            MP_TARRAY_APPEND(p, entry->parts, entry->num_parts, part);
        }
        if (start >= 0) {
            dup_stereo_parts(p, entry, start, res, div);
            add_run_overlay(p, state, entry, item, &color, start, coords);
        }
    }

    frame->overlays = state->overlays;
    frame->num_overlays = state->num_overlays;

    talloc_free(subs);
}

struct frame_priv {
    struct vo *vo;
    struct osd_state subs;
    uint64_t osd_sync;
    struct ra_hwdec *hwdec;
    // Transfer function this frame was mapped with, before any ICC-driven
    // reinterpretation of the queued frame. See sdr_source_transfer().
    enum pl_color_transfer src_trc;
    // Optional Dolby Vision FEL.
    struct ra_hwdec *el_hwdec;
    pl_tex el_tex[4];
    struct pl_frame el_frame;
};

static int plane_data_from_imgfmt(struct pl_plane_data out_data[4],
                                  struct pl_bit_encoding *out_bits,
                                  enum mp_imgfmt imgfmt, bool use_uint)
{
    struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(imgfmt);
    if (!desc.num_planes || !(desc.flags & MP_IMGFLAG_HAS_COMPS))
        return 0;

    if (desc.flags & MP_IMGFLAG_HWACCEL)
        return 0; // HW-accelerated frames need to be mapped differently

    if (!(desc.flags & MP_IMGFLAG_NE))
        return 0; // GPU endianness follows the host's

    if (desc.flags & MP_IMGFLAG_PAL)
        return 0; // Palette formats (currently) not supported in libplacebo

    if ((desc.flags & MP_IMGFLAG_TYPE_FLOAT) && (desc.flags & MP_IMGFLAG_YUV))
        return 0; // Floating-point YUV (currently) unsupported

    bool has_bits = false;
    bool any_padded = false;

    for (int p = 0; p < desc.num_planes; p++) {
        struct pl_plane_data *data = &out_data[p];
        struct mp_imgfmt_comp_desc sorted[MP_NUM_COMPONENTS];
        int num_comps = 0;
        if (desc.bpp[p] % 8)
            return 0; // Pixel size is not byte-aligned

        for (int c = 0; c < mp_imgfmt_desc_get_num_comps(&desc); c++) {
            if (desc.comps[c].plane != p)
                continue;

            data->component_map[num_comps] = c;
            sorted[num_comps] = desc.comps[c];
            num_comps++;

            // Sort components by offset order, while keeping track of the
            // semantic mapping in `data->component_map`
            for (int i = num_comps - 1; i > 0; i--) {
                if (sorted[i].offset >= sorted[i - 1].offset)
                    break;
                MPSWAP(struct mp_imgfmt_comp_desc, sorted[i], sorted[i - 1]);
                MPSWAP(int, data->component_map[i], data->component_map[i - 1]);
            }
        }

        uint64_t total_bits = 0;

        // Fill in the pl_plane_data fields for each component
        memset(data->component_size, 0, sizeof(data->component_size));
        for (int c = 0; c < num_comps; c++) {
            data->component_size[c] = sorted[c].size;
            data->component_pad[c] = sorted[c].offset - total_bits;
            total_bits += data->component_pad[c] + data->component_size[c];
            any_padded |= sorted[c].pad;

            // Ignore bit encoding of alpha channel
            if (!out_bits || data->component_map[c] == PL_CHANNEL_A)
                continue;

            struct pl_bit_encoding bits = {
                .sample_depth = data->component_size[c],
                .color_depth = sorted[c].size - abs(sorted[c].pad),
                .bit_shift = MPMAX(sorted[c].pad, 0),
            };

            if (!has_bits) {
                *out_bits = bits;
                has_bits = true;
            } else {
                if (!pl_bit_encoding_equal(out_bits, &bits)) {
                    // Bit encoding differs between components/planes,
                    // cannot handle this
                    *out_bits = (struct pl_bit_encoding) {0};
                    out_bits = NULL;
                }
            }
        }

        data->pixel_stride = desc.bpp[p] / 8;
        data->type = (desc.flags & MP_IMGFLAG_TYPE_FLOAT)
                            ? PL_FMT_FLOAT
                            : (use_uint ? PL_FMT_UINT : PL_FMT_UNORM);
    }

    if (any_padded && !out_bits)
        return 0; // can't handle padded components without `pl_bit_encoding`

    return desc.num_planes;
}

static void slot_unmap(struct priv *p, struct hwdec_slot *s)
{
    mp_assert(!s->acquired);
    if (!s->mapper)
        return;
    // For RAs not based on ra_pl the plane textures are wrappers we created.
    if (!ra_pl_get(s->mapper->ra)) {
        for (int n = 0; n < MP_ARRAY_SIZE(s->tex); n++)
            pl_tex_destroy(p->gpu, &s->tex[n]);
    }
    memset(s->tex, 0, sizeof(s->tex));
    ra_hwdec_mapper_unmap(s->mapper);
    s->owner = NULL;
}

static bool slot_reconfig(struct priv *p, struct hwdec_slot *s,
                          struct ra_hwdec *hwdec,
                          const struct mp_image_params *par)
{
    if (s->mapper) {
        if (mp_image_params_static_equal(par, &s->mapper->src_params)) {
            s->mapper->src_params.repr.dovi = par->repr.dovi;
            s->mapper->dst_params.repr.dovi = par->repr.dovi;
            s->mapper->src_params.color.hdr = par->color.hdr;
            s->mapper->dst_params.color.hdr = par->color.hdr;
            return true;
        }
        slot_unmap(p, s);
        ra_hwdec_mapper_free(&s->mapper);
        timer_pool_destroy(s->timer);
        s->timer = NULL;
    }

    s->mapper = ra_hwdec_mapper_create(hwdec, par);
    if (!s->mapper) {
        MP_ERR(p, "Initializing texture for hardware decoding failed.\n");
        return false;
    }
    s->timer = timer_pool_create(p->ra_ctx->ra);

    return true;
}

static void slot_uninit(struct priv *p, struct hwdec_slot *s)
{
    slot_unmap(p, s);
    ra_hwdec_mapper_free(&s->mapper);
    timer_pool_destroy(s->timer);
    s->timer = NULL;
}

// The queue dropped this entry. Release the mapping if the entry owns it.
static void slot_release_owner(struct vo *vo, struct hwdec_slot *s,
                               struct mp_image *owner)
{
    struct priv *p = vo->priv;
    // Mappers can keep the decoder's surface pool alive. Once the VO switched
    // to software frames, there is no telling when the next one replaces it.
    bool unused = vo->params && !IMGFMT_IS_HWACCEL(vo->params->imgfmt);
    if (unused && (!s->owner || s->owner == owner)) {
        slot_uninit(p, s);
    } else if (s->owner == owner) {
        slot_unmap(p, s);
    }
}

// For RAs not based on ra_pl, this creates a new pl_tex wrapper.
static pl_tex hwdec_get_tex(struct priv *p, struct ra_hwdec_mapper *mapper, int n)
{
    struct ra_tex *ratex = mapper->tex[n];
    struct ra *ra = mapper->ra;
    if (ra_pl_get(ra))
        return (pl_tex) ratex->priv;

#if HAVE_GL && defined(PL_HAVE_OPENGL)
    if (ra_is_gl(ra) && pl_opengl_get(p->gpu)) {
        struct pl_opengl_wrap_params par = {
            .width = ratex->params.w,
            .height = ratex->params.h,
        };

        ra_gl_get_format(ratex->params.format, &par.iformat,
                         &(GLenum){0}, &(GLenum){0});
        ra_gl_get_raw_tex(ra, ratex, &par.texture, &par.target);
        return pl_opengl_wrap(p->gpu, &par);
    }
#endif

#if HAVE_D3D11 && defined(PL_HAVE_D3D11)
    if (ra_is_d3d11(ra)) {
        int array_slice = 0;
        ID3D11Resource *res = ra_d3d11_get_raw_tex(ra, ratex, &array_slice);
        pl_tex tex = pl_d3d11_wrap(p->gpu, pl_d3d11_wrap_params(
            .tex = res,
            .array_slice = array_slice,
            .fmt = ra_d3d11_get_format(ratex->params.format),
            .w = ratex->params.w,
            .h = ratex->params.h,
        ));
        SAFE_RELEASE(res);
        return tex;
    }
#endif

    MP_ERR(p, "Failed mapping hwdec frame? Open a bug!\n");
    return NULL;
}

// Fill `frame->num_planes` and per-plane component_mapping from an
// hwdec-mapped imgfmt description.
static void setup_hwdec_plane_mapping(struct pl_frame *frame,
                                      const struct mp_imgfmt_desc *desc)
{
    frame->num_planes = desc->num_planes;
    for (int n = 0; n < frame->num_planes; n++) {
        struct pl_plane *plane = &frame->planes[n];
        int *map = plane->component_mapping;
        for (int c = 0; c < mp_imgfmt_desc_get_num_comps(desc); c++) {
            if (desc->comps[c].plane != n)
                continue;
            // Sort by component offset
            uint8_t offset = desc->comps[c].offset;
            int index = plane->components++;
            while (index > 0 && desc->comps[map[index - 1]].offset > offset) {
                map[index] = map[index - 1];
                index--;
            }
            map[index] = c;
        }
    }
}

static bool slot_acquire(struct priv *p, struct hwdec_slot *s,
                         struct mp_image *owner, struct mp_image *mpi,
                         struct pl_frame *frame)
{
    if (s->owner != owner) {
        // With one frame per role acquired at a time the previous owner is
        // not in use and can be evicted. Interlaced sources would break this
        // (prev and next are acquired alongside the image), see hwdec_slot.
        if (s->acquired) {
            MP_ERR(p, "Hardware frame of this role is still in use.\n");
            return false;
        }
        slot_unmap(p, s);

        stats_time_start(p->stats, "hwdec-map");
        timer_pool_start(s->timer);
        int ret = ra_hwdec_mapper_map(s->mapper, mpi);
        timer_pool_stop(s->timer);
        stats_time_end(p->stats, "hwdec-map");
        if (ret < 0) {
            MP_ERR(p, "Mapping hardware decoded surface failed.\n");
            return false;
        }
        s->perf = timer_pool_measure(s->timer);
        s->owner = owner;
    }

    if (ra_hwdec_mapper_begin_access(s->mapper) < 0)
        return false;
    // Set before handing out textures so that the release libplacebo issues
    // after a failed acquire ends the access again.
    s->acquired = true;

    for (int n = 0; n < frame->num_planes; n++) {
        if (!s->tex[n])
            s->tex[n] = hwdec_get_tex(p, s->mapper, n);
        if (!s->tex[n])
            return false;
        frame->planes[n].texture = s->tex[n];
    }

    return true;
}

static void slot_release(struct hwdec_slot *s)
{
    if (!s->acquired)
        return;
    ra_hwdec_mapper_end_access(s->mapper);
    s->acquired = false;
}

static bool hwdec_acquire(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *mpi = frame->user_data;
    struct frame_priv *fp = mpi->priv;
    struct priv *p = fp->vo->priv;
    return slot_reconfig(p, &p->hwdec, fp->hwdec, &mpi->params) &&
           slot_acquire(p, &p->hwdec, mpi, mpi, frame);
}

static void hwdec_release(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *mpi = frame->user_data;
    struct frame_priv *fp = mpi->priv;
    struct priv *p = fp->vo->priv;
    slot_release(&p->hwdec);
}

static bool hwdec_acquire_el(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *bl_mpi = frame->user_data;
    struct mp_image *el_mpi = bl_mpi->enhancement_layer;
    struct frame_priv *fp = bl_mpi->priv;
    struct priv *p = fp->vo->priv;
    // The EL image belongs to the BL queue entry, which therefore owns the slot.
    return slot_reconfig(p, &p->el_hwdec, fp->el_hwdec, &el_mpi->params) &&
           slot_acquire(p, &p->el_hwdec, bl_mpi, el_mpi, frame);
}

static void hwdec_release_el(pl_gpu gpu, struct pl_frame *frame)
{
    struct mp_image *bl_mpi = frame->user_data;
    struct frame_priv *fp = bl_mpi->priv;
    struct priv *p = fp->vo->priv;
    slot_release(&p->el_hwdec);
}

static bool format_supported(struct vo *vo, int format, bool use_uint)
{
    struct priv *p = vo->priv;
    struct pl_bit_encoding bits;
    struct pl_plane_data data[4] = {0};
    int planes = plane_data_from_imgfmt(data, &bits, format, use_uint);
    if (!planes)
        return false;

    for (int i = 0; i < planes; i++) {
        if (!pl_plane_find_fmt(p->gpu, NULL, &data[i]))
            return false;
    }

    return true;
}

// Effective reference white luminance in nits to assume for SDR content.
static float get_ref_luma(struct priv *p)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    if (opts->hdr_reference_white)
        return opts->hdr_reference_white;

    // auto: follow the system reference white, if available
    struct ra_swapchain *sw = p->ra_ctx->swapchain;
    if (sw->fns->target_ref_luma)
        return sw->fns->target_ref_luma(sw);

    return 0;
}

static bool use_ref_luma(const struct pl_color_space *csp, const struct pl_color_space *target_csp)
{
    if (!pl_color_transfer_is_hdr(csp->transfer))
        return true;
    if (csp->transfer == PL_COLOR_TRC_SCRGB && target_csp && !pl_color_transfer_is_hdr(target_csp->transfer))
        return true;
    return false;
}

static bool upload_planes_sw(struct vo *vo, pl_gpu gpu, struct mp_image *mpi,
                             struct pl_frame *frame, pl_tex tex[4])
{
    struct priv *p = vo->priv;
    struct pl_plane_data data[4] = {0};

    // At this point, we know that the format is supported, query_format()
    // makes sure of that. Just check if we should use UINT as a fallback.
    bool use_uint = !format_supported(vo, mpi->imgfmt, false);
    int planes = plane_data_from_imgfmt(data, &frame->repr.bits, mpi->imgfmt,
                                        use_uint);
    if (!planes)
        return false;

    frame->num_planes = planes;
    for (int n = 0; n < planes; n++) {
        struct pl_plane *plane = &frame->planes[n];
        data[n].width = mp_image_plane_w(mpi, n);
        data[n].height = mp_image_plane_h(mpi, n);
        if (mpi->stride[n] < 0) {
            data[n].pixels = mpi->planes[n] + (data[n].height - 1) * mpi->stride[n];
            data[n].row_stride = -mpi->stride[n];
            plane->flipped = true;
        } else {
            data[n].pixels = mpi->planes[n];
            data[n].row_stride = mpi->stride[n];
        }

        pl_buf buf = get_dr_buf(p, data[n].pixels);
        if (buf) {
            data[n].buf = buf;
            data[n].buf_offset = (uint8_t *) data[n].pixels - buf->data;
            data[n].pixels = NULL;
        }
        // Keep the image alive until it's fully read.
        if (gpu->limits.callbacks) {
            data[n].callback = talloc_free;
            data[n].priv = mp_image_new_ref(mpi);
        }

        if (!pl_upload_plane(gpu, plane, &tex[n], &data[n])) {
            talloc_free(data[n].priv);
            return false;
        }

        // Without async callback support, we have to poll...
        if (!gpu->limits.callbacks && data[n].buf)
            while (pl_buf_poll(gpu, data[n].buf, UINT64_MAX));
    }

    return true;
}

static bool map_frame(pl_gpu gpu, pl_tex *tex, const struct pl_source_frame *src,
                      struct pl_frame *frame)
{
    struct mp_image *mpi = src->frame_data;
    struct mp_image_params par = mpi->params;
    struct frame_priv *fp = mpi->priv;
    struct vo *vo = fp->vo;
    struct priv *p = vo->priv;

    fp->hwdec = ra_hwdec_get(&p->hwdec_ctx, mpi->imgfmt);
    if (fp->hwdec) {
        // Note: We don't actually need the mapper to map the frame yet, we
        // only reconfig the mapper here (potentially creating it) to access
        // `dst_params`. In practice, though, this should not matter unless the
        // image format changes mid-stream.
        if (!slot_reconfig(p, &p->hwdec, fp->hwdec, &mpi->params)) {
            talloc_free(mpi);
            return false;
        }

        par = p->hwdec.mapper->dst_params;
    }

    mp_image_params_guess_csp(&par);

    *frame = (struct pl_frame) {
        .color = par.color,
        .repr = par.repr,
        .profile = {
            .data = mpi->icc_profile ? mpi->icc_profile->data : NULL,
            .len = mpi->icc_profile ? mpi->icc_profile->size : 0,
        },
        .rotation = par.rotate / 90,
        .user_data = mpi,
    };

    const struct gl_video_opts *opts = p->opts_cache->opts;
    float ref_luma;
    if (!pl_color_transfer_is_hdr(frame->color.transfer) && (ref_luma = get_ref_luma(p)))
        frame->color.hdr.max_luma = ref_luma;

    if (opts->treat_srgb_as_power22 & 1 && frame->color.transfer == PL_COLOR_TRC_SRGB) {
        // The sRGB EOTF is a pure gamma 2.2 function. See reference display in
        // IEC 61966-2-1-1999. Linearize sRGB to display light.
        frame->color.transfer = PL_COLOR_TRC_GAMMA22;
    }

    // Remember the mapped transfer: queued frames are reinterpreted per draw
    // based on the display profile, which can change while they sit in the
    // queue. See sdr_source_transfer().
    fp->src_trc = frame->color.transfer;

    if (fp->hwdec) {
        p->sw_upload_perf.count = 0;

        struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(par.imgfmt);
        frame->acquire = hwdec_acquire;
        frame->release = hwdec_release;
        setup_hwdec_plane_mapping(frame, &desc);
    } else { // swdec
        p->hwdec.perf.count = 0;

        if (!p->sw_upload_timer)
            p->sw_upload_timer = timer_pool_create(p->ra_ctx->ra);

        stats_time_start(p->stats, "swdec-upload");
        timer_pool_start(p->sw_upload_timer);
        bool ok = upload_planes_sw(vo, gpu, mpi, frame, tex);
        timer_pool_stop(p->sw_upload_timer);
        stats_time_end(p->stats, "swdec-upload");
        if (!ok) {
            MP_ERR(vo, "Failed uploading frame!\n");
            talloc_free(mpi);
            return false;
        }
        p->sw_upload_perf = timer_pool_measure(p->sw_upload_timer);
    }

    // Update chroma location, must be done after initializing planes
    pl_frame_set_chroma_location(frame, par.chroma_location);

    if (mpi->enhancement_layer) {
        struct mp_image *el = mpi->enhancement_layer;
        fp->el_hwdec = ra_hwdec_get(&p->hwdec_ctx, el->imgfmt);

        struct mp_image_params el_par = el->params;
        bool el_ok = true;
        if (fp->el_hwdec) {
            if (slot_reconfig(p, &p->el_hwdec, fp->el_hwdec, &el->params)) {
                el_par = p->el_hwdec.mapper->dst_params;
            } else {
                fp->el_hwdec = NULL;
                el_ok = false;
            }
        }
        mp_image_params_guess_csp(&el_par);

        fp->el_frame = (struct pl_frame) {
            .color = el_par.color,
            .repr  = el_par.repr,
            .user_data = mpi, // BL mpi
        };

        if (el_ok && fp->el_hwdec) {
            struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(el_par.imgfmt);
            fp->el_frame.acquire = hwdec_acquire_el;
            fp->el_frame.release = hwdec_release_el;
            setup_hwdec_plane_mapping(&fp->el_frame, &desc);
        } else if (el_ok) {
            el_ok = upload_planes_sw(vo, gpu, el, &fp->el_frame, fp->el_tex);
        }

        if (el_ok) {
            pl_frame_set_chroma_location(&fp->el_frame, el_par.chroma_location);
            frame->enhancement_layer = &fp->el_frame;
        } else {
            MP_WARN(vo, "Failed setting up enhancement layer; "
                    "rendering base layer only.\n");
        }
    }

    if (mpi->film_grain)
        pl_film_grain_from_av(&frame->film_grain, (AVFilmGrainParams *) mpi->film_grain->data);

    // Compute a unique signature for any attached ICC profile. Wasteful in
    // theory if the ICC profile is the same for multiple frames, but in
    // practice ICC profiles are overwhelmingly going to be attached to
    // still images so it shouldn't matter.
    pl_icc_profile_compute_signature(&frame->profile);

    // Update LUT attached to this frame
    update_lut(p, &p->next_opts->image_lut);
    frame->lut = p->next_opts->image_lut.lut;
    frame->lut_type = p->next_opts->image_lut.type;
    return true;
}

static void unmap_frame(pl_gpu gpu, struct pl_frame *frame,
                        const struct pl_source_frame *src)
{
    struct mp_image *mpi = src->frame_data;
    struct frame_priv *fp = mpi->priv;
    struct priv *p = fp->vo->priv;
    for (int i = 0; i < MP_ARRAY_SIZE(fp->subs.entries); i++) {
        pl_tex tex = fp->subs.entries[i].tex;
        if (tex)
            MP_TARRAY_APPEND(p, p->sub_tex, p->num_sub_tex, tex);
    }
    for (int i = 0; i < MP_ARRAY_SIZE(fp->el_tex); i++) {
        if (fp->el_tex[i])
            pl_tex_destroy(gpu, &fp->el_tex[i]);
    }
    slot_release_owner(fp->vo, &p->hwdec, mpi);
    slot_release_owner(fp->vo, &p->el_hwdec, mpi);
    talloc_free(mpi);
}

static void discard_frame(const struct pl_source_frame *src)
{
    struct mp_image *mpi = src->frame_data;
    talloc_free(mpi);
}

static void retire_pending_prepare(struct priv *p, struct pending_prepare *pp)
{
    if (pp->mapped && pp->mpi) {
        struct pl_source_frame src = {
            .pts = pp->mpi->pts,
            .frame_data = pp->mpi,
        };
        unmap_frame(p->gpu, &pp->frame, &src);
    } else {
        talloc_free(pp->mpi);
    }
    *pp = (struct pending_prepare) {0};
}

static void drop_pending_prepares(struct priv *p)
{
    for (int i = 0; i < p->num_pending_prepare; i++)
        retire_pending_prepare(p, &p->pending_prepare[i]);
    p->num_pending_prepare = 0;
}

// Drop the frames up to the one that was just drawn. Drawing it did everything
// that was still missing, so that preparing it now would only take the time away
// from the frames that follow.
static void drop_drawn_prepares(struct priv *p, uint64_t frame_id)
{
    int kept = 0;
    for (int i = 0; i < p->num_pending_prepare; i++) {
        struct pending_prepare pp = p->pending_prepare[i];
        p->pending_prepare[i] = (struct pending_prepare) {0};
        if (pp.frame_id <= frame_id) {
            retire_pending_prepare(p, &pp);
        } else {
            p->pending_prepare[kept++] = pp;
        }
    }
    p->num_pending_prepare = kept;
}

// Map a pending prepare entry for the ahead-of-time render. For a hwdec base
// frame, `map_frame` builds metadata and configures the mapper; the actual
// decoder-surface acquire happens in libplacebo's render pass. It may also
// allocate software enhancement-layer textures, which stay owned by this
// entry until retirement. Keep this map across PRE and POST so the same
// pending frame is not needlessly reconfigured twice. `map_frame` frees the
// image when it fails (the frame queue relies on that), so a failure here
// means the entry's reference is gone and must not be released again.
static bool map_pending_prepare(struct priv *p, struct pending_prepare *pp,
                                struct pl_frame *out)
{
    if (!pp->mpi)
        return false;
    if (!pp->mapped) {
        struct pl_source_frame src = {
            .pts = pp->mpi->pts,
            .frame_data = pp->mpi,
        };
        if (!map_frame(p->gpu, NULL, &src, &pp->frame)) {
            pp->mpi = NULL;
            return false;
        }
        pp->mapped = true;
    }
    *out = pp->frame;
    return true;
}

static void update_pending_prepare_signature(struct priv *p,
                                             uint64_t queue_signature,
                                             uint64_t signature)
{
    for (int i = 0; i < p->num_pending_prepare; i++) {
        struct pending_prepare *pp = &p->pending_prepare[i];
        if (pp->mpi && pp->queue_signature == queue_signature)
            pp->signature = signature;
    }
}

static void info_callback(void *priv, const struct pl_render_info *info)
{
    struct vo *vo = priv;
    struct priv *p = vo->priv;
    if (info->index >= VO_PASS_PERF_MAX)
        return; // silently ignore clipped passes, whatever

    struct frame_info *frame;
    switch (info->stage) {
    case PL_RENDER_STAGE_FRAME: frame = &p->perf_fresh; break;
    case PL_RENDER_STAGE_BLEND: frame = &p->perf_redraw; break;
    default: abort();
    }

    frame->count = info->index + 1;
    pl_dispatch_info_move(&frame->info[info->index], info->pass);
}

static void update_options(struct vo *vo)
{
    struct priv *p = vo->priv;
    pl_options pars = p->pars;
    bool changed = m_config_cache_update(p->opts_cache);
    changed = m_config_cache_update(p->next_opts_cache) || changed;
    if (changed)
        update_render_options(vo);

    update_lut(p, &p->next_opts->lut);
    pars->params.lut = p->next_opts->lut.lut;
    pars->params.lut_type = p->next_opts->lut.type;

    // Update equalizer state
    struct mp_csp_params cparams = MP_CSP_PARAMS_DEFAULTS;
    const struct gl_video_opts *opts = p->opts_cache->opts;
    mp_csp_equalizer_state_get(p->video_eq, &cparams);
    pars->color_adjustment.brightness = cparams.brightness;
    pars->color_adjustment.contrast = cparams.contrast;
    pars->color_adjustment.hue = cparams.hue;
    pars->color_adjustment.saturation = cparams.saturation;
    pars->color_adjustment.gamma = cparams.gamma * opts->gamma;
    p->output_levels = cparams.levels_out;

    for (char **kv = p->next_opts->raw_opts; kv && kv[0]; kv += 2)
        pl_options_set_str(pars, kv[0], kv[1]);
}

static void apply_target_contrast(struct priv *p, struct pl_color_space *color, float min_luma)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;

    // Auto mode, use target value if available
    if (!opts->target_contrast) {
        color->hdr.min_luma = min_luma;
        return;
    }

    // Infinite contrast
    if (opts->target_contrast == -1) {
        color->hdr.min_luma = 1e-7;
        mp_assert(color->hdr.min_luma > 0);
        return;
    }

    // Infer max_luma for current pl_color_space
    pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
        .color = color,
        // with HDR10 meta to respect value if already set
        .metadata = PL_HDR_METADATA_HDR10,
        .scaling = PL_HDR_NITS,
        .out_max = &color->hdr.max_luma
    ));

    color->hdr.min_luma = color->hdr.max_luma / opts->target_contrast;
}

static void apply_target_options(struct priv *p, struct pl_frame *target,
                                 float min_luma, bool hint, float target_ref_luma,
                                 const struct pl_color_space *target_csp)
{
    update_lut(p, &p->next_opts->target_lut);
    target->lut = p->next_opts->target_lut.lut;
    target->lut_type = p->next_opts->target_lut.type;

    // Colorspace overrides
    const struct gl_video_opts *opts = p->opts_cache->opts;
    // If swapchain returned a value use this, override is used in hint
    if (p->output_levels)
        target->repr.levels = p->output_levels;
    if (opts->target_prim && (!target->color.primaries || !hint))
        target->color.primaries = opts->target_prim;
    if (opts->target_trc && (!target->color.transfer || !hint))
        target->color.transfer = opts->target_trc;
    if (opts->target_peak && (!target->color.hdr.max_luma || !hint))
        target->color.hdr.max_luma = opts->target_peak;
    if (target_ref_luma && (!target->color.hdr.max_luma || !hint) &&
        use_ref_luma(&target->color, target_csp)) {
        target->color.hdr.max_luma = target_ref_luma;
    }
    if ((!target->color.hdr.min_luma || !hint))
        apply_target_contrast(p, &target->color, min_luma);
    if (opts->target_gamut)
        mp_parse_raw_primaries(mp_null_log, opts->target_gamut, &target->color.hdr.prim);
    int dither_depth = opts->dither_depth;
    if (dither_depth == 0) {
        struct ra_swapchain *sw = p->ra_ctx->swapchain;
        dither_depth = sw->fns->color_depth ? sw->fns->color_depth(sw) : 0;
    }
    // Don't dither scRGB, assume downstream will handle quantization properly.
    if (target->color.transfer == PL_COLOR_TRC_SCRGB)
        dither_depth = -1;
    if (dither_depth > 0) {
        struct pl_bit_encoding *tbits = &target->repr.bits;
        tbits->color_depth += dither_depth - tbits->sample_depth;
        tbits->sample_depth = dither_depth;
    }

    // Only where the profile's response actually describes the output, see
    // update_output_state().
    if (!p->icc_active)
        return;

    if (opts->icc_opts->icc_use_luma) {
        p->icc_params.max_luma = 0.0f;
    } else {
        pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
            .color    = &target->color,
            .metadata = PL_HDR_METADATA_HDR10, // use only static HDR nits
            .scaling  = PL_HDR_NITS,
            .out_max  = &p->icc_params.max_luma,
        ));
    }

    pl_icc_update(p->pllog, &p->icc_profile, NULL, &p->icc_params);
    target->icc = p->icc_profile;
}

static void apply_crop(struct pl_frame *frame, struct mp_rect crop,
                       int width, int height)
{
    frame->crop = (struct pl_rect2df) {
        .x0 = crop.x0,
        .y0 = crop.y0,
        .x1 = crop.x1,
        .y1 = crop.y1,
    };

    // mpv gives us rotated/flipped rects, libplacebo expects unrotated
    pl_rect2df_rotate(&frame->crop, -frame->rotation);
    if (frame->crop.x1 < frame->crop.x0) {
        frame->crop.x0 = width - frame->crop.x0;
        frame->crop.x1 = width - frame->crop.x1;
    }

    if (frame->crop.y1 < frame->crop.y0) {
        frame->crop.y0 = height - frame->crop.y0;
        frame->crop.y1 = height - frame->crop.y1;
    }
}

static bool set_colorspace_hint(struct priv *p, struct pl_color_space *hint)
{
    struct ra_swapchain *sw = p->ra_ctx->swapchain;

    struct mp_image_params params = {
        .color = hint ? *hint : pl_color_space_srgb,
        .repr = {
            .sys = PL_COLOR_SYSTEM_RGB,
            .levels = p->output_levels ? p->output_levels : PL_COLOR_LEVELS_FULL,
            .alpha = p->ra_ctx->opts.want_alpha ? PL_ALPHA_INDEPENDENT : PL_ALPHA_NONE,
        },
    };

    if (sw->fns->set_color && sw->fns->set_color(sw, hint ? &params : NULL)) {
        if (hint) {
            *hint = params.color;
            return true;
        }
    }
    pl_swapchain_colorspace_hint(p->sw, hint);
    return false;
}

static void update_tm_viz(struct pl_color_map_params *params,
                          const struct pl_frame *target)
{
    if (!params->visualize_lut)
        return;

    // Use right half of screen for TM visualization, constrain to 1:1 AR
    const float out_w = fabsf(pl_rect_w(target->crop));
    const float out_h = fabsf(pl_rect_h(target->crop));
    const float size = MPMIN(out_w / 2.0f, out_h);
    params->visualize_rect = (pl_rect2df) {
        .x0 = 1.0f - size / out_w,
        .x1 = 1.0f,
        .y0 = 0.0f,
        .y1 = size / out_h,
    };

    // Visualize red-blue plane
    params->visualize_hue = M_PI / 4.0;
}

static void update_hook_opts_dynamic(struct priv *p, const struct pl_hook *hook,
                                     const struct mp_image *mpi);

static int64_t late_frames_now(void *priv)
{
    return mp_time_ns();
}

static bool late_frames_done(void *priv, int age, int64_t timeout_ns)
{
    struct ra_swapchain *sw = priv;
    return sw->fns->frame_done(sw, age, timeout_ns);
}

static bool late_frames_idle(void *priv)
{
    struct ra_swapchain *sw = priv;
    return sw->fns->gpu_idle(sw);
}

static struct mp_late_frames_fns late_frames_fns(struct priv *p)
{
    return (struct mp_late_frames_fns) {
        .priv = p->ra_ctx->swapchain,
        .now = late_frames_now,
        .frame_done = late_frames_done,
        .idle = late_frames_idle,
    };
}

static int plan_frame(struct vo *vo, struct vo_frame *frame, int64_t display_time)
{
    struct priv *p = vo->priv;
    struct ra_swapchain *sw = p->ra_ctx->swapchain;
    struct mp_late_frames *lf = &p->late_frames;
    const struct gl_video_opts *opts = p->opts_cache->opts;
    const bool was_active = lf->active;

    // Frame generation decides by itself what to do on a slow GPU.
    bool paced = false;
    int skip = 0;
    const bool possible = sw->fns->can_skip_vsyncs &&
                          sw->fns->can_skip_vsyncs(sw, &paced) &&
                          p->next_opts->frame_gen == FRAME_GEN_OFF;
    if (!possible) {
        *lf = (struct mp_late_frames) {0};
    } else {
        const struct mp_late_frames_fns fns = late_frames_fns(p);
        const struct mp_late_frames_draw draw = vo_frame_to_late_draw(
            frame, display_time, opts->interpolation && !vo_get_vrr_active(vo),
            paced);
        skip = mp_late_frames_plan(lf, &fns, &draw);
    }

    if (lf->active != was_active) {
        if (lf->active) {
            // Those would keep the GPU busy with frames that may be skipped.
            drop_pending_prepares(p);
            MP_VERBOSE(vo, "GPU is too slow for this video, showing only the "
                       "frames that will be ready in time\n");
        } else if (possible) {
            MP_VERBOSE(vo, "GPU is fast enough again (%.1f ms per frame), "
                       "showing all frames\n",
                       MP_TIME_NS_TO_MS(mp_late_frames_cost(lf)));
        } else {
            MP_VERBOSE(vo, "Can't skip refreshes anymore, showing all frames\n");
        }
        perfprofiling_event(vo, PP_EVENT_LATE_FRAMES, lf->active ? "start" : "end");
        p->late_shown = p->late_dropped = 0;
        p->late_log_time = mp_time_ns();
    } else if (lf->active && !frame->repeat) {
        if (skip < frame->num_vsyncs) {
            p->late_shown++;
        } else {
            p->late_dropped++;
        }
        int64_t now = mp_time_ns();
        if (now - p->late_log_time >= MP_TIME_S_TO_NS(2)) {
            MP_VERBOSE(vo, "Slow GPU: %d frames shown, %d dropped in %.1f s, "
                       "%.1f ms per frame\n", p->late_shown, p->late_dropped,
                       MP_TIME_NS_TO_S(now - p->late_log_time),
                       MP_TIME_NS_TO_MS(mp_late_frames_cost(lf)));
            p->late_shown = p->late_dropped = 0;
            p->late_log_time = now;
        }
    }

    return skip;
}

static bool draw_frame(struct vo *vo, struct vo_frame *frame)
{
    struct priv *p = vo->priv;
    pl_options pars = p->pars;
    pl_gpu gpu = p->gpu;
    // The ahead-of-time snapshot is valid only for a successfully rendered
    // target. A failed draw must not let flip_page submit PRE/POST work using
    // a stale target, ICC object, or option set.
    p->prep_valid = false;
    p->frame_refused = false;
    p->flip_vsync = frame->display_synced ? frame->vsync_interval : 0;
    int64_t t_acq_start = 0, t_acq_end = 0;
    int64_t t_osd_start = 0, t_osd_end = 0;
    int64_t t_rnd_start = 0, t_rnd_end = 0;
    update_options(vo);

    struct pl_render_params params = pars->params;
    const struct gl_video_opts *opts = p->opts_cache->opts;
    // Frames are drawn only once in this mode, see late_frames.h.
    bool late = p->late_frames.active;
    bool will_redraw = frame->display_synced && frame->num_vsyncs > 1 && !late;
    bool cache_frame = will_redraw || frame->still || p->paused;
    // While VRR presentation is engaged, the swapchain declares a rate where
    // each video frame occupies whole vsync slots: the panel repeats frames
    // driver-LFC style, and blending would only soften them back together.
    // Drawing each frame only once leaves nothing to interpolate, either.
    // This has its own log message.
    bool interp_active = opts->interpolation && !vo_get_vrr_active(vo) && !late;
    // Both the frame mixer and frame generation need the vsync-relative
    // timestamps: `pts_offset` is what turns "the current source frame" into
    // "the image wanted at this vsync", and it is the interpolation phase.
    bool want_temporal = interp_active ||
                         p->next_opts->frame_gen != FRAME_GEN_OFF;
    bool can_interpolate = want_temporal && frame->display_synced &&
                           !frame->still && frame->num_frames > 1 && !p->paused;

    // Display-time counter for the frame generation ratio cap: one tick per
    // presented vsync, including the repeats of a source frame, since those
    // are exactly the vsyncs being grouped. Out-of-band redraws (`redraw`, an
    // OSD change on an already-presented vsync) must not tick it, or the
    // grouping would shift mid-stream and make the cadence uneven.
    if (can_interpolate && !frame->redraw)
        p->fg_vsync++;
    p->fg_synth.vsync_index = p->fg_vsync;
    double pts_offset = can_interpolate ? frame->ideal_frame_vsync : 0;
    // An unpaused still redraw (e.g. OSD update during active display-synced
    // playback) must not step pl_queue backwards from the last mixed PTS and
    // trigger a spurious queue refill / cache + HDR-peak flush. Keep
    // frame_mixer/frame_synth NULL, but hold the target PTS at p->last_pts
    // while it still belongs to frame->current.
    if (!can_interpolate && frame->still && !p->paused &&
        frame->display_synced && frame->current &&
        !p->want_reset && !p->want_seek_reset &&
        p->last_pts > frame->current->pts &&
        (frame->num_frames < 2 || p->last_pts < frame->frames[1]->pts))
    {
        pts_offset = p->last_pts - frame->current->pts;
    }
    params.info_callback = info_callback;
    params.info_priv = vo;
    params.skip_caching_single_frame = !cache_frame;
    params.preserve_mixing_cache = p->next_opts->inter_preserve && !frame->still;
    if (frame->still || p->paused) {
        params.frame_mixer = NULL;
        // A still frame has no motion to interpolate, and synthesizing one
        // would only invent artifacts on an image the user is staring at.
        params.frame_synth = NULL;
    }
    // While VRR presentation is engaged, the declared grid gives every video
    // frame whole vsync slots; the panel repeats frames driver-LFC style, and
    // blending would only soften them back together.
    if (!interp_active)
        params.frame_mixer = NULL;
    // One log line per engagement transition, not per frame. Both directions
    // are logged: a field log that only ever shows the suppression cannot
    // say whether interpolation came back when VRR disengaged.
    bool vrr_active = vo_get_vrr_active(vo);
    if (opts->interpolation &&
        (!p->vrr_interp_logged || vrr_active != p->vrr_interp_state))
    {
        bool first = !p->vrr_interp_logged;
        p->vrr_interp_logged = true;
        p->vrr_interp_state = vrr_active;
        if (vrr_active) {
            MP_VERBOSE(vo, "VRR presentation active, disabling interpolation\n");
        } else if (!first) {
            MP_VERBOSE(vo, "VRR presentation inactive, re-enabling "
                       "interpolation\n");
        }
    }

    if (frame->current && frame->current->params.vflip) {
        pl_matrix2x2 m = { .m = {{1, 0}, {0, -1}}, };
        pars->distort_params.transform.mat = m;
        params.distort_params = &pars->distort_params;
    } else {
        params.distort_params = NULL;
    }

    // Frames up to last_id were pushed before the seek. Redraws of them keep
    // the queue as it is, the reset happens with the first new frame.
    if (p->want_seek_reset && frame->num_frames && frame->frame_id > p->last_id) {
        p->want_seek_reset = false;
        p->want_reset = true;
    }

    // pl_queue advances its internal virtual PTS and culls available frames
    // based on this value and the VPS/FPS ratio. Requesting a non-monotonic PTS
    // is an invalid use of pl_queue. Reset it if this happens in an attempt to
    // recover as much as possible. Ideally, this should never occur, and if it
    // does, it should be corrected. The ideal_frame_vsync may be negative if
    // the last draw did not align perfectly with the vsync. In this case, we
    // should have the previous frame available in pl_queue, or a reset is
    // already requested. Clamp the check to 0, as we don't have the previous
    // frame in vo_frame anyway.
    struct pl_source_frame vpts;
    if (frame->current && !p->want_reset && !p->want_seek_reset) {
        if (pl_queue_peek(p->queue, 0, &vpts) &&
            frame->current->pts + MPMAX(0, pts_offset) < vpts.pts)
        {
            MP_VERBOSE(vo, "Forcing queue refill, PTS(%f + %f | %f) < VPTS(%f)\n",
                       frame->current->pts, pts_offset,
                       frame->ideal_frame_vsync_duration, vpts.pts);
            p->want_reset = true;
        }
    }

    // Push all incoming frames into the frame queue
    for (int n = 0; n < frame->num_frames; n++) {
        int id = frame->frame_id + n;

        if (p->want_reset) {
            pl_queue_reset(p->queue);
            p->last_pts = 0.0;
            p->last_id = 0;
            p->want_reset = false;
            p->flush_cache = true;
            // Different content follows, so the detected HDR peak is stale too.
            p->flush_peak = true;
            // The queued entries were discarded; the pending prepares for them
            // are meaningless now.
            drop_pending_prepares(p);
        }

        if (p->flush_cache) {
            // Changed rendering options invalidate the cached frames, but not
            // the detected HDR peak: the same content keeps playing, and
            // dropping the peak would re-run the whole adaptation and visibly
            // shift the image brightness.
            // The RIFE input/Head cache is keyed by the same queue source
            // signatures. Queue resets restart that signature namespace, and
            // renderer flushes can rebuild a composite under an old signature,
            // so neither cache may survive this boundary.
            fg_synth_invalidate(p->fg_rife);
            // The pending prepare entries carry the mapped frame metadata and
            // the PRE/POST association. Both become stale with the renderer
            // cache, so do not let a later flip retry them under new options.
            drop_pending_prepares(p);
            if (p->flush_peak) {
                pl_renderer_flush_cache(p->rr);
            } else {
                pl_renderer_flush_frames(p->rr);
            }
            p->flush_cache = p->flush_peak = false;
        }

        if (id <= p->last_id)
            continue; // ignore already seen frames

        struct mp_image *mpi = mp_image_new_ref(frame->frames[n]);
        struct frame_priv *fp = talloc_zero(mpi, struct frame_priv);
        mpi->priv = fp;
        fp->vo = vo;

        struct pl_source_frame src = {
            .pts = mpi->pts,
            .duration = can_interpolate ? frame->approx_duration : 0,
            .frame_data = mpi,
            .map = map_frame,
            .unmap = unmap_frame,
            .discard = discard_frame,
        };
        uint64_t sig = pl_queue_push(p->queue, &src);

        // Remember the frame so flip_page can pre-render it into the renderer
        // cache (keeps the per-present cost low for small swapchain depths).
        // Take an independent reference: the queue may discard its entry
        // before the prepare runs, and mp_image_new_ref() shares `priv` with
        // the original, so give this copy its own frame_priv as well.
        if (sig && p->num_pending_prepare < 4 && !late &&
            ra_hwdec_get(&p->hwdec_ctx, mpi->imgfmt))
        {
            struct mp_image *prep = mp_image_new_ref(mpi);
            if (prep) {
                struct frame_priv *pfp = talloc_zero(prep, struct frame_priv);
                prep->priv = pfp;
                pfp->vo = vo;
                int idx = p->num_pending_prepare++;
                p->pending_prepare[idx] = (struct pending_prepare) {
                    .mpi = prep,
                    .queue_signature = sig,
                    .signature = sig,
                    .frame_id = id,
                };
            }
        }

        p->last_id = id;
    }

    struct ra_swapchain *sw = p->ra_ctx->swapchain;

    struct pl_color_space target_csp = {0};
    // TODO: Implement this for all backends
    if (sw->fns->target_csp)
        target_csp = sw->fns->target_csp(sw);
    if (target_csp.primaries == PL_COLOR_PRIM_UNKNOWN)
        target_csp.primaries = mp_get_best_prim_container(&target_csp.hdr.prim);
    if (!pl_color_transfer_is_hdr(target_csp.transfer)) {
        // limit min_luma to 1000:1 contrast ratio in SDR mode
        if (target_csp.hdr.min_luma > PL_COLOR_SDR_WHITE / PL_COLOR_SDR_CONTRAST)
            target_csp.hdr.min_luma = 0;
    }
    // maxFALL in display metadata is in fact MaxFullFrameLuminance. Wayland
    // reports it as maxFALL directly, but this doesn't mean the same thing.
    target_csp.hdr.max_fall = 0;

    struct pl_color_space hint = {0};
    bool target_hint = p->next_opts->target_hint == 1 ||
                       (p->next_opts->target_hint == -1 &&
                        target_csp.transfer != PL_COLOR_TRC_UNKNOWN);
    // Assume HDR is supported, if target_csp() is not available
    // TODO: Remove this fallback when all backends support target_csp()
    bool target_unknown = target_csp.transfer == PL_COLOR_TRC_UNKNOWN;
    float target_ref_luma = 0;
    if (target_unknown) {
        target_csp = (struct pl_color_space){
            .transfer = opts->target_trc ? opts->target_trc : pl_color_space_hdr10.transfer };
    } else {
        target_ref_luma = get_ref_luma(p);
    }
    bool external_params = false;
    if (target_hint && frame->current) {
        const struct pl_color_space *source = &frame->current->params.color;
        const struct pl_color_space *target = &target_csp;
        hint = *source;
        // Apply target contrast to the hint, this is important for SDR, because
        // libplacebo defaults to 1000:1 contrast ratio otherwise.
        if (!hint.hdr.min_luma)
            hint.hdr.min_luma = target->hdr.min_luma;
        if (p->next_opts->target_hint_mode == 0) {
            hint = *target;
            if (pl_color_transfer_is_hdr(hint.transfer) && !pl_primaries_valid(&hint.hdr.prim))
                pl_color_space_merge(&hint, source);
            if (target_unknown && !opts->target_trc && !pl_color_transfer_is_hdr(source->transfer))
                hint = *source;
            // Restore target luminance if it was present, note that we check
            // max_luma only, this make sure that max_cll/max_fall is not take
            // from source.
            if (target->hdr.max_luma) {
                hint.hdr.max_luma = target->hdr.max_luma;
                hint.hdr.min_luma = target->hdr.min_luma;
                hint.hdr.max_cll  = target->hdr.max_cll;
                hint.hdr.max_fall = target->hdr.max_fall;
            }
        }
        if (p->next_opts->target_hint_mode == 2) { // source-dynamic
            pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
                .color      = &hint,
                .metadata   = PL_HDR_METADATA_ANY,
                .scaling    = PL_HDR_NITS,
                .out_min    = !hint.hdr.min_luma ? &hint.hdr.min_luma : NULL,
                .out_max    = &hint.hdr.max_luma,
            ));
            // Set maxCLL to dynamic max luminance. Note that libplacebo uses
            // max luminace as maxCLL in practice.
            hint.hdr.max_cll = hint.hdr.max_luma;
            // Keep maxFALL from static metadata, unless its value is too high.
            // Could be set to 0, but let's keep it for now.
            if (hint.hdr.max_fall > hint.hdr.max_cll)
                hint.hdr.max_fall = 0;
        }
        // Infer missing bits now. This is important so that we don't lose
        // information after user option overrides. For example, if the user
        // sets target_trc to PQ, but the hint(source) is SDR, we want to fill
        // in SDR luminance values instead of the default PQ range.
        struct pl_color_space source_csp = *source;
        bool min_luma_known = hint.hdr.min_luma > 0;
        pl_color_space_infer_map(&source_csp, &hint);
        // Always prefer target luminance and transfer for inverse tone mapping
        if (pl_color_transfer_is_hdr(target->transfer) && opts->tone_map.inverse) {
            hint.transfer     = target->transfer;
            hint.hdr.max_luma = target->hdr.max_luma;
            hint.hdr.min_luma = target->hdr.min_luma;
            hint.hdr.max_cll  = target->hdr.max_cll;
            hint.hdr.max_fall = target->hdr.max_fall;
        }
        if (opts->target_prim)
            hint.primaries = opts->target_prim;
        if (opts->target_gamut)
            mp_parse_raw_primaries(mp_null_log, opts->target_gamut, &hint.hdr.prim);
        if (opts->target_trc)
            hint.transfer = opts->target_trc;
        if (opts->target_peak)
            hint.hdr.max_luma = opts->target_peak;
        if (target_ref_luma && use_ref_luma(&hint, &target_csp))
            hint.hdr.max_luma = target_ref_luma;
        // The SDR black point was inferred from the peak known before the
        // overrides above, keep the assumed contrast relative to the final
        // peak instead of the one it was inferred from.
        if (!min_luma_known && !pl_color_transfer_is_hdr(hint.transfer))
            hint.hdr.min_luma = hint.hdr.max_luma / PL_COLOR_SDR_CONTRAST;
        // Always set maxCLL, display uses this metadata and we shouldn't let it
        // fallback to default value.
        if (!hint.hdr.max_cll)
            hint.hdr.max_cll = hint.hdr.max_luma;
        // If tone mapping is required, adjust maxCLL and maxFALL
        if (source->hdr.max_luma > hint.hdr.max_luma || opts->tone_map.inverse) {
            // Set maxCLL to the target luminance if it's not already lower
            if (!hint.hdr.max_cll || hint.hdr.max_luma < hint.hdr.max_cll || opts->tone_map.inverse)
                hint.hdr.max_cll = hint.hdr.max_luma;
            // There's no reliable way to estimate maxFALL here
            hint.hdr.max_fall = 0;
        }
        if (hint.hdr.max_cll && hint.hdr.max_fall > hint.hdr.max_cll)
            hint.hdr.max_fall = 0;
        apply_target_contrast(p, &hint, hint.hdr.min_luma);
        // The profile replaces the whole hint, which decides what the
        // swapchain is configured as. Never let it do that for an HDR output:
        // the profile describes the SDR desktop response, and applying it
        // would pull the swapchain back to SDR and defeat HDR entirely.
        // `hdr_output` covers a swapchain forced to PQ/scRGB on a display that
        // reports SDR (--d3d12-output-csp=pq).
        bool hdr_target = pl_color_transfer_is_hdr(hint.transfer) ||
                          p->hdr_output;
        if (p->icc_profile && !hdr_target) {
            hint = p->icc_profile->csp;
            if (opts->icc_opts->icc_use_luma) {
                p->icc_params.max_luma = 0.0f;
            } else {
                pl_color_space_nominal_luma_ex(pl_nominal_luma_params(
                    .color    = &hint,
                    .metadata = PL_HDR_METADATA_HDR10, // use only static HDR nits
                    .scaling  = PL_HDR_NITS,
                    .out_max  = &p->icc_params.max_luma,
                ));
            }
            pl_icc_update(p->pllog, &p->icc_profile, NULL, &p->icc_params);
            // Update again after possible max_luma change
            if (p->icc_profile)
                hint = p->icc_profile->csp;
        }
        external_params = set_colorspace_hint(p, &hint);
    } else if (!target_hint) {
        if (!hint.hdr.min_luma)
            hint.hdr.min_luma = target_csp.hdr.min_luma;
        external_params = set_colorspace_hint(p, NULL);
    }

    struct pl_swapchain_frame swframe;
    t_acq_start = mp_time_ns();
    bool should_draw = sw->fns->start_frame(sw, NULL); // for wayland logic
    if (!should_draw || !pl_swapchain_start_frame(p->sw, &swframe)) {
        p->frame_refused = !should_draw;
        if (frame->current) {
            // Advance the queue state to the current PTS to discard unused frames
            struct pl_queue_params qparams = *pl_queue_params(
                .pts = frame->current->pts + pts_offset,
                .radius = pl_frame_mix_radius(&params),
                .vsync_duration = can_interpolate ? frame->ideal_frame_vsync_duration : 0,
                .drift_compensation = 0,
            );
            pl_queue_update(p->queue, NULL, &qparams);
        }
        drop_pending_prepares(p);
        mp_late_frames_reset(&p->late_frames);
        return VO_FALSE;
    }
    t_acq_end = mp_time_ns();
    if (frame->planned_skips > 0 && sw->fns->skip_vsyncs)
        sw->fns->skip_vsyncs(sw, frame->planned_skips);
    if (sw->fns->gpu_idle) {
        const struct mp_late_frames_fns fns = late_frames_fns(p);
        mp_late_frames_acquired(&p->late_frames, &fns);
    }

    bool valid = false;
    p->is_interpolated = false;

    // Calculate target
    struct pl_frame target;
    pl_frame_from_swapchain(&target, &swframe);
    if (external_params)
        target.color = hint;
    // Everything below (the profile attachment, the SDR source mapping and the
    // overlays) has to agree on what the output does, so decide it once, from
    // the target the swapchain actually handed out.
    update_output_state(p, &target.color);
    bool strict_sw_params = target_hint && p->next_opts->target_hint_strict;
    apply_target_options(p, &target, hint.hdr.min_luma, strict_sw_params,
                         target_ref_luma, &target_csp);
    bool clip_gamut = pl_primaries_valid(&target.color.hdr.prim);
    clip_gamut = clip_gamut && target.color.transfer != PL_COLOR_TRC_SCRGB;
    if (clip_gamut) {
        // Ensure resulting gamut still fits inside container
        target.color.hdr.prim = pl_primaries_clip(&target.color.hdr.prim,
                                    pl_raw_primaries_get(target.color.primaries));
    }
    // Note: with an ICC profile attached this is overridden by the renderer,
    // which is why the source side is reinterpreted instead. See
    // sdr_source_transfer().
    if (target.color.transfer == PL_COLOR_TRC_SRGB && frame->current &&
        sdr_render_as_is(opts))
    {
        switch (frame->current->params.color.transfer) {
        case PL_COLOR_TRC_BT_1886:
        case PL_COLOR_TRC_GAMMA22:
        case PL_COLOR_TRC_SRGB:
            target.color.transfer = frame->current->params.color.transfer;
        }
    }
    if (target.color.transfer == PL_COLOR_TRC_SRGB) {
        // sRGB reference display is pure 2.2 power function, see IEC 61966-2-1-1999.
        if (opts->treat_srgb_as_power22 & 2)
            target.color.transfer = PL_COLOR_TRC_GAMMA22;

        // TODO: Vulkan on Wayland currently interprets VK_COLOR_SPACE_SRGB_NONLINEAR_KHR
        // in ambiguous way, depending if compositor advertises sRGB support.
        // There is currently no clear path forward to resolve this ambiguity.
        // Depending how it's resolved in Wayland Protocol, Mesa, things will
        // change.
        // See: <https://gitlab.freedesktop.org/wayland/wayland-protocols/-/merge_requests/456>
#ifdef _WIN32
        // Windows uses the sRGB piecewise function. Send piecewise sRGB to
        // Windows in HDR mode so that it can be converted to PQ, the same way
        // as mpv does internally. Note that in SDR mode, even with ACM enabled,
        // Windows assumes the display is sRGB. It doesn't perform gamma
        // conversion, or any conversions would roundtrip back to sRGB.
        // In which case the EOTF depends on the display.
        // Ideally, compositors would agree on how to handle sRGB, but I’ll
        // leave that part of the story for the reader to explore.
        // Note: Older Windows versions, without ACM, were not able to convert
        // sRGB to PQ output. We are not concerned about this case, as it would
        // look wrong anyway.
        bool target_pq = !target_unknown && target_csp.transfer == PL_COLOR_TRC_PQ;
        if (opts->treat_srgb_as_power22 & 4 && target_pq)
            target.color.transfer = PL_COLOR_TRC_SRGB;
#endif
    }
    stats_time_start(p->stats, "osd-update");
    t_osd_start = mp_time_ns();
    update_overlays(vo, p->osd_res,
                    (frame->current && opts->blend_subs) ? OSD_DRAW_OSD_ONLY : 0,
                    PL_OVERLAY_COORDS_DST_FRAME, &p->osd_state, &target, frame->current,
                    frame->current ? frame->current->params.stereo3d : 0, get_ref_luma(p),
                    true);
    stats_time_end(p->stats, "osd-update");
    t_osd_end = mp_time_ns();
    apply_crop(&target, p->dst, swframe.fbo->params.w, swframe.fbo->params.h);
    update_tm_viz(&pars->color_map_params, &target);

    struct pl_frame_mix mix = {0};
    if (frame->current) {
        // Update queue state
        struct pl_queue_params qparams = *pl_queue_params(
            .pts = frame->current->pts + pts_offset,
            .radius = pl_frame_mix_radius(&params),
            .vsync_duration = can_interpolate ? frame->ideal_frame_vsync_duration : 0,
            .interpolation_threshold = opts->interpolation_threshold,
            .drift_compensation = 0,
        );

        // Depending on the vsync ratio, we may be up to half of the vsync
        // duration before the current frame time. This works fine because
        // pl_queue will have this frame, unless it's after a reset event. In
        // this case, start from the first available frame.
        struct pl_source_frame first;
        if (pl_queue_peek(p->queue, 0, &first) && qparams.pts < first.pts) {
            if (first.pts != frame->current->pts)
                MP_VERBOSE(vo, "Current PTS(%f) != VPTS(%f)\n", frame->current->pts, first.pts);
            MP_VERBOSE(vo, "Clamping first frame PTS from %f to %f\n", qparams.pts, first.pts);
            qparams.pts = first.pts;
        }
        p->last_pts = qparams.pts;

        switch (pl_queue_update(p->queue, &mix, &qparams)) {
        case PL_QUEUE_ERR:
            MP_ERR(vo, "Failed updating frames!\n");
            goto done;
        case PL_QUEUE_EOF:
            abort(); // we never signal EOF
        case PL_QUEUE_MORE:
            // This is expected to happen semi-frequently near the start and
            // end of a file, so only log it at high verbosity and move on.
            if (!frame->still)
                MP_DBG(vo, "Render queue underrun.\n");
            break;
        case PL_QUEUE_OK:
            break;
        }

        // Update source crop and overlays on all existing frames. We
        // technically own the `pl_frame` struct so this is kosher. This could
        // be partially avoided by instead flushing the queue on resizes, but
        // doing it this way avoids unnecessarily re-uploading frames.
        for (int i = 0; i < mix.num_frames; i++) {
            struct pl_frame *image = (struct pl_frame *) mix.frames[i];
            struct mp_image *mpi = image->user_data;
            struct frame_priv *fp = mpi->priv;
            apply_crop(image, p->src, vo->params->w, vo->params->h);
            // Re-derive this every draw instead of at map time, so that a
            // profile or option change takes effect on queued frames too.
            enum pl_color_transfer sdr_trc = sdr_source_transfer(p, fp->src_trc);
            image->color.transfer = sdr_trc ? sdr_trc : fp->src_trc;
            if (opts->blend_subs) {
                if (frame->redraw)
                    p->osd_sync++;
                if (fp->osd_sync < p->osd_sync) {
                    float w = pl_rect_w(opts->blend_subs == BLEND_SUBS_VIDEO ? image->crop : target.crop);
                    float h = pl_rect_h(opts->blend_subs == BLEND_SUBS_VIDEO ? image->crop : target.crop);
                    float rx = w / pl_rect_w(image->crop);
                    float ry = h / pl_rect_h(image->crop);
                    struct mp_osd_res res = {
                        .w = w,
                        .h = h,
                        .ml = -image->crop.x0 * rx,
                        .mr = (image->crop.x1 - vo->params->w) * rx,
                        .mt = -image->crop.y0 * ry,
                        .mb = (image->crop.y1 - vo->params->h) * ry,
                        .display_par = 1.0,
                    };
                    enum pl_overlay_coords rel = opts->blend_subs == BLEND_SUBS_VIDEO
                        ? PL_OVERLAY_COORDS_SRC_CROP : PL_OVERLAY_COORDS_DST_CROP;
                    stats_time_start(p->stats, "osd-blend-update");
                    update_overlays(vo, res, OSD_DRAW_SUB_ONLY,
                                    rel, &fp->subs, image, mpi,
                                    mpi->params.stereo3d, get_ref_luma(p), true);
                    stats_time_end(p->stats, "osd-blend-update");
                    fp->osd_sync = p->osd_sync;
                }
            } else {
                // Disable overlays when blend_subs is disabled
                image->num_overlays = 0;
                fp->osd_sync = 0;
            }

            // Update the frame signature to include the current OSD sync
            // value when source overlays are present, in order to
            // disambiguate between identical frames with modified OSD. Shift
            // the OSD sync value by a lot to avoid collisions with low
            // signature values. A frame with no source overlays is unaffected
            // by OSD atlas changes, so leave its signature stable; otherwise a
            // redraw would strand a valid PRE result under the old signature.
            //
            // This is safe to do because `pl_frame_mix.signature` lives in
            // temporary memory that is only valid for this `pl_queue_update`.
            uint64_t queue_signature = mix.signatures[i];
            // Reserve zero for the no-overlay case. This keeps a source frame
            // carrying overlays distinct even before its first OSD refresh
            // has assigned a non-zero sync value.
            uint64_t osd_signature = image->num_overlays
                                    ? (fp->osd_sync | 1) : 0;
            uint64_t effective_signature = queue_signature ^
                                            (osd_signature << 48);
            // Ahead-of-time PRE deliberately renders without source overlays.
            // Keep its base signature in that case; if overlays are present,
            // leave the pending entry keyed by the base signature so this mix
            // misses it and performs the correct full render with OSD.
            if (!image->num_overlays)
                update_pending_prepare_signature(p, queue_signature,
                                                 effective_signature);
            ((uint64_t *) mix.signatures)[i] = effective_signature;
        }

        // Update dynamic hook parameters
        for (int i = 0; i < pars->params.num_hooks; i++)
            update_hook_opts_dynamic(p, p->hooks[i], frame->current);
    }

    // Render frame
    stats_time_start(p->stats, "render");
    t_rnd_start = mp_time_ns();

    // One-time startup warmup: run the full per-frame pipeline for every
    // frame in the first mix whose source decode is complete, then wait for
    // the GPU, so the first present is a cache hit. This absorbs the
    // first-frame shader compilation and cache-fill stalls into the pre-start
    // window instead of the present path, which otherwise causes
    // drops/delayed/mistimed frames during the first ~1.5 s. The decoder is
    // usually only a few tens of ms behind at the first draw (demuxer
    // ramp-up), so the not-yet-decoded frames get a bounded window to finish
    // (blocking fence poll); a slow source simply skips the remaining frames
    // and their lazy fill is cheap once the shaders are compiled. Seeks are
    // not warmed at all (see reconfig).
    if (p->warmup_pending && mix.num_frames) {
        p->warmup_pending = false;
        void *tmp = talloc_new(NULL);
        const struct pl_frame **wframes =
            talloc_array(tmp, const struct pl_frame *, mix.num_frames);
        uint64_t *wsigs = mix.signatures
            ? talloc_array(tmp, uint64_t, mix.num_frames) : NULL;
        double *wtimes = mix.timestamps
            ? talloc_array(tmp, double, mix.num_frames) : NULL;

        struct pl_frame_mix warmup = mix;
        warmup.frames = wframes;
        warmup.signatures = wsigs;
        warmup.timestamps = wtimes;
        if (warmup.vsync_duration <= 0) {
            warmup.vsync_duration =
                frame->display_synced && frame->vsync_interval > 0 &&
                frame->ideal_frame_duration > 0
                ? frame->vsync_interval / frame->ideal_frame_duration : 1.0;
        }

        int64_t deadline = mp_time_ns() + MP_TIME_S_TO_NS(0.15);
        int n = 0;
        for (int i = 0; i < mix.num_frames; i++) {
            const struct pl_frame *img = mix.frames[i];
            int64_t remain = deadline - mp_time_ns();
            if (remain <= 0)
                break;
            bool ready = true;
            // Hardware frames only get their textures once libplacebo acquires
            // them, so there is nothing to poll. They were submitted to the
            // decoder long ago, and rendering them waits on their fence.
            for (int k = 0; !img->acquire && k < img->num_planes; k++) {
                pl_tex tex = img->planes[k].texture;
                if (!tex || pl_tex_poll(p->gpu, tex, remain)) {
                    ready = false;
                    break;
                }
            }
            if (ready) {
                wframes[n] = img;
                if (wsigs)
                    wsigs[n] = mix.signatures[i];
                if (wtimes)
                    wtimes[n] = mix.timestamps[i];
                n++;
            }
        }
        warmup.num_frames = n;

        if (n && pl_render_image_prepare(p->rr, &warmup, &target, &params,
                                         PL_PREPARE_FULL))
        {
            pl_gpu_flush(p->gpu);
            pl_gpu_finish(p->gpu);
        }
        talloc_free(tmp);
    }

    bool render_ok = pl_render_image_mix(p->rr, &mix, &target, &params);
    stats_time_end(p->stats, "render");
    t_rnd_end = mp_time_ns();
    if (!render_ok) {
        MP_ERR(vo, "Failed rendering frame!\n");
        goto done;
    }

    // Snapshot the target geometry/colorspace and render parameters for the
    // ahead-of-time frame prepare in flip_page. The planes are dropped (they
    // reference the swapchain buffer that is about to be presented); the
    // prepare call creates its own temporary render target.
    p->prep_target = (struct pl_frame){0};
    p->prep_target.crop = target.crop;
    p->prep_target.rotation = target.rotation;
    p->prep_target.color = target.color;
    p->prep_target.repr = target.repr;
    p->prep_target.icc = target.icc;
    p->prep_target.profile = target.profile;
    p->prep_target.lut = target.lut;
    p->prep_target.lut_type = target.lut_type;
    p->prep_params = params;
    p->prep_vsync_duration = mix.vsync_duration > 0 ? mix.vsync_duration
        : (frame->display_synced && frame->vsync_interval > 0 &&
           frame->ideal_frame_duration > 0
           ? frame->vsync_interval / frame->ideal_frame_duration : 1.0);
    p->prep_split_phases = vo_frame_split_prepare(frame);
    // An output-state transition requests a renderer flush on the next draw.
    // Do not let the intervening flip prepare entries against the old cache
    // generation; the next draw will snapshot a fresh generation instead.
    p->prep_valid = !p->flush_cache;

    struct pl_frame ref_frame;
    pl_frames_infer_mix(p->rr, &mix, &target, &ref_frame);

    mp_mutex_lock(&vo->params_mutex);
    p->target_params = (struct mp_image_params){
        .imgfmt_name = swframe.fbo->params.format
                        ? swframe.fbo->params.format->name : NULL,
        .w = mp_rect_w(p->dst),
        .h = mp_rect_h(p->dst),
        .color = target.color,
        .repr = target.repr,
        .rotate = target.rotation,
    };
    vo->target_params = &p->target_params;

    if (vo->params) {
        // Augment metadata with the peak detection results
        vo->has_peak_detect_values = pl_renderer_get_hdr_metadata(p->rr, &vo->params->color.hdr);
    }
    mp_mutex_unlock(&vo->params_mutex);

    p->is_interpolated = pts_offset != 0 && mix.num_frames > 1;
    if (frame->current)
        drop_drawn_prepares(p, frame->frame_id);
    valid = true;
    // fall through

done:
    if (!valid)
        drop_pending_prepares(p);
    if (!valid) // clear with purple to indicate error
        pl_tex_clear(gpu, swframe.fbo, (float[4]){ 0.5, 0.0, 1.0, 1.0 });

    pl_gpu_flush(gpu);
    mp_late_frames_submitted(&p->late_frames, mp_time_ns());
    p->frame_pending = true;
    perfprofiling_frame_phases(vo, (t_acq_end - t_acq_start) / 1000,
                               (t_osd_end - t_osd_start) / 1000,
                               (t_rnd_end - t_rnd_start) / 1000);
    return VO_TRUE;
}

// Pre-render newly pushed source frames into the renderer's frame cache,
// immediately after the current frame was presented. The fill work is
// submitted right away so it overlaps the present queue drain on the GPU,
// and the subsequent `pl_render_image_mix` calls only have to blend the
// cached results - which keeps the per-present cost low enough for a
// swapchain with a small present queue (e.g. depth 2) on content whose
// per-frame pipeline is slower than one vsync.
static void prepare_frames_ahead(struct vo *vo)
{
    struct priv *p = vo->priv;
    if (!p->num_pending_prepare || !p->prep_valid)
        return;

    // Split the per-frame pipeline across the flip so neither submission
    // exceeds the depth-2 present budget:
    // - POST (downscale + tone map -> frame cache): one flip after PRE, before
    //   the frame's first redraw. A valid PRE result lets this phase avoid
    //   reacquiring the source frame entirely.
    // - PRE  (raw-plane peak histogram + deband/chroma/color decode ->
    //   pre-stage texture): when the frame is pushed, ~2 vsyncs before its
    //   display window. The peak dispatch runs while PRE already owns the
    //   source frame, so PEAK and PRE do not issue duplicate decoder waits.
    //   This requires the decoder to run ahead (vd-queue), so the frame is
    //   pushed early enough.
    if (p->prep_vsync_duration <= 0)
        return;

    // When each source frame spans at least two refreshes, run at most one
    // prepare phase per flip (POST on one flip, PRE on the next) so a single flip
    // never submits a full frame's PRE+POST back-to-back and overflows one refresh
    // slot (which also pushes managed VRR into Present(1) cooldowns). Run both
    // while there is a backlog.
    int phases = 0;
    for (int i = 0; i < p->num_pending_prepare; i++)
        phases += p->pending_prepare[i].pre_done ? 1 : 2;
    bool one_phase = vo_prepare_one_phase(p->prep_split_phases, phases);

    bool any = false;
    struct pl_frame frames[MP_ARRAY_SIZE(p->pending_prepare)];
    const struct pl_frame *frame_ptrs[MP_ARRAY_SIZE(frames)];
    uint64_t signatures[MP_ARRAY_SIZE(frames)];
    double timestamps[MP_ARRAY_SIZE(frames)] = {0};
    struct pending_prepare *pre_entry = NULL;

    for (int pass = 0; pass < 2; pass++) {
        enum pl_prepare_phase phase = pass == 0 ? PL_PREPARE_POST
                                                : PL_PREPARE_PRE;
        // Frame synthesis consumes only the PRE-stage composites of the two
        // bracketing endpoints and runs POST on its own synthesized composite;
        // pre-rendering POST for real frames would populate a cache entry
        // that synthesized vsyncs never read.
        if (phase == PL_PREPARE_POST && p->prep_params.frame_synth)
            continue;
        int n = 0;

        // Plain playback uses one pre-stage pool slot, so only one new frame
        // per flip can hold it; a second PRE would evict the first before its
        // POST consumed the composite.
        int limit = phase == PL_PREPARE_POST ? MP_ARRAY_SIZE(frames) : 1;

        for (int i = 0; i < p->num_pending_prepare && n < limit; i++) {
            struct pending_prepare *pp = &p->pending_prepare[i];
            bool want_pre = phase != PL_PREPARE_POST;
            if (want_pre == pp->pre_done)
                continue; // POST: only pre_done frames; PRE: only new ones

            struct pl_frame frame;
            if (!map_pending_prepare(p, pp, &frame))
                continue;
            apply_crop(&frame, p->src, vo->params->w, vo->params->h);
            // Must match the draw path exactly: the result lands in the
            // renderer's frame cache under `pp->signature`, so a different
            // source transfer here would be blended in later as-is.
            enum pl_color_transfer sdr_trc =
                sdr_source_transfer(p, frame.color.transfer);
            if (sdr_trc)
                frame.color.transfer = sdr_trc;
            frame.num_overlays = 0; // overlays (blend-subs) stay in the lazy fill
            frames[n] = frame;
            frame_ptrs[n] = &frames[n];
            signatures[n] = pp->signature;
            if (phase == PL_PREPARE_PRE)
                pre_entry = pp;
            n++;
        }

        if (!n)
            continue;

        struct pl_frame_mix mix = {
            .num_frames = n,
            .frames = frame_ptrs,
            .signatures = signatures,
            .timestamps = timestamps,
            .vsync_duration = p->prep_vsync_duration,
        };

        bool prepared = pl_render_image_prepare(p->rr, &mix, &p->prep_target,
                                                &p->prep_params, phase);
        if (!prepared)
            MP_VERBOSE(vo, "Failed pre-rendering frame cache entry\n");
        if (phase == PL_PREPARE_PRE && pre_entry) {
            if (prepared)
                pre_entry->pre_done = true;
            else
                retire_pending_prepare(p, pre_entry);
        }
        any = true;
        if (one_phase)
            break;
    }

    // Retire the entries that were already PRE'd and consumed by POST; keep
    // the one entry PRE'd during this call for the next flip's POST, along
    // with entries whose PRE phase has not run yet. In particular, do not mark
    // every new entry as pre_done here: the PRE phase is deliberately limited
    // to one frame, and falsely completing the rest would make POST fall back
    // to a full render. Entries that lost their image (a failed map or
    // prepare) are retired as well.
    int kept = 0;
    for (int i = 0; i < p->num_pending_prepare; i++) {
        struct pending_prepare *pp = &p->pending_prepare[i];
        if (!pp->mpi || (pp->pre_done && (p->prep_params.frame_synth || pp != pre_entry))) {
            retire_pending_prepare(p, pp);
            continue;
        }
        p->pending_prepare[kept++] = *pp;
    }
    for (int i = kept; i < p->num_pending_prepare; i++)
        p->pending_prepare[i] = (struct pending_prepare) {0};
    p->num_pending_prepare = kept;

    // Submit immediately so the fill overlaps the acquire wait of the next
    // draw instead of delaying a later present.
    if (any)
        pl_gpu_flush(p->gpu);
}

static void flip_page(struct vo *vo)
{
    struct priv *p = vo->priv;
    struct ra_swapchain *sw = p->ra_ctx->swapchain;

    // The flip phases are profiled separately: a stalled render queue shows
    // up as CPU time here (submission waits for a command allocator the GPU
    // still owns), and without the split there is no way to tell that from
    // present pacing or from the ahead-of-time prepare.
    int64_t t_submit = mp_time_ns();
    bool presented = false;
    if (p->frame_pending) {
        bool submitted = pl_swapchain_submit_frame(p->sw);
        if (!submitted)
            MP_ERR(vo, "Failed presenting frame!\n");
        p->frame_pending = false;
        if (submitted) {
            presented = true;
            if (sw->fns->frame_done) {
                const struct mp_late_frames_fns fns = late_frames_fns(p);
                mp_late_frames_finish(&p->late_frames, &fns);
            }
            mp_late_frames_presented(&p->late_frames);
        } else {
            mp_late_frames_reset(&p->late_frames);
        }
    }
    p->frame_skipped_swap = !presented;

    // Backends that refuse to draw expect this call nevertheless. Wayland waits for
    // the compositor in it, and D3D12 does not present then.
    int64_t t_swap = mp_time_ns();
    if (presented || p->frame_refused)
        sw->fns->swap_buffers(sw);
    p->frame_refused = false;
    if (!presented) {
        int64_t until = vo_frame_no_present_until(p->flip_vsync > 0, p->flip_vsync,
                                                  p->last_flip);
        int64_t wait = until - mp_time_ns();
        if (wait > 0)
            mp_sleep_ns(wait);
    }
    p->last_flip = mp_time_ns();

    int64_t t_prep = mp_time_ns();
    if (presented)
        prepare_frames_ahead(vo);

    int64_t t_end = mp_time_ns();
    perfprofiling_frame_flip_phases(vo, (t_swap - t_submit) / 1000,
                                    (t_prep - t_swap) / 1000,
                                    (t_end - t_prep) / 1000);
}

static void get_vsync(struct vo *vo, struct vo_vsync_info *info)
{
    struct priv *p = vo->priv;
    struct ra_swapchain *sw = p->ra_ctx->swapchain;
    if (p->frame_skipped_swap) {
        p->frame_skipped_swap = false;
        info->last_queue_display_time = mp_time_ns();
        info->skipped_vsyncs = 0;
        info->skipped_vsyncs_confirmed = true;
        info->timing_discontinuity = true;
        mp_late_frames_reset(&p->late_frames);
        return;
    }
    if (sw->fns->get_vsync)
        sw->fns->get_vsync(sw, info);
    if (info->timing_discontinuity) {
        mp_late_frames_reset(&p->late_frames);
    } else if (info->skipped_vsyncs_confirmed && info->skipped_vsyncs > 0) {
        mp_late_frames_missed(&p->late_frames);
    }
}

static int query_format(struct vo *vo, int format)
{
    struct priv *p = vo->priv;
    if (ra_hwdec_get(&p->hwdec_ctx, format))
        return true;

    bool supported = format_supported(vo, format, false);
    if (!supported)
        supported = format_supported(vo, format, true);

    return supported;
}

static void resize(struct vo *vo)
{
    struct priv *p = vo->priv;
    struct mp_rect src, dst;
    struct mp_osd_res osd;
    // Even when the logical rectangles stay equal, gpu_ctx_resize() below may
    // replace the swapchain target. A pending PRE/POST snapshot must not use
    // that old target on the next flip.
    p->prep_valid = false;
    vo_get_src_dst_rects(vo, &src, &dst, &osd);
    bool target_resized = mp_rect_w(p->dst) != mp_rect_w(dst) ||
                          mp_rect_h(p->dst) != mp_rect_h(dst);
    if (target_resized)
        mp_late_frames_resized(&p->late_frames);
    else
        mp_late_frames_reset(&p->late_frames);
    if (vo->dwidth && vo->dheight) {
        gpu_ctx_resize(p->context, vo->dwidth, vo->dheight);
        vo->want_redraw = true;
    }

    if (mp_rect_equals(&p->src, &src) &&
        mp_rect_equals(&p->dst, &dst) &&
        osd_res_equals(p->osd_res, osd))
        return;

    p->osd_sync++;
    p->osd_res = osd;
    p->src = src;
    p->dst = dst;
}

static int reconfig(struct vo *vo, struct mp_image_params *params)
{
    struct priv *p = vo->priv;
    // A reconfiguration may replace the hwdec mapper and the target
    // resources. Pending entries retain mapper-owned metadata, so retire them
    // before handing the device to the new configuration.
    drop_pending_prepares(p);
    p->prep_valid = false;
    if (params && !IMGFMT_IS_HWACCEL(params->imgfmt)) {
        if (!p->hwdec.owner)
            slot_uninit(p, &p->hwdec);
        if (!p->el_hwdec.owner)
            slot_uninit(p, &p->el_hwdec);
    }
    if (!p->ra_ctx->fns->reconfig(p->ra_ctx))
        return -1;

    // Warm the render pipeline (shader compile + frame-cache fill) before the
    // first present of this playback session, so the startup transient does
    // not land on the present path. Seeks are deliberately not warmed: the
    // added latency would slow seeking, and their transient is small anyway
    // because the shaders are already compiled.
    p->warmup_pending = true;

    resize(vo);
    mp_mutex_lock(&vo->params_mutex);
    vo->target_params = NULL;
    mp_mutex_unlock(&vo->params_mutex);
    return 0;
}

static uint32_t icc_rb32(const uint8_t *d)
{
    return (uint32_t) d[0] << 24 | (uint32_t) d[1] << 16 |
           (uint32_t) d[2] << 8 | d[3];
}

// Whether the profile installs a transfer correction into the display pipeline
// itself, through an "MHC2" tag. Windows programs that tag's matrix and 1D
// LUTs into the hardware, so the correction applies to everything on screen,
// including what we present, and it is calibrated against what Windows
// composites for SDR content, i.e. the piecewise sRGB curve. The community
// "sRGB to gamma 2.2" profiles are exactly this: a non-identity LUT that
// re-maps the desktop's SDR response. On an HDR target our own SDR values then
// have to be encoded the way Windows encodes them, or the correction lands
// twice. See --sdr-in-hdr-transfer.
//
// Only the presence of a non-identity transfer LUT is detected; what the curve
// does is deliberately not interpreted. A matrix-only tag (a gamut clamp)
// leaves the transfer alone and does not count.
static bool icc_has_display_lut(struct bstr icc)
{
    const uint8_t *d = (const uint8_t *) icc.start;
    size_t len = icc.len;
    if (len < 132)
        return false;

    uint32_t num_tags = icc_rb32(d + 128);
    if (num_tags > (len - 132) / 12)
        return false;

    for (uint32_t i = 0; i < num_tags; i++) {
        const uint8_t *entry = d + 132 + i * 12;
        if (memcmp(entry, "MHC2", 4) != 0)
            continue;

        uint32_t off = icc_rb32(entry + 4), size = icc_rb32(entry + 8);
        // Tag layout: signature, reserved, LUT entry count, min/peak CLL,
        // then tag-relative offsets to the matrix and the R/G/B curves.
        if (off > len || size < 36 || size > len - off)
            return false;
        const uint8_t *tag = d + off;
        uint32_t entries = icc_rb32(tag + 8);
        if (entries < 2)
            return false;

        for (int ch = 0; ch < 3; ch++) {
            uint32_t curve = icc_rb32(tag + 24 + ch * 4);
            if (curve > size || size - curve < 8)
                return false;
            const uint8_t *lut = tag + curve;
            if (memcmp(lut, "sf32", 4) != 0)
                return false;
            if ((size - curve - 8) / 4 < entries)
                return false;
            lut += 8;
            for (uint32_t k = 0; k < entries; k++) {
                float value = (float) (int32_t) icc_rb32(lut + 4 * k) / 65536.0f;
                float identity = (float) k / (entries - 1);
                if (fabsf(value - identity) > 0.01f)
                    return true;
            }
        }
        return false;
    }

    return false;
}

// Takes over ownership of `icc`. Can be used to unload profile (icc.len == 0)
static bool update_icc(struct priv *p, struct bstr icc)
{
    struct pl_icc_profile profile = {
        .data = icc.start,
        .len  = icc.len,
    };

    pl_icc_profile_compute_signature(&profile);

    uint64_t prev_sig = p->icc_profile ? p->icc_profile->signature : 0;
    bool ok = pl_icc_update(p->pllog, &p->icc_profile, &profile, &p->icc_params);
    bool display_lut = ok && p->icc_profile && icc_has_display_lut(icc);
    talloc_free(icc.start);

    if (display_lut != p->icc_display_lut) {
        p->icc_display_lut = display_lut;
        p->sdr_src_trc = p->sdr_dst_trc = PL_COLOR_TRC_UNKNOWN;
        p->flush_cache = true;
        MP_VERBOSE(p, "Display profile %s a hardware transfer LUT (MHC2).\n",
                   display_lut ? "installs" : "does not install");
    }

    if ((p->icc_profile ? p->icc_profile->signature : 0) != prev_sig) {
        // The profile decides how SDR sources are decoded, so frames cached
        // with the previous mapping are stale. See sdr_source_transfer().
        p->flush_cache = true;
        p->sdr_src_trc = p->sdr_dst_trc = PL_COLOR_TRC_UNKNOWN;
        // Keep the applied state in sync even if no frame is drawn in between
        // (screenshots take the same path).
        p->icc_active = p->icc_profile && !p->hdr_output;
    }

    // `prep_target.icc` can point at the profile object replaced above. Force
    // a fresh draw before any ahead-of-time prepare can use that snapshot.
    p->prep_valid = false;

    return ok;
}

// Returns whether the ICC profile was updated (even on failure)
static bool update_auto_profile(struct priv *p, int *events)
{
    const struct gl_video_opts *opts = p->opts_cache->opts;
    if (!opts->icc_opts || !opts->icc_opts->profile_auto || p->icc_path)
        return false;

    MP_VERBOSE(p, "Querying ICC profile...\n");
    bstr icc = {0};
    int r = p->ra_ctx->fns->control(p->ra_ctx, events, VOCTRL_GET_ICC_PROFILE, &icc);

    if (r != VO_NOTAVAIL) {
        if (r == VO_FALSE) {
            MP_WARN(p, "Could not retrieve an ICC profile.\n");
        } else if (r == VO_NOTIMPL) {
            MP_ERR(p, "icc-profile-auto not implemented on this platform.\n");
        }

        update_icc(p, icc);
        return true;
    }

    return false;
}

static void video_screenshot(struct vo *vo, struct voctrl_screenshot *args)
{
    struct priv *p = vo->priv;
    pl_options pars = p->pars;
    pl_gpu gpu = p->gpu;
    pl_tex fbo = NULL;
    args->res = NULL;

    update_options(vo);
    struct pl_render_params params = pars->params;
    params.info_callback = NULL;
    params.skip_caching_single_frame = true;
    params.preserve_mixing_cache = false;
    params.frame_mixer = NULL;

    struct pl_peak_detect_params peak_params;
    if (params.peak_detect_params) {
        peak_params = *params.peak_detect_params;
        params.peak_detect_params = &peak_params;
        peak_params.allow_delayed = false;
    }

    // Retrieve the current frame from the frame queue
    struct pl_frame_mix mix;
    enum pl_queue_status status;
    struct pl_queue_params qparams = *pl_queue_params(
        .pts = p->last_pts,
        .drift_compensation = 0,
    );
    status = pl_queue_update(p->queue, &mix, &qparams);
    mp_assert(status != PL_QUEUE_EOF);
    if (status == PL_QUEUE_ERR) {
        MP_ERR(vo, "Unknown error occurred while trying to take screenshot!\n");
        return;
    }
    if (!mix.num_frames) {
        MP_ERR(vo, "No frames available to take screenshot of, is a file loaded?\n");
        return;
    }

    // Passing an interpolation radius of 0 guarantees that the first frame in
    // the resulting mix is the correct frame for this PTS
    struct pl_frame image = *(struct pl_frame *) mix.frames[0];
    struct mp_image *mpi = image.user_data;

    // Clear reference luminance before taking a screenshot, we want screenshot
    // to be independent of the system reference luminance.
    if (!pl_color_transfer_is_hdr(image.color.transfer))
        image.color.hdr.max_luma = 0;

    // The queued frame still carries the reinterpretation the last draw applied
    // to it (see sdr_source_transfer()), which only holds for a window-mode
    // screenshot: those reproduce the output, the others encode the source into
    // a file and must keep its own transfer.
    struct frame_priv *fp = mpi->priv;
    enum pl_color_transfer sdr_trc = args->scaled ?
        sdr_source_transfer(p, fp->src_trc) : PL_COLOR_TRC_UNKNOWN;
    image.color.transfer = sdr_trc ? sdr_trc : fp->src_trc;

    struct mp_rect src = p->src, dst = p->dst;
    struct mp_osd_res osd = p->osd_res;
    if (!args->scaled) {
        int w, h;
        mp_image_params_get_dsize(&mpi->params, &w, &h);
        if (w < 1 || h < 1)
            return;

        int src_w = mpi->params.w;
        int src_h = mpi->params.h;
        src = (struct mp_rect) {0, 0, src_w, src_h};
        dst = (struct mp_rect) {0, 0, w, h};

        if (mp_image_crop_valid(&mpi->params))
            src = mpi->params.crop;

        if (mpi->params.rotate % 180 == 90) {
            MPSWAP(int, w, h);
            MPSWAP(int, src_w, src_h);
        }
        mp_rect_rotate(&src, src_w, src_h, mpi->params.rotate);
        mp_rect_rotate(&dst, w, h, mpi->params.rotate);

        osd = (struct mp_osd_res) {
            .display_par = 1.0,
            .w = mp_rect_w(dst),
            .h = mp_rect_h(dst),
        };
    }

    // Create target FBO, try high bit depth first
    int mpfmt;
    for (int depth = args->high_bit_depth ? 16 : 8; depth; depth -= 8) {
        if (depth == 16) {
            mpfmt = IMGFMT_RGBA64;
        } else {
            mpfmt = p->ra_ctx->opts.want_alpha ? IMGFMT_RGBA : IMGFMT_RGB0;
        }
        pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, depth, depth,
                                 PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
        if (!fmt)
            continue;

        fbo = pl_tex_create(gpu, pl_tex_params(
            .w = osd.w,
            .h = osd.h,
            .format = fmt,
            .blit_dst = true,
            .renderable = true,
            .host_readable = true,
            .storable = fmt->caps & PL_FMT_CAP_STORABLE,
        ));
        if (fbo)
            break;
    }

    if (!fbo) {
        MP_ERR(vo, "Failed creating target FBO for screenshot!\n");
        return;
    }

    struct pl_frame target = {
        .repr = pl_color_repr_rgb,
        .num_planes = 1,
        .planes[0] = {
            .texture = fbo,
            .components = 4,
            .component_mapping = {0, 1, 2, 3},
        },
    };

    const struct gl_video_opts *opts = p->opts_cache->opts;
    if (args->scaled) {
        // Apply target LUT, ICC profile and CSP override only in window mode
        apply_target_options(p, &target, 0, false, 0, NULL);
    } else if (args->native_csp) {
        target.color = image.color;
    } else {
        target.color = pl_color_space_srgb;
    }

    // sRGB reference display is pure 2.2 power function, see IEC 61966-2-1-1999.
    // Round-trip back to sRGB if the source is also sRGB. In other cases, we
    // use piecewise sRGB transfer function, as this is likely the be expected
    // for file encoding.
    if (opts->treat_srgb_as_power22 & 1 &&
        target.color.transfer == PL_COLOR_TRC_SRGB &&
        mpi->params.color.transfer == PL_COLOR_TRC_SRGB)
    {
        target.color.transfer = PL_COLOR_TRC_GAMMA22;
    }

    apply_crop(&image, src, mpi->params.w, mpi->params.h);
    apply_crop(&target, dst, fbo->params.w, fbo->params.h);
    update_tm_viz(&pars->color_map_params, &target);

    int osd_flags = 0;
    if (!args->subs)
        osd_flags |= OSD_DRAW_OSD_ONLY;
    if (!args->osd)
        osd_flags |= OSD_DRAW_SUB_ONLY;

    if (opts->blend_subs) {
        float w = pl_rect_w(opts->blend_subs == BLEND_SUBS_VIDEO ? image.crop : target.crop);
        float h = pl_rect_h(opts->blend_subs == BLEND_SUBS_VIDEO ? image.crop : target.crop);
        float rx = w / pl_rect_w(image.crop);
        float ry = h / pl_rect_h(image.crop);
        struct mp_osd_res res = {
            .w = w,
            .h = h,
            .ml = -image.crop.x0 * rx,
            .mr = (image.crop.x1 - vo->params->w) * rx,
            .mt = -image.crop.y0 * ry,
            .mb = (image.crop.y1 - vo->params->h) * ry,
            .display_par = 1.0,
        };
        enum pl_overlay_coords rel = opts->blend_subs == BLEND_SUBS_VIDEO
            ? PL_OVERLAY_COORDS_SRC_CROP : PL_OVERLAY_COORDS_DST_CROP;
        update_overlays(vo, res, osd_flags,
                        rel, &fp->subs, &image, mpi,
                        mpi->params.stereo3d, 0, args->scaled);
    } else {
        // Disable overlays when blend_subs is disabled
        update_overlays(vo, osd, osd_flags, PL_OVERLAY_COORDS_DST_FRAME,
                        &p->osd_state, &target, mpi,
                        mpi->params.stereo3d, 0, args->scaled);
        image.num_overlays = 0;
    }

    if (!pl_render_image(p->rr, &image, &target, &params)) {
        MP_ERR(vo, "Failed rendering frame!\n");
        goto done;
    }

    args->res = mp_image_alloc(mpfmt, fbo->params.w, fbo->params.h);
    if (!args->res)
        goto done;

    args->res->params.color.primaries = target.color.primaries;
    args->res->params.color.transfer = target.color.transfer;
    args->res->params.repr.levels = target.repr.levels;
    args->res->params.color.hdr = target.color.hdr;
    if (args->scaled)
        args->res->params.p_w = args->res->params.p_h = 1;

    bool ok = pl_tex_download(gpu, pl_tex_transfer_params(
        .tex = fbo,
        .ptr = args->res->planes[0],
        .row_pitch = args->res->stride[0],
    ));

    if (!ok)
        TA_FREEP(&args->res);

    // fall through
done:
    pl_tex_destroy(gpu, &fbo);
}

static inline void copy_frame_info_to_mp(struct frame_info *pl,
                                         struct mp_frame_perf *mp,
                                         struct mp_pass_perf *hwdec_perf,
                                         struct mp_pass_perf *sw_upload_perf)
{
    static_assert(MP_ARRAY_SIZE(pl->info) == MP_ARRAY_SIZE(mp->perf), "");
    mp_assert(pl->count <= VO_PASS_PERF_MAX);

    struct mp_pass_perf *perf = mp->perf;
    char (*desc)[VO_PASS_DESC_MAX_LEN] = mp->desc;
    struct mp_pass_perf *perf_end = perf + VO_PASS_PERF_MAX;

    if (hwdec_perf && hwdec_perf->count > 0) {
        *perf++ = *hwdec_perf;
        snprintf(*desc, sizeof(*desc), "map frame (hwdec)");
        desc++;
    }

    if (sw_upload_perf && sw_upload_perf->count > 0) {
        *perf++ = *sw_upload_perf;
        snprintf(*desc, sizeof(*desc), "upload frame");
        desc++;
    }

    for (int i = 0; i < pl->count && perf < perf_end; ++i) {
        const struct pl_dispatch_info *pass = &pl->info[i];

        static_assert(VO_PERF_SAMPLE_COUNT >= MP_ARRAY_SIZE(pass->samples), "");
        mp_assert(pass->num_samples <= MP_ARRAY_SIZE(pass->samples));

        perf->count = MPMIN(pass->num_samples, VO_PERF_SAMPLE_COUNT);
        memcpy(perf->samples, pass->samples, perf->count * sizeof(pass->samples[0]));
        perf->last = pass->last;
        perf->peak = pass->peak;
        perf->avg = pass->average;

        strncpy(*desc, pass->shader->description, sizeof(*desc) - 1);
        (*desc)[sizeof(*desc) - 1] = '\0';
        perf++;
        desc++;
    }

    mp->count = perf - mp->perf;
}

static void update_ra_ctx_options(struct vo *vo, struct ra_ctx_opts *ctx_opts)
{
    struct priv *p = vo->priv;
    struct gl_video_opts *gl_opts = p->opts_cache->opts;
    bool border_alpha = (p->next_opts->border_background == BACKGROUND_COLOR &&
                         gl_opts->background_color.a != 255) ||
                         p->next_opts->border_background == BACKGROUND_NONE;
    ctx_opts->want_alpha = (gl_opts->background == BACKGROUND_COLOR &&
                            gl_opts->background_color.a != 255) ||
                            gl_opts->background == BACKGROUND_NONE ||
                            border_alpha;
}

static int control(struct vo *vo, uint32_t request, void *data)
{
    struct priv *p = vo->priv;

    switch (request) {
    case VOCTRL_SET_PANSCAN:
        resize(vo);
        return VO_TRUE;
    case VOCTRL_PAUSE:
        // Managed VRR suspends itself while paused (a paused frame has no
        // cadence to declare), but that happens in the swapchain's
        // per-present state machine - and a paused player may never present
        // again (unless paused refresh keeps it presenting). Force one redraw
        // so the swapchain leaves tearing presentation now rather than at the
        // next unrelated one - the same reason interpolation asks for one here.
        if (p->is_interpolated || vo_get_vrr_active(vo))
            vo->want_redraw = true;
        p->paused = true;
        return VO_TRUE;
    case VOCTRL_RESUME:
        p->paused = false;
        mp_late_frames_reset(&p->late_frames);
        if (p->ra_ctx && p->ra_ctx->fns->control) {
            int events = 0;
            p->ra_ctx->fns->control(p->ra_ctx, &events, request, data);
            vo_event(vo, events);
        }
        return VO_TRUE;

    case VOCTRL_UPDATE_RENDER_OPTS: {
        update_ra_ctx_options(vo, &p->ra_ctx->opts);
        if (p->ra_ctx->fns->update_render_opts)
            p->ra_ctx->fns->update_render_opts(p->ra_ctx);
        vo->want_redraw = true;

        // Special case for --image-lut which requires a full reset.
        int old_type = p->next_opts->image_lut.type;
        update_options(vo);
        struct user_lut image_lut = p->next_opts->image_lut;
        p->want_reset |= image_lut.opt && ((!image_lut.path && image_lut.opt) ||
                         (image_lut.path && strcmp(image_lut.path, image_lut.opt)) ||
                         (old_type != image_lut.type));

        // Also re-query the auto profile, in case `update_render_options`
        // unloaded a manually specified icc profile in favor of
        // icc-profile-auto
        int events = 0;
        update_auto_profile(p, &events);
        vo_event(vo, events);
        return VO_TRUE;
    }

    case VOCTRL_RESET:
        // Defer until the first new frame (unique ID) actually arrives
        p->want_seek_reset = true;
        // Do not allow flip_page to finish a PRE/POST pair from the old seek
        // epoch before that new frame arrives.
        drop_pending_prepares(p);
        p->prep_valid = false;
        mp_late_frames_reset(&p->late_frames);
        return VO_TRUE;

    case VOCTRL_PERFORMANCE_DATA: {
        struct voctrl_performance_data *perf = data;
        copy_frame_info_to_mp(&p->perf_fresh, &perf->fresh, &p->hwdec.perf, &p->sw_upload_perf);
        copy_frame_info_to_mp(&p->perf_redraw, &perf->redraw, NULL, NULL);
        return true;
    }

    case VOCTRL_GET_FRAME_GEN_STATUS:
        mp_mutex_lock(&p->fg_st_lock);
        *(struct voctrl_frame_gen_status *)data = p->fg_st;
        mp_mutex_unlock(&p->fg_st_lock);
        return VO_TRUE;

    case VOCTRL_SCREENSHOT:
        video_screenshot(vo, data);
        return true;

    case VOCTRL_EXTERNAL_RESIZE:
        reconfig(vo, NULL);
        return true;

    case VOCTRL_LOAD_HWDEC_API:
        ra_hwdec_ctx_load_fmt(&p->hwdec_ctx, vo->hwdec_devs, data);
        return true;
    }

    int events = 0;
    int r = p->ra_ctx->fns->control(p->ra_ctx, &events, request, data);
    if (events & VO_EVENT_ICC_PROFILE_CHANGED) {
        if (update_auto_profile(p, &events))
            vo->want_redraw = true;
    }
    if (events & VO_EVENT_RESIZE)
        resize(vo);
    if (events & VO_EVENT_EXPOSE)
        vo->want_redraw = true;
    vo_event(vo, events);

    return r;
}

static void wakeup(struct vo *vo)
{
    struct priv *p = vo->priv;
    if (p->ra_ctx && p->ra_ctx->fns->wakeup)
        p->ra_ctx->fns->wakeup(p->ra_ctx);
}

static void wait_events(struct vo *vo, int64_t until_time_ns)
{
    struct priv *p = vo->priv;
    if (p->ra_ctx && p->ra_ctx->fns->wait_events) {
        p->ra_ctx->fns->wait_events(p->ra_ctx, until_time_ns);
    } else {
        vo_wait_default(vo, until_time_ns);
    }
}

static char *cache_filepath(void *ta_ctx, char *dir, const char *prefix, uint64_t key)
{
    bstr filename = {0};
    bstr_xappend_asprintf(ta_ctx, &filename, "%s_%016" PRIx64, prefix, key);
    return mp_path_join_bstr(ta_ctx, bstr0(dir), filename);
}

static pl_cache_obj cache_load_obj(void *p, uint64_t key)
{
    struct cache *c = p;
    void *ta_ctx = talloc_new(NULL);
    pl_cache_obj obj = {0};

    if (!c->dir)
        goto done;

    char *filepath = cache_filepath(ta_ctx, c->dir, c->name, key);
    if (!filepath)
        goto done;

    if (stat(filepath, &(struct stat){0}))
        goto done;

    int64_t load_start = mp_time_ns();
    struct bstr data = stream_read_file(filepath, ta_ctx, c->global, STREAM_MAX_READ_SIZE);
    int64_t load_end = mp_time_ns();
    MP_DBG(c, "%s: key(%" PRIx64 "), size(%zu), load time(%.3f ms)\n",
           __func__, key, data.len,
           MP_TIME_NS_TO_MS(load_end - load_start));

    obj = (pl_cache_obj){
        .key = key,
        .data = talloc_steal(NULL, data.start),
        .size = data.len,
        .free = talloc_free,
    };

done:
    talloc_free(ta_ctx);
    return obj;
}

static void cache_save_obj(void *p, pl_cache_obj obj)
{
    const struct cache *c = p;
    void *ta_ctx = talloc_new(NULL);

    if (!c->dir)
        goto done;

    char *filepath = cache_filepath(ta_ctx, c->dir, c->name, obj.key);
    if (!filepath)
        goto done;

    if (!obj.data || !obj.size) {
        unlink(filepath);
        goto done;
    }

    // Don't save if already exists
    struct stat st;
    if (!stat(filepath, &st) && st.st_size == obj.size) {
        MP_DBG(c, "%s: key(%"PRIx64"), size(%zu)\n", __func__, obj.key, obj.size);
        goto done;
    }

    int64_t save_start = mp_time_ns();
    mp_save_to_file(filepath, obj.data, obj.size);
    int64_t save_end = mp_time_ns();
    MP_DBG(c, "%s: key(%" PRIx64 "), size(%zu), save time(%.3f ms)\n",
           __func__, obj.key, obj.size,
           MP_TIME_NS_TO_MS(save_end - save_start));

done:
    talloc_free(ta_ctx);
}

static void cache_init(struct vo *vo, struct cache *cache, size_t max_size,
                       const char *dir_opt)
{
    struct priv *p = vo->priv;
    const char *name = cache == &p->shader_cache ? "shader" : "icc";
    const size_t limit = cache == &p->shader_cache ? 128 << 20 : 1536 << 20;

    char *dir;
    if (dir_opt && dir_opt[0]) {
        dir = mp_get_user_path(vo, p->global, dir_opt);
    } else {
        dir = mp_find_user_file(vo, p->global, "cache", "");
    }
    if (!dir || !dir[0])
        return;

    mp_mkdirp(dir);
    *cache = (struct cache){
        .log        = p->log,
        .global     = p->global,
        .dir        = dir,
        .name       = name,
        .size_limit = limit,
        .cache = pl_cache_create(pl_cache_params(
            .log = p->pllog,
            .get = cache_load_obj,
            .set = cache_save_obj,
            .priv = cache
        )),
    };
}

struct file_entry {
    char *filepath;
    size_t size;
    time_t atime;
};

static int compare_atime(const void *a, const void *b)
{
    return (((struct file_entry *)b)->atime - ((struct file_entry *)a)->atime);
}

static void cache_uninit(struct priv *p, struct cache *cache)
{
    if (!cache->cache)
        return;

    void *ta_ctx = talloc_new(NULL);
    struct file_entry *files = NULL;
    size_t num_files = 0;
    mp_assert(cache->dir);
    mp_assert(cache->name);

    DIR *d = opendir(cache->dir);
    if (!d)
        goto done;

    struct dirent *dir;
    while ((dir = readdir(d)) != NULL) {
        char *filepath = mp_path_join(ta_ctx, cache->dir, dir->d_name);
        if (!filepath)
            continue;
        struct stat filestat;
        if (stat(filepath, &filestat))
            continue;
        if (!S_ISREG(filestat.st_mode))
            continue;
        bstr fname = bstr0(dir->d_name);
        if (!bstr_eatstart0(&fname, cache->name))
            continue;
        if (!bstr_eatstart0(&fname, "_"))
            continue;
        if (fname.len != 16) // %016x
            continue;
        MP_TARRAY_APPEND(ta_ctx, files, num_files,
                         (struct file_entry){
                             .filepath = filepath,
                             .size     = filestat.st_size,
                             .atime    = filestat.st_atime,
                         });
    }
    closedir(d);

    if (!num_files)
        goto done;

    qsort(files, num_files, sizeof(struct file_entry), compare_atime);

    time_t t = time(NULL);
    size_t cache_size = 0;
    size_t cache_limit = cache->size_limit ? cache->size_limit : SIZE_MAX;
    for (int i = 0; i < num_files; i++) {
        // Remove files that exceed the size limit but are older than one day.
        // This allows for temporary maintaining a larger cache size while
        // adjusting the configuration. The cache will be cleared the next day
        // for unused entries. We don't need to be overly aggressive with cache
        // cleaning; in most cases, it will not grow much, and in others, it may
        // actually be useful to cache more.
        cache_size += files[i].size;
        double rel_use = difftime(t, files[i].atime);
        if (cache_size > cache_limit && rel_use > 60 * 60 * 24) {
            MP_VERBOSE(p, "Removing %s | size: %9zu bytes | last used: %9d seconds ago\n",
                       files[i].filepath, files[i].size, (int)rel_use);
            unlink(files[i].filepath);
        }
    }

done:
    talloc_free(ta_ctx);
    pl_cache_destroy(&cache->cache);
}

static void uninit(struct vo *vo)
{
    struct priv *p = vo->priv;

    // Drain any in-flight uploads.
    if (p->gpu)
        pl_gpu_finish(p->gpu);

    drop_pending_prepares(p);
    pl_queue_destroy(&p->queue); // destroy this first
    for (int i = 0; i < MP_ARRAY_SIZE(p->osd_state.entries); i++)
        pl_tex_destroy(p->gpu, &p->osd_state.entries[i].tex);
    for (int i = 0; i < p->num_sub_tex; i++)
        pl_tex_destroy(p->gpu, &p->sub_tex[i]);
    for (int i = 0; i < p->num_user_hooks; i++)
        pl_mpv_user_shader_destroy(&p->user_hooks[i].hook);

    timer_pool_destroy(p->sw_upload_timer);

    if (vo->hwdec_devs) {
        slot_uninit(p, &p->hwdec);
        slot_uninit(p, &p->el_hwdec);
        ra_hwdec_ctx_uninit(&p->hwdec_ctx);
        hwdec_devices_set_loader(vo->hwdec_devs, NULL, NULL);
        hwdec_devices_destroy(vo->hwdec_devs);
    }

    mp_assert(p->num_dr_buffers == 0);
    mp_mutex_destroy(&p->dr_lock);
    mp_mutex_destroy(&p->fg_st_lock);

    cache_uninit(p, &p->shader_cache);
    cache_uninit(p, &p->icc_cache);

    pl_lut_free(&p->next_opts->image_lut.lut);
    pl_lut_free(&p->next_opts->lut.lut);
    pl_lut_free(&p->next_opts->target_lut.lut);

    pl_icc_close(&p->icc_profile);
    fg_runtime_destroy(p);
    pl_timer_destroy(p->gpu, &p->fg_timer);
    pl_dispatch_destroy(&p->fg_dp);
    pl_renderer_destroy(&p->rr);

    for (int i = 0; i < VO_PASS_PERF_MAX; ++i) {
        pl_shader_info_deref(&p->perf_fresh.info[i].shader);
        pl_shader_info_deref(&p->perf_redraw.info[i].shader);
    }

    pl_options_free(&p->pars);

    p->ra_ctx = NULL;
    p->pllog = NULL;
    p->gpu = NULL;
    p->sw = NULL;
    gpu_ctx_destroy(&p->context);
}

static void load_hwdec_api(void *ctx, struct hwdec_imgfmt_request *params)
{
    vo_control(ctx, VOCTRL_LOAD_HWDEC_API, params);
}

static int preinit(struct vo *vo)
{
    struct priv *p = vo->priv;
    p->opts_cache = m_config_cache_alloc(p, vo->global, &gl_video_conf);
    p->next_opts_cache = m_config_cache_alloc(p, vo->global, &gl_next_conf);
    p->next_opts = p->next_opts_cache->opts;
    p->video_eq = mp_csp_equalizer_create(p, vo->global);
    p->global = vo->global;
    p->log = vo->log;
    p->stats = stats_ctx_create(p, vo->global, "vo/gpu-next");

    struct gl_video_opts *gl_opts = p->opts_cache->opts;
    struct ra_ctx_opts *ctx_opts = mp_get_config_group(vo, vo->global, &ra_ctx_conf);
    update_ra_ctx_options(vo, ctx_opts);
    p->context = gpu_ctx_create(vo, ctx_opts);
    talloc_free(ctx_opts);
    if (!p->context)
        goto err_out;
    // For the time being
    p->ra_ctx = p->context->ra_ctx;
    p->pllog = p->context->pllog;
    p->gpu = p->context->gpu;
    p->sw = p->context->swapchain;
    p->hwdec_ctx = (struct ra_hwdec_ctx) {
        .log = p->log,
        .global = p->global,
        .ra_ctx = p->ra_ctx,
    };

    vo->hwdec_devs = hwdec_devices_create();
    hwdec_devices_set_loader(vo->hwdec_devs, load_hwdec_api, vo);
    ra_hwdec_ctx_init(&p->hwdec_ctx, vo->hwdec_devs, gl_opts->hwdec_interop, false);
    mp_mutex_init(&p->dr_lock);
    mp_mutex_init(&p->fg_st_lock);

    if (gl_opts->shader_cache)
        cache_init(vo, &p->shader_cache, 10 << 20, gl_opts->shader_cache_dir);
    if (gl_opts->icc_opts->cache)
        cache_init(vo, &p->icc_cache, 20 << 20, gl_opts->icc_opts->cache_dir);

    pl_gpu_set_cache(p->gpu, p->shader_cache.cache);
    p->rr = pl_renderer_create(p->pllog, p->gpu);
    p->fg_dp = pl_dispatch_create(p->pllog, p->gpu);
    p->fg_timer = pl_timer_create(p->gpu);
    p->queue = pl_queue_create(p->gpu);
    p->osd_fmt[SUBBITMAP_LIBASS] = pl_find_named_fmt(p->gpu, "r8");
    p->osd_fmt[SUBBITMAP_BGRA] = pl_find_named_fmt(p->gpu, "bgra8");
    p->osd_sync = 1;

    p->pars = pl_options_alloc(p->pllog);
    update_render_options(vo);
    return 0;

err_out:
    uninit(vo);
    return -1;
}

static const struct pl_filter_config *map_scaler(struct priv *p,
                                                 enum scaler_unit unit)
{
    const struct pl_filter_preset fixed_scalers[] = {
        { "bilinear",       &pl_filter_bilinear },
        { "bicubic_fast",   &pl_filter_bicubic },
        { "nearest",        &pl_filter_nearest },
        { "oversample",     &pl_filter_oversample },
        {0},
    };

    const struct pl_filter_preset fixed_frame_mixers[] = {
        { "linear",         &pl_filter_bilinear },
        { "oversample",     &pl_filter_oversample },
        {0},
    };

    const struct pl_filter_preset *fixed_presets =
        unit == SCALER_TSCALE ? fixed_frame_mixers : fixed_scalers;

    const struct gl_video_opts *opts = p->opts_cache->opts;
    const struct scaler_config *cfg = &opts->scaler[unit];
    struct scaler_config tmp;
    if (cfg->kernel.function == SCALER_INHERIT) {
        tmp = *cfg;
        scaler_conf_merge(&tmp, &opts->scaler[SCALER_SCALE], unit);
        cfg = &tmp;
    }

    const char *kernel_name = m_opt_choice_str(cfg->kernel.functions,
                                               cfg->kernel.function);

    for (int i = 0; fixed_presets[i].name; i++) {
        if (strcmp(kernel_name, fixed_presets[i].name) == 0)
            return fixed_presets[i].filter;
    }

    // Attempt loading filter preset first, fall back to raw filter function
    struct scaler_params *par = &p->scalers[unit];
    const struct pl_filter_preset *preset;
    const struct pl_filter_function_preset *fpreset;
    if ((preset = pl_find_filter_preset(kernel_name))) {
        par->config = *preset->filter;
    } else if ((fpreset = pl_find_filter_function_preset(kernel_name))) {
        par->config = (struct pl_filter_config) {
            .kernel = fpreset->function,
            .params[0] = fpreset->function->params[0],
            .params[1] = fpreset->function->params[1],
        };
    } else {
        MP_ERR(p, "Failed mapping filter function '%s', no libplacebo analog?\n",
               kernel_name);
        return &pl_filter_bilinear;
    }

    const struct pl_filter_function_preset *wpreset;
    if ((wpreset = pl_find_filter_function_preset(
             m_opt_choice_str(cfg->window.functions, cfg->window.function)))) {
        par->config.window = wpreset->function;
        par->config.wparams[0] = wpreset->function->params[0];
        par->config.wparams[1] = wpreset->function->params[1];
    }

    for (int i = 0; i < 2; i++) {
        if (!isnan(cfg->kernel.params[i]))
            par->config.params[i] = cfg->kernel.params[i];
        if (!isnan(cfg->window.params[i]))
            par->config.wparams[i] = cfg->window.params[i];
    }

    par->config.clamp = cfg->clamp;
    if (cfg->antiring > 0.0)
        par->config.antiring = cfg->antiring;
    if (cfg->kernel.blur > 0.0)
        par->config.blur = cfg->kernel.blur;
    if (cfg->kernel.taper > 0.0)
        par->config.taper = cfg->kernel.taper;
    if (cfg->radius > 0.0) {
        if (par->config.kernel->resizable) {
            par->config.radius = cfg->radius;
        } else {
            MP_WARN(p, "Filter radius specified but filter '%s' is not "
                    "resizable, ignoring\n", kernel_name);
        }
    }

    return &par->config;
}

static const struct pl_hook *load_hook(struct priv *p, const char *path)
{
    if (!path || !path[0])
        return NULL;

    for (int i = 0; i < p->num_user_hooks; i++) {
        if (strcmp(p->user_hooks[i].path, path) == 0)
            return p->user_hooks[i].hook;
    }

    char *fname = mp_get_user_path(NULL, p->global, path);
    bstr shader = stream_read_file(fname, p, p->global, 1000000000); // 1GB
    talloc_free(fname);

    const struct pl_hook *hook = NULL;
    if (shader.len)
        hook = pl_mpv_user_shader_parse(p->gpu, shader.start, shader.len);

    MP_TARRAY_APPEND(p, p->user_hooks, p->num_user_hooks, (struct user_hook) {
        .path = talloc_strdup(p, path),
        .hook = hook,
    });

    return hook;
}

static void update_icc_opts(struct priv *p, const struct mp_icc_opts *opts)
{
    if (!opts)
        return;

    int s_r = 0, s_g = 0, s_b = 0;
    gl_parse_3dlut_size(opts->size_str, &s_r, &s_g, &s_b);
    p->icc_params = pl_icc_default_params;
    p->icc_params.intent = opts->intent;
    p->icc_params.size_r = s_r;
    p->icc_params.size_g = s_g;
    p->icc_params.size_b = s_b;
    p->icc_params.cache = p->icc_cache.cache;

    if (!opts->profile || !opts->profile[0]) {
        // No profile enabled, un-load any existing profiles. Keep an auto-loaded
        // one if it is still wanted: VOCTRL_UPDATE_RENDER_OPTS queries it again
        // and only replaces it if it changed. Dropping it here would flush the
        // renderer on every single option change.
        if (p->icc_path || !opts->profile_auto)
            update_icc(p, (bstr) {0});
        TA_FREEP(&p->icc_path);
        return;
    }

    if (p->icc_path && strcmp(opts->profile, p->icc_path) == 0)
        return; // ICC profile hasn't changed

    char *fname = mp_get_user_path(NULL, p->global, opts->profile);
    MP_VERBOSE(p, "Opening ICC profile '%s'\n", fname);
    struct bstr icc = stream_read_file(fname, p, p->global, 100000000); // 100 MB
    talloc_free(fname);
    update_icc(p, icc);

    // Update cached path
    talloc_replace(p, p->icc_path, opts->profile);
}

static void update_lut(struct priv *p, struct user_lut *lut)
{
    if (!lut->opt || !lut->opt[0]) {
        pl_lut_free(&lut->lut);
        TA_FREEP(&lut->path);
        return;
    }

    if (lut->path && strcmp(lut->path, lut->opt) == 0)
        return; // no change

    // Update cached path
    pl_lut_free(&lut->lut);
    talloc_replace(p, lut->path, lut->opt);

    // Load LUT file
    char *fname = mp_get_user_path(NULL, p->global, lut->path);
    MP_VERBOSE(p, "Loading custom LUT '%s'\n", fname);
    const int lut_max_size = 1536 << 20; // 1.5 GiB, matches lut cache limit
    struct bstr lutdata = stream_read_file(fname, NULL, p->global, lut_max_size);
    if (!lutdata.len) {
        MP_ERR(p, "Failed to read LUT data from %s, make sure it's a valid file "
                  "and smaller or equal to %d bytes\n", fname, lut_max_size);
    } else {
        lut->lut = pl_lut_parse_cube(p->pllog, lutdata.start, lutdata.len);
    }
    talloc_free(fname);
    talloc_free(lutdata.start);
}

static void update_hook_opts_dynamic(struct priv *p, const struct pl_hook *hook,
                                     const struct mp_image *mpi)
{
    for (int i = 0; i < hook->num_parameters; i++) {
        double val;
        const struct pl_hook_par *hp = &hook->parameters[i];
        if (!gpu_get_auto_param(mpi, bstr0(hp->name), &val))
            continue;

        switch (hp->type) {
        case PL_VAR_FLOAT: hp->data->f = val; break;
        case PL_VAR_SINT:  hp->data->i = lrint(val); break;
        case PL_VAR_UINT:  hp->data->u = lrint(val); break;
        }
    }
}

static void update_hook_opts(struct priv *p, char **opts, const char *shaderpath,
                             const struct pl_hook *hook)
{
    for (int i = 0; i < hook->num_parameters; i++) {
        const struct pl_hook_par *hp = &hook->parameters[i];
        memcpy(hp->data, &hp->initial, sizeof(*hp->data));
    }

    if (!opts)
        return;

    struct bstr shadername = mp_strip_ext(mp_basename_bstr(bstr0(shaderpath)));

    for (int n = 0; opts[n * 2]; n++) {
        struct bstr k = bstr0(opts[n * 2 + 0]);
        struct bstr v = bstr0(opts[n * 2 + 1]);
        int pos;
        if ((pos = bstrchr(k, '/')) >= 0) {
            if (!bstr_equals(bstr_splice(k, 0, pos), shadername))
                continue;
            k = bstr_cut(k, pos + 1);
        }

        for (int i = 0; i < hook->num_parameters; i++) {
            const struct pl_hook_par *hp = &hook->parameters[i];
            if (!bstr_equals0(k, hp->name) != 0)
                continue;

            m_option_t opt = {
                .name = hp->name,
            };

            if (hp->names) {
                for (int j = hp->minimum.i; j <= hp->maximum.i; j++) {
                    if (bstr_equals0(v, hp->names[j])) {
                        hp->data->i = j;
                        goto next_hook;
                    }
                }
            }

            switch (hp->type) {
            case PL_VAR_FLOAT:
                opt.type = &m_option_type_float;
                opt.min = hp->minimum.f;
                opt.max = hp->maximum.f;
                break;
            case PL_VAR_SINT:
                opt.type = &m_option_type_int;
                opt.min = hp->minimum.i;
                opt.max = hp->maximum.i;
                break;
            case PL_VAR_UINT:
                opt.type = &m_option_type_int;
                opt.min = MPMIN(hp->minimum.u, INT_MAX);
                opt.max = MPMIN(hp->maximum.u, INT_MAX);
                break;
            }

            if (!opt.type)
                goto next_hook;

            opt.type->parse(p->log, &opt, k, v, hp->data);
            goto next_hook;
        }

    next_hook:;
    }
}

static void fg_runtime_destroy(struct priv *p)
{
    // The texture runtime and ops retain GPU objects and pointers into the
    // model blob, so tear them down in dependency order.
    fg_synth_destroy(&p->fg_rife);
    fg_ops_destroy(&p->fg_ops);
    fg_model_free(&p->fg_model);
    talloc_free(p->fg_model_blob.start);
    p->fg_model_blob = (struct bstr) {0};
    TA_FREEP(&p->fg_model_path);
    TA_FREEP(&p->fg_ort_runtime_path);
    p->fg_backend_valid = false;
    p->fg_ops_tried = false;
}

// Load the weight blob named by --frame-gen-model. The model is deliberately
// external: the MIT-licensed weights are much larger than mpv itself and are
// not silently downloaded at playback time.
static bool fg_load_model(struct vo *vo, const char *path)
{
    struct priv *p = vo->priv;

    p->fg_model_blob = stream_read_file(path, p, vo->global,
                                        256 * 1024 * 1024);
    if (!p->fg_model_blob.start) {
        MP_ERR(vo, "frame generation: cannot read model %s\n", path);
        return false;
    }
    const char *error = NULL;
    p->fg_model = fg_model_parse(p, p->fg_model_blob.start,
                                 p->fg_model_blob.len, &error);
    if (!p->fg_model) {
        MP_ERR(vo, "frame generation: %s: %s\n", path, error);
        talloc_free(p->fg_model_blob.start);
        p->fg_model_blob = (struct bstr) {0};
        return false;
    }
    MP_VERBOSE(vo, "frame generation: loaded %s (%d tensors, %zu KiB)\n",
               path, p->fg_model->num_tensors, p->fg_model->data_size / 1024);
    return true;
}

static bool fg_prepare_runtime_paths(struct vo *vo, const char *path,
                                     const char *ort_runtime)
{
    struct priv *p = vo->priv;
    int backend = p->next_opts->frame_gen_backend;

    // An option update may swap the model while playback is live. Never let
    // an ops object keep weights or tensor metadata from the previous blob.
    if (!p->fg_model_path || strcmp(p->fg_model_path, path) != 0 ||
        !p->fg_ort_runtime_path ||
        strcmp(p->fg_ort_runtime_path, ort_runtime) != 0 ||
        !p->fg_backend_valid || p->fg_backend != backend)
    {
        fg_runtime_destroy(p);
        p->fg_model_path = talloc_strdup(p, path);
        p->fg_ort_runtime_path = talloc_strdup(p, ort_runtime);
        p->fg_backend = backend;
        p->fg_backend_valid = true;
    }

    if (p->fg_ops)
        return true;
    if (p->fg_ops_tried)
        return false;
    p->fg_ops_tried = true;

    if (!path[0]) {
        MP_ERR(vo, "frame generation: --frame-gen=rife requires "
                   "--frame-gen-model=<RIFE-4.25.fgm|fixed-shape.onnx>; "
                   "presenting real frames\n");
        return false;
    }
    if (backend != FG_BACKEND_ORT_DML && !fg_load_model(vo, path))
        return false;

    p->fg_ops = fg_ops_create(p, p->gpu, p->pllog, vo->log, p->fg_model,
                              backend, path, ort_runtime);
    if (!p->fg_ops)
        return false;

    if (p->next_opts->frame_gen_validate) {
        if (backend != FG_BACKEND_ORT_DML)
            fg_net_validate(p->fg_ops, p->next_opts->frame_gen_validate, 1e-3f);
        fg_synth_validate(p->fg_ops, p->next_opts->frame_gen_validate, 1e-3f);
    }
    if (p->next_opts->frame_gen_benchmark && backend == FG_BACKEND_ORT_DML) {
        MP_WARN(vo, "frame generation: use TOOLS/fg-ort-dml-interop for "
                    "fixed-shape ORT benchmarks\n");
    } else if (p->next_opts->frame_gen_benchmark) {
        fg_run_benchmark(vo, p->next_opts->frame_gen_benchmark);
    }
    return true;
}

static char *fg_user_path(void *ta_ctx, struct vo *vo, const char *path)
{
    if (!path || !path[0])
        return talloc_strdup(ta_ctx, "");
    return mp_get_user_path(ta_ctx, vo->global, path);
}

static bool fg_prepare_runtime(struct vo *vo)
{
    const struct gl_next_opts *opts = ((struct priv *) vo->priv)->next_opts;
    void *tmp = talloc_new(NULL);
    bool ok = fg_prepare_runtime_paths(vo,
        fg_user_path(tmp, vo, opts->frame_gen_model),
        fg_user_path(tmp, vo, opts->frame_gen_ort_runtime));
    talloc_free(tmp);
    return ok;
}

// Parse and run --frame-gen-benchmark: a comma-separated list of
// WIDTHxHEIGHT[:SCALE][/DIV][@WARMUPxRUNSxREPEATS] points, each timed and
// profiled. The default 120/1000x3 protocol is the release decision gate. A
// shorter suffix remains useful for sizing and debugging. Purely a
// developer path, so an unparsable entry is reported and skipped rather than
// fatal.
static void fg_run_benchmark(struct vo *vo, const char *spec)
{
    struct priv *p = vo->priv;
    bstr rest = bstr0(spec);
    while (rest.len) {
        bstr item;
        bstr_split_tok(rest, ",", &item, &rest);
        item = bstr_strip(item);
        if (!item.len)
            continue;

        int w = 0, h = 0, div = 1;
        int warmup = 120, runs = 1000, repeats = 3;
        float scale = 1.0f;
        bstr point = item, counts;
        if (bstr_split_tok(item, "@", &point, &counts) &&
            bstr_sscanf(counts, "%dx%dx%d", &warmup, &runs, &repeats) != 3)
        {
            warmup = -1;
        }
        bstr dims = point, divs;
        if (bstr_split_tok(point, "/", &dims, &divs) &&
            bstr_sscanf(divs, "%d", &div) != 1)
        {
            div = 0;
        }
        // Two conversions means no ":SCALE" was given, which is fine.
        int n = bstr_sscanf(dims, "%dx%d:%f", &w, &h, &scale);
        if (n < 2 || w <= 0 || h <= 0 || !(scale > 0) || div < 1 ||
            warmup < 0 || runs < 1 || repeats < 1)
        {
            MP_ERR(vo, "frame generation: cannot parse benchmark point "
                   "'%.*s', expected WIDTHxHEIGHT[:SCALE][/DIV]"
                   "[@WARMUPxRUNSxREPEATS]\n",
                   BSTR_P(item));
            continue;
        }
        fg_net_benchmark(p->fg_ops, w, h, scale, div,
                         warmup, runs, repeats);
    }
}

// Accumulate frame generation activity and report it once per second. Timing
// results are non-blocking and may describe earlier frames, so counts and GPU
// samples are accumulated independently over the reporting window.
static void fg_report(struct vo *vo, uint64_t gpu_ns, unsigned gpu_samples)
{
    struct priv *p = vo->priv;

    p->fg_count++;
    p->fg_gpu_ns += gpu_ns;
    p->fg_gpu_samples += gpu_samples;

    int64_t now = mp_time_ns();
    if (!p->fg_report_time) {
        p->fg_report_time = now;
        return;
    }
    if (now - p->fg_report_time < MP_TIME_S_TO_NS(1))
        return;

    double secs = (now - p->fg_report_time) / (double) MP_TIME_S_TO_NS(1);
    double gpu_us = p->fg_gpu_samples
        ? p->fg_gpu_ns / (double) p->fg_gpu_samples / 1e3 : 0.0;
    MP_VERBOSE(vo, "frame generation: %u frames in %.2f s (%.1f/s), "
               "GPU %.0f us/frame over %u samples\n",
               p->fg_count, secs, p->fg_count / secs, gpu_us, p->fg_gpu_samples);

    p->fg_report_time = now;
    p->fg_count = 0;
    p->fg_gpu_ns = 0;
    p->fg_gpu_samples = 0;
}

static int fg_perf_tier(const struct priv *p)
{
    if (p->next_opts->frame_gen == FRAME_GEN_BLEND)
        return 1;
    if (p->next_opts->frame_gen != FRAME_GEN_RIFE)
        return 0;
    if (p->next_opts->frame_gen_backend == FG_BACKEND_ORT_DML)
        return 2;
    int div = p->fg_governor.enabled
            ? p->fg_governor.div : p->next_opts->frame_gen_flow_div;
    return div == 1 ? 2 : div == 2 ? 3 : 4;
}

static void fg_synth_info(void *priv, const struct pl_synth_info *info)
{
    struct vo *vo = priv;
    struct priv *p = vo->priv;
    bool synthesized = info->status == PL_SYNTH_STATUS_SYNTHESIZED;
    bool repeated = info->status == PL_SYNTH_STATUS_REPEATED;
    bool passthrough = info->status == PL_SYNTH_STATUS_PASSTHROUGH;
    bool fallback = info->status == PL_SYNTH_STATUS_FALLBACK;
    int64_t gpu_us = p->fg_pending_gpu_samples
        ? p->fg_pending_gpu_ns / p->fg_pending_gpu_samples / 1000 : -1;

    perfprofiling_frame_generation(vo, gpu_us, info->source_ratio,
        info->repeat, synthesized, repeated, passthrough, false, fallback,
        fg_perf_tier(p));

    // Publish the presentation outcome for property/stats readers.
    mp_mutex_lock(&p->fg_st_lock);
    p->fg_st.active = true;
    p->fg_st.tier = fg_perf_tier(p);
    p->fg_st.repeat = info->repeat;
    p->fg_st.source_ratio = info->source_ratio;
    p->fg_st.us = gpu_us;
    if (synthesized)
        p->fg_st.synths++;
    if (repeated)
        p->fg_st.repeats++;
    if (passthrough)
        p->fg_st.passthroughs++;
    if (fallback)
        p->fg_st.fallbacks++;
    mp_mutex_unlock(&p->fg_st_lock);

    if (synthesized)
        fg_report(vo, p->fg_pending_gpu_ns, p->fg_pending_gpu_samples);
    p->fg_pending_gpu_ns = 0;
    p->fg_pending_gpu_samples = 0;
}

// Reference frame synthesizer: a plain linear blend of the two pre-stage
// composites. It generates no new motion, so it is not a frame generator in
// any useful sense - it exists to exercise the synthesis path (composite
// pooling, the callback contract, the POST resume) without a network, and as
// the A/B baseline the real one has to beat.
static bool fg_synth_blend(void *priv, const struct pl_synth_params *params)
{
    struct vo *vo = priv;
    struct priv *p = vo->priv;
    p->fg_pending_gpu_ns = 0;
    p->fg_pending_gpu_samples = 0;

    pl_shader sh = pl_dispatch_begin(p->fg_dp);
    float phase = params->phase;

    struct pl_shader_var vars[] = {{
        .var = pl_var_float("fg_phase"),
        .data = &phase,
    }};

    struct pl_shader_desc descs[] = {
        {
            .desc = { .name = "fg_prev", .type = PL_DESC_SAMPLED_TEX },
            .binding = { .object = params->prev.tex },
        }, {
            .desc = { .name = "fg_next", .type = PL_DESC_SAMPLED_TEX },
            .binding = { .object = params->next.tex },
        },
    };

    // Both composites and the destination share exact dimensions, so an
    // integer texel fetch needs no coordinate transform and no filtering.
    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "frame generation (blend)",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_COLOR,
        .body = "ivec2 fg_pos = ivec2(gl_FragCoord.xy);           \n"
                "color = mix(texelFetch(fg_prev, fg_pos, 0),      \n"
                "            texelFetch(fg_next, fg_pos, 0),      \n"
                "            fg_phase);                           \n",
        .descriptors = descs,
        .num_descriptors = MP_ARRAY_SIZE(descs),
        .variables = vars,
        .num_variables = MP_ARRAY_SIZE(vars),
        .output_w = params->out->params.w,
        .output_h = params->out->params.h,
    });

    if (!ok) {
        pl_dispatch_abort(p->fg_dp, &sh);
        MP_WARN(vo, "Frame generation shader unavailable, presenting real frames\n");
        return false;
    }

    if (!pl_dispatch_finish(p->fg_dp, pl_dispatch_params(
            .shader = &sh,
            .target = params->out,
            .timer = p->fg_timer,
        )))
        return false;

    uint64_t gpu_ns = 0;
    unsigned gpu_samples = 0;
    for (uint64_t ns; (ns = pl_timer_query(p->gpu, p->fg_timer));) {
        gpu_ns += ns;
        gpu_samples++;
    }
    p->fg_pending_gpu_ns = gpu_ns;
    p->fg_pending_gpu_samples = gpu_samples;
    return true;
}

static bool fg_synth_rife(void *priv, const struct pl_synth_params *params)
{
    struct vo *vo = priv;
    struct priv *p = vo->priv;
    struct fg_governor *g = &p->fg_governor;
    p->fg_pending_gpu_ns = 0;
    p->fg_pending_gpu_samples = 0;

    double display_fps = vo_get_display_fps(vo);
    double period_ns = display_fps > 0 ? 1e9 / display_fps : 1e9 / 60.0;
    enum fg_governor_action action = fg_governor_boundary(
        g, params->prev.signature, params->source_ratio,
        params->repeat, period_ns);
    p->fg_synth.max_ratio = g->enabled
        ? g->ratio_cap : p->next_opts->frame_gen_max_ratio;
    if (action != FG_GOV_NONE)
        p->fg_synth.signature = fg_bump_config(p);

    switch (action) {
    case FG_GOV_REPEAT_UP:
        MP_VERBOSE(vo, "frame generation governor: reducing ratio cap to "
                       "%.3g (current repeat %u)\n",
                   g->ratio_cap, params->repeat);
        break;
    case FG_GOV_DIV_UP:
        MP_VERBOSE(vo, "frame generation governor: increasing flow divisor "
                       "to %d\n", g->div);
        break;
    case FG_GOV_DISABLED:
        MP_WARN(vo, "frame generation governor: GPU budget still exceeded at "
                    "flow divisor %d; presenting real frames\n", g->div);
        break;
    case FG_GOV_PROBE:
        MP_VERBOSE(vo, "frame generation governor: probing synthesis again at "
                       "flow divisor %d\n", g->div);
        break;
    case FG_GOV_DIV_DOWN:
        MP_VERBOSE(vo, "frame generation governor: restoring flow divisor %d\n",
                   g->div);
        break;
    case FG_GOV_REPEAT_DOWN:
        MP_VERBOSE(vo, "frame generation governor: restoring ratio cap %.3g\n",
                   g->ratio_cap);
        break;
    case FG_GOV_RESET:
        MP_VERBOSE(vo, "frame generation governor: source ratio changed; "
                       "restoring ratio cap %.3g and flow divisor %d\n",
                   g->ratio_cap, g->div);
        break;
    case FG_GOV_NONE:
        break;
    }

    if (g->enabled && g->disabled)
        return false;

    uint64_t gpu_ns = 0;
    unsigned gpu_samples = 0;
    int div = p->next_opts->frame_gen_backend == FG_BACKEND_ORT_DML
            ? 1 : g->enabled ? g->div : p->next_opts->frame_gen_flow_div;
    bool ok = fg_synth_run(&p->fg_rife, p, p->fg_ops, params,
                           p->next_opts->frame_gen_flow_scale,
                           div,
                           &gpu_ns, &gpu_samples);
    if (ok) {
        fg_governor_measure(g, gpu_ns, gpu_samples);
        p->fg_pending_gpu_ns = gpu_ns;
        p->fg_pending_gpu_samples = gpu_samples;
    }
    return ok;
}

static void update_render_options(struct vo *vo)
{
    struct priv *p = vo->priv;
    pl_options pars = p->pars;
    const struct gl_video_opts *opts = p->opts_cache->opts;
    pars->params.background_color[0] = opts->background_color.r / 255.0;
    pars->params.background_color[1] = opts->background_color.g / 255.0;
    pars->params.background_color[2] = opts->background_color.b / 255.0;
    pars->params.background_transparency = 1 - opts->background_color.a / 255.0;
    pars->params.skip_anti_aliasing = !opts->correct_downscaling;
    // Sigmoid upscaling also requires the linear-light/FBO path.  Leaving it
    // out here silently disabled the libplacebo sigmoid hooks even though
    // sigmoid_params was populated below.
    pars->params.disable_linear_scaling = !opts->linear_downscaling &&
                                          !opts->linear_upscaling &&
                                          !opts->sigmoid_upscaling;
    pars->params.disable_fbos = opts->dumb_mode == 1;

    static const int map_background_types[] = {
        [BACKGROUND_NONE]  = PL_CLEAR_SKIP,
        [BACKGROUND_COLOR] = PL_CLEAR_COLOR,
        [BACKGROUND_TILES] = PL_CLEAR_TILES,
        [BACKGROUND_BLUR]  = PL_CLEAR_BLUR,
    };
    pars->params.background = map_background_types[opts->background];
    pars->params.border = map_background_types[p->next_opts->border_background];
    pars->params.blur_radius = p->next_opts->background_blur_radius;
    pars->params.tile_size = opts->background_tile_size * 2;
    for (int i = 0; i < 2; ++i) {
        pars->params.tile_colors[i][0] = opts->background_tile_color[i].r / 255.0f;
        pars->params.tile_colors[i][1] = opts->background_tile_color[i].g / 255.0f;
        pars->params.tile_colors[i][2] = opts->background_tile_color[i].b / 255.0f;
    }

    pars->params.corner_rounding = p->next_opts->corner_rounding;
    pars->params.correct_subpixel_offsets = !opts->scaler_resizes_only;

    // Map scaler options as best we can
    pars->params.upscaler = map_scaler(p, SCALER_SCALE);
    pars->params.downscaler = map_scaler(p, SCALER_DSCALE);
    pars->params.plane_upscaler = map_scaler(p, SCALER_CSCALE);
    pars->params.frame_mixer = opts->interpolation ? map_scaler(p, SCALER_TSCALE) : NULL;

    // Frame generation synthesizes an image for the exact source timestamp
    // each vsync asks for, which is what `--interpolation` approximates by
    // blending. Running both would blur the synthesized frames back together,
    // so frame generation takes over the temporal path entirely.
    fg_governor_configure(&p->fg_governor,
        p->next_opts->frame_gen == FRAME_GEN_RIFE &&
            p->next_opts->frame_gen_governor &&
            p->next_opts->frame_gen_backend != FG_BACKEND_ORT_DML,
        p->next_opts->frame_gen_budget,
        p->next_opts->frame_gen_max_ratio,
        p->next_opts->frame_gen_flow_div);
    p->fg_synth = (struct pl_frame_synth) {0};
    if (p->next_opts->frame_gen == FRAME_GEN_OFF) {
        // Opting out must release the potentially large activation pyramid and
        // weight upload instead of retaining VRAM until VO destruction.
        fg_runtime_destroy(p);
        // The snapshot must not outlive the generator: stale totals would make
        // a later re-enable present counters from a previous session.
        mp_mutex_lock(&p->fg_st_lock);
        p->fg_st = (struct voctrl_frame_gen_status) {0};
        mp_mutex_unlock(&p->fg_st_lock);
    } else {
        bool (*synth)(void *, const struct pl_synth_params *) = NULL;
        switch (p->next_opts->frame_gen) {
        case FRAME_GEN_BLEND:
            fg_runtime_destroy(p); // the reference path needs no ML resources
            synth = fg_synth_blend;
            break;
        case FRAME_GEN_RIFE:
            // Keep the callback installed even when setup fails. Returning
            // false invokes libplacebo's nearest-real-frame fallback and avoids
            // silently substituting the blend reference for a requested model.
            fg_prepare_runtime(vo);
            synth = fg_synth_rife;
            break;
        }
        p->fg_synth = (struct pl_frame_synth) {
            .synth = synth,
            .priv = vo,
            .info = fg_synth_info,
            .signature = fg_bump_config(p),
            .threshold = p->next_opts->frame_gen_threshold,
            .max_ratio = p->fg_governor.enabled
                ? p->fg_governor.ratio_cap
                : p->next_opts->frame_gen_max_ratio,
        };
        if (pars->params.frame_mixer) {
            MP_VERBOSE(vo, "Frame generation active, disabling interpolation\n");
            pars->params.frame_mixer = NULL;
        }
    }
    pars->params.frame_synth = p->fg_synth.synth ? &p->fg_synth : NULL;

    // Publish generator-configured state for the same frame, so consumers on
    // the present path (the D3D12 VRR gate) see it before the first
    // synthesis callback could set `active`.
    mp_mutex_lock(&p->fg_st_lock);
    p->fg_st.configured = p->fg_synth.synth != NULL;
    mp_mutex_unlock(&p->fg_st_lock);

    // Request as many frames as required from the decoder, depending on the
    // speed VPS/FPS ratio libplacebo may need more frames. Request frames up to
    // ratio of 1/2, but only if anti aliasing is enabled.
    int req_frames = 2;
    if (pars->params.frame_mixer) {
        req_frames += ceilf(pars->params.frame_mixer->kernel->radius) *
                      (pars->params.skip_anti_aliasing ? 1 : 2);
    }
    if (pars->params.frame_synth) {
        // Synthesis needs the frame after the one being displayed, so the mix
        // window must extend past the vsync being drawn.
        req_frames = MPMAX(req_frames, 3);
    }
    req_frames = MPMIN(VO_MAX_REQ_FRAMES, req_frames);
    // pl_queue also retains past frames for the symmetric mixing window,
    vo_set_queue_params(vo, 0, req_frames, 2 * req_frames - 1);

    pars->params.deband_params = opts->deband ? &pars->deband_params : NULL;
    pars->deband_params.iterations = opts->deband_opts->iterations;
    pars->deband_params.radius = opts->deband_opts->range;
    pars->deband_params.threshold = opts->deband_opts->threshold / 16.384;
    pars->deband_params.grain = opts->deband_opts->grain / 8.192;

    pars->params.sigmoid_params = opts->sigmoid_upscaling ? &pars->sigmoid_params : NULL;
    pars->sigmoid_params.center = opts->sigmoid_center;
    pars->sigmoid_params.slope = opts->sigmoid_slope;

    pars->params.peak_detect_params = opts->tone_map.compute_peak >= 0 ? &pars->peak_detect_params : NULL;
    pars->peak_detect_params.smoothing_period = opts->tone_map.decay_rate;
    pars->peak_detect_params.scene_threshold_low = opts->tone_map.scene_threshold_low;
    pars->peak_detect_params.scene_threshold_high = opts->tone_map.scene_threshold_high;
    pars->peak_detect_params.rise_rate = opts->tone_map.peak_rise_rate;
    pars->peak_detect_params.fall_rate = opts->tone_map.peak_fall_rate;
    pars->peak_detect_params.scene_cut_spatial = opts->tone_map.scene_cut_spatial;
    pars->peak_detect_params.percentile = opts->tone_map.peak_percentile;
    pars->peak_detect_params.allow_delayed = p->next_opts->delayed_peak;

    const struct pl_tone_map_function * const tone_map_funs[] = {
        [TONE_MAPPING_AUTO]     = &pl_tone_map_auto,
        [TONE_MAPPING_CLIP]     = &pl_tone_map_clip,
        [TONE_MAPPING_MOBIUS]   = &pl_tone_map_mobius,
        [TONE_MAPPING_REINHARD] = &pl_tone_map_reinhard,
        [TONE_MAPPING_HABLE]    = &pl_tone_map_hable,
        [TONE_MAPPING_GAMMA]    = &pl_tone_map_gamma,
        [TONE_MAPPING_LINEAR]   = &pl_tone_map_linear,
        [TONE_MAPPING_SPLINE]   = &pl_tone_map_spline,
        [TONE_MAPPING_BT_2390]  = &pl_tone_map_bt2390,
        [TONE_MAPPING_BT_2446A] = &pl_tone_map_bt2446a,
        [TONE_MAPPING_ST2094_40] = &pl_tone_map_st2094_40,
        [TONE_MAPPING_ST2094_10] = &pl_tone_map_st2094_10,
    };

    const struct pl_gamut_map_function * const gamut_modes[] = {
        [GAMUT_AUTO]            = pl_color_map_default_params.gamut_mapping,
        [GAMUT_CLIP]            = &pl_gamut_map_clip,
        [GAMUT_PERCEPTUAL]      = &pl_gamut_map_perceptual,
        [GAMUT_RELATIVE]        = &pl_gamut_map_relative,
        [GAMUT_SATURATION]      = &pl_gamut_map_saturation,
        [GAMUT_ABSOLUTE]        = &pl_gamut_map_absolute,
        [GAMUT_DESATURATE]      = &pl_gamut_map_desaturate,
        [GAMUT_DARKEN]          = &pl_gamut_map_darken,
        [GAMUT_WARN]            = &pl_gamut_map_highlight,
        [GAMUT_LINEAR]          = &pl_gamut_map_linear,
    };

    pars->color_map_params.tone_mapping_function = tone_map_funs[opts->tone_map.curve];
    pars->color_map_params.tone_constants = p->next_opts->tone_constants;

    pars->color_map_params.inverse_tone_mapping = opts->tone_map.inverse;
    pars->color_map_params.contrast_recovery = opts->tone_map.contrast_recovery;
    pars->color_map_params.visualize_lut = opts->tone_map.visualize;
    pars->color_map_params.contrast_smoothness = opts->tone_map.contrast_smoothness;
    pars->color_map_params.gamut_mapping = gamut_modes[opts->tone_map.gamut_mode];
    pars->color_map_params.mastering_clip = opts->tone_map.mastering_clip;
    pars->color_map_params.film_strength = opts->tone_map.film_strength;

    pars->params.dither_params = NULL;
    pars->params.error_diffusion = NULL;

    switch (opts->dither_algo) {
    case DITHER_ERROR_DIFFUSION:
        pars->params.error_diffusion = pl_find_error_diffusion_kernel(opts->error_diffusion);
        if (!pars->params.error_diffusion) {
            MP_WARN(p, "Could not find error diffusion kernel '%s', falling "
                    "back to fruit.\n", opts->error_diffusion);
        }
        MP_FALLTHROUGH;
    case DITHER_ORDERED:
    case DITHER_FRUIT:
        pars->params.dither_params = &pars->dither_params;
        pars->dither_params.method = opts->dither_algo == DITHER_ORDERED
                                ? PL_DITHER_ORDERED_FIXED
                                : PL_DITHER_BLUE_NOISE;
        pars->dither_params.lut_size = opts->dither_size;
        pars->dither_params.temporal = opts->temporal_dither;
        break;
    }

    if (opts->dither_depth < 0) {
        pars->params.dither_params = NULL;
        pars->params.error_diffusion = NULL;
    }

    update_icc_opts(p, opts->icc_opts);

    pars->params.num_hooks = 0;
    const struct pl_hook *hook = mp_video_range_conversion_hook(opts->video_range_conversion);
    if (hook)
        MP_TARRAY_APPEND(p, p->hooks, pars->params.num_hooks, hook);
    for (int i = 0; opts->user_shaders && opts->user_shaders[i]; i++) {
        if ((hook = load_hook(p, opts->user_shaders[i]))) {
            MP_TARRAY_APPEND(p, p->hooks, pars->params.num_hooks, hook);
            update_hook_opts(p, opts->user_shader_opts, opts->user_shaders[i], hook);
        }
    }

    pars->params.hooks = p->hooks;

    MP_DBG(p, "Render options updated, flushing renderer cache.\n");
    // Some updates deliberately preserve libplacebo's ordinary frame cache,
    // but may still change the PRE composite that RIFE converts. Keep the
    // source-dependent neural cache conservative across every live update.
    fg_synth_invalidate(p->fg_rife);
    // Pending entries retain pointers into option-owned LUT/profile state and
    // enhancement-layer upload bookkeeping. Rebuild them after an option
    // change instead of letting PRE/POST dereference the old objects.
    drop_pending_prepares(p);
    p->prep_valid = false;
    // Something above (such as update_icc) may have already requested it.
    p->flush_cache |= p->paused || !p->next_opts->inter_preserve;

    // These options are baked into mapped frames. Reset the queue to map the
    // queued frames again.
    p->want_reset = p->want_reset || p->last_ref_white != opts->hdr_reference_white;
    p->want_reset = p->want_reset || ((p->last_srgb_power22 ^ opts->treat_srgb_as_power22) & 1);
    p->last_ref_white = opts->hdr_reference_white;
    p->last_srgb_power22 = opts->treat_srgb_as_power22;
}

const struct vo_driver video_out_gpu_next = {
    .description = "Video output based on libplacebo",
    .name = "gpu-next",
    .caps = VO_CAP_ROTATE90 |
            VO_CAP_FILM_GRAIN |
            VO_CAP_VFLIP |
            0x0,
    .preinit = preinit,
    .query_format = query_format,
    .reconfig = reconfig,
    .control = control,
    .get_image_ts = get_image,
    .plan_frame = plan_frame,
    .draw_frame = draw_frame,
    .flip_page = flip_page,
    .get_vsync = get_vsync,
    .wait_events = wait_events,
    .wakeup = wakeup,
    .uninit = uninit,
    .priv_size = sizeof(struct priv),
};
