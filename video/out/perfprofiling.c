/*
 * Performance profiling and debug logging for the D3D12/D3D11 VO paths.
 *
 * Producer side: the VO thread and the player thread only copy fixed-size
 * binary records into a lock-protected ring buffer. A dedicated
 * below-normal-priority writer thread (perfprofiling_writer.c) owns all
 * formatting, aggregation and file I/O, so profiling can never stall the VO
 * thread. A full ring drops and counts records instead of blocking.
 *
 * Output: perfprofiling/<YYYY-MM-DD_HH-MM-SS>/ next to the mpv binary with
 * frames.tsv (one line per frame), events.jsonl (drops, delays, mistimed
 * frames, vsync resets, mode changes) and summary.txt (aggregates).
 */

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "common/common.h"
#include "common/msg.h"
#include "misc/path_utils.h"
#include "mpv_talloc.h"
#include "osdep/io.h"
#include "osdep/timer.h"
#include "osdep/threads.h"
#include "video/out/perfprofiling.h"
#include "video/out/perfprofiling_internal.h"
#include "video/out/vo.h"

#ifdef _WIN32
#include <windows.h>
#include "osdep/windows_utils.h"
#endif

// ---------------------------------------------------------------------------
// Producer side
// ---------------------------------------------------------------------------

void pp_enqueue(struct perfprofiling *pp, uint32_t type,
                const void *data, size_t size)
{
    mp_mutex_lock(&pp->lock);
    if (!pp->terminate && pp->ring) {
        unsigned next = (pp->head + 1) & PP_RING_MASK;
        if (next == 0) {
            // Ring full: drop and count instead of blocking the producer.
            atomic_fetch_add(&pp->overflow_count, 1);
        } else {
            bool was_empty = pp->head == 0;
            struct pp_slot *slot = &pp->ring[pp->head];
            slot->type = type;
            slot->size = size;
            memcpy(slot->data, data, size);
            pp->head = next;
            if (was_empty)
                mp_cond_signal(&pp->cond); // writer is likely waiting
        }
    }
    mp_mutex_unlock(&pp->lock);
}

void perfprofiling_frame_begin(struct vo *vo, const struct vo_frame *frame,
                               bool paused)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp)
        return;
    struct pp_frame_rec r = {0};
    r.now = mp_time_ns();
    r.fg_us = -1;
    if (frame) {
        r.pts = frame->pts;
        r.frame_id = frame->frame_id;
        r.num_vsyncs = frame->num_vsyncs;
        r.vsync_offset = frame->vsync_offset;
        r.vsync_interval = frame->vsync_interval;
        r.ideal_duration = frame->ideal_frame_duration;
        if (frame->display_synced) r.flags |= PP_F_DISPLAY_SYNCED;
        if (frame->repeat) r.flags |= PP_F_REPEAT;
        if (frame->redraw) r.flags |= PP_F_REDRAW;
        if (frame->still) r.flags |= PP_F_STILL;
    }
    if (paused) r.flags |= PP_F_PAUSED;
    pp->cur = r;
    pp->cur_valid = true;
}

void perfprofiling_frame_draw(struct vo *vo, bool visible)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp || !pp->cur_valid)
        return;
    pp->t_draw_end = mp_time_ns();
    pp->cur.draw_us = (pp->t_draw_end - pp->cur.now) / 1000;
    if (visible) pp->cur.flags |= PP_F_VISIBLE;
}

void perfprofiling_frame_phases(struct vo *vo, int64_t acq_us, int64_t osd_us,
                                int64_t rnd_us)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp || !pp->cur_valid)
        return;
    pp->cur.acq_us = acq_us;
    pp->cur.osd_us = osd_us;
    pp->cur.rnd_us = rnd_us;
}

void perfprofiling_frame_generation(struct vo *vo, int64_t fg_us,
                                    float ratio, unsigned k, bool synthesized,
                                    bool repeated, bool passthrough, bool cut,
                                    bool fallback, int tier)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp || !pp->cur_valid)
        return;
    pp->cur.fg_us = fg_us;
    pp->cur.fg_ratio = ratio;
    pp->cur.fg_k = k;
    pp->cur.fg_synth = synthesized;
    pp->cur.fg_repeat = repeated;
    pp->cur.fg_passthrough = passthrough;
    pp->cur.fg_cut = cut;
    pp->cur.fg_fallback = fallback;
    pp->cur.fg_tier = tier;
}

void perfprofiling_frame_flip_begin(struct vo *vo)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp || !pp->cur_valid)
        return;
    pp->t_flip_begin = mp_time_ns();
}

void perfprofiling_frame_flip_phases(struct vo *vo, int64_t submit_us,
                                     int64_t swap_us, int64_t prep_us)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp || !pp->cur_valid)
        return;
    pp->cur.submit_us = (int32_t) MPCLAMP(submit_us, 0, INT32_MAX);
    pp->cur.swap_us = (int32_t) MPCLAMP(swap_us, 0, INT32_MAX);
    pp->cur.prep_us = (int32_t) MPCLAMP(prep_us, 0, INT32_MAX);
}

void perfprofiling_frame_present_phases(struct vo *vo, int64_t pace_us,
                                        int64_t present_us)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp || !pp->cur_valid)
        return;
    pp->cur.pace_us = (int32_t) MPCLAMP(pace_us, 0, INT32_MAX);
    pp->cur.present_us = (int32_t) MPCLAMP(present_us, 0, INT32_MAX);
}

void perfprofiling_frame_decode(struct vo *vo, int64_t behind)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp || !pp->cur_valid || behind <= 0)
        return;
    pp->cur.dec_behind = (int32_t) MPMAX(pp->cur.dec_behind,
                                         MPMIN(behind, INT32_MAX));
    pp->cur.dec_late_maps++;
}

void perfprofiling_frame_flip(struct vo *vo, const struct vo_vsync_info *vsync,
                              bool vsync_valid, int64_t prev_vsync,
                              int64_t base_vsync, double est_interval,
                              double est_jitter, int64_t drop_count,
                              int64_t delayed_count, int vsyncs_left,
                              bool more_frames)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp || !pp->cur_valid)
        return;
    int64_t now = mp_time_ns();
    pp->cur.wait_us = (pp->t_flip_begin - pp->t_draw_end) / 1000;
    pp->cur.flip_us = (now - pp->t_flip_begin) / 1000;
    if (vsync) {
        pp->cur.vsync_duration = vsync->vsync_duration;
        pp->cur.skipped_vsyncs = vsync->skipped_vsyncs;
        pp->cur.lqdt = vsync->last_queue_display_time;
    }
    pp->cur.vsync_valid = vsync_valid;
    pp->cur.prev_vsync = prev_vsync;
    pp->cur.base_vsync = base_vsync;
    pp->cur.est_interval = est_interval;
    pp->cur.est_jitter = est_jitter;
    pp->cur.drop_count = drop_count;
    pp->cur.delayed_count = delayed_count;
    pp->cur.vsyncs_left = vsyncs_left;
    pp->cur.more_frames = more_frames;
    pp_enqueue(pp, PP_REC_FRAME, &pp->cur, sizeof(pp->cur));
    pp->cur_valid = false;
}

void perfprofiling_frame_dropped(struct vo *vo, int64_t drop_count,
                                 int vsyncs_left)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp || !pp->cur_valid)
        return;
    pp->cur.flags |= PP_F_DROPPED;
    pp->cur.draw_us = pp->cur.wait_us = pp->cur.flip_us = 0;
    pp->cur.vsync_valid = 0;
    pp->cur.vsync_duration = -1;
    pp->cur.skipped_vsyncs = -1;
    pp->cur.drop_count = drop_count;
    pp->cur.delayed_count = 0;
    pp->cur.vsyncs_left = vsyncs_left;
    pp->cur.more_frames = false;
    pp_enqueue(pp, PP_REC_FRAME, &pp->cur, sizeof(pp->cur));
    pp->cur_valid = false;
}

void perfprofiling_queue(struct vo *vo, uint64_t frame_id, int64_t pts)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp)
        return;
    struct pp_queue_rec r = {
        .now = mp_time_ns(),
        .frame_id = frame_id,
        .pts = pts,
    };
    pp_enqueue(pp, PP_REC_QUEUE, &r, sizeof(r));
}

void perfprofiling_event(struct vo *vo, int type, const char *fmt, ...)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp)
        return;
    struct pp_event_rec r = { .now = mp_time_ns(), .type = type };
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r.text, sizeof(r.text), fmt, ap);
    va_end(ap);
    pp_enqueue(pp, PP_REC_EVENT, &r, sizeof(r));
}

void perfprofiling_dxgi(struct vo *vo, const struct pp_dxgi_sample *s)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp || !s)
        return;
    struct pp_dxgi_rec r = {
        .now = s->now ? s->now : mp_time_ns(),
        .perf_freq = s->perf_freq,
        .sync_qpc_time = s->sync_qpc_time,
        .submit_qpc = s->submit_qpc,
        .sync_refresh_count = s->sync_refresh_count,
        .present_refresh_count = s->present_refresh_count,
        .present_count = s->present_count,
        .submit_count = s->submit_count,
        .measured_duration_qpc = s->measured_duration_qpc,
        .nominal_duration_qpc = s->nominal_duration_qpc,
        .skipped = s->skipped,
        .est = s->est,
        .vsync_relocks = s->vsync_relocks,
        .vsync_armed = s->vsync_armed,
        .vrr = s->vrr,
    };
    pp_enqueue(pp, PP_REC_DXGI, &r, sizeof(r));
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

static char *pp_exe_dir(void *ctx)
{
#ifdef _WIN32
    wchar_t buf[4096];
    DWORD n = GetModuleFileNameW(NULL, buf, MP_ARRAY_SIZE(buf));
    if (!n || n >= MP_ARRAY_SIZE(buf))
        return NULL;
    for (DWORD i = n; i > 0; i--) {
        if (buf[i - 1] == L'\\' || buf[i - 1] == L'/') {
            buf[i - 1] = 0;
            return mp_to_utf8(ctx, buf);
        }
    }
    return NULL;
#else
    char buf[4096];
    return getcwd(buf, sizeof(buf)) ? talloc_strdup(ctx, buf) : NULL;
#endif
}

void perfprofiling_init(struct vo *vo)
{
    if (perfprofiling_get(vo) || !vo->opts->perfprofiling)
        return;

    struct perfprofiling *pp = talloc_zero(vo, struct perfprofiling);
    pp->vo = vo;
    pp->log = mp_log_new(pp, vo->log, "perfprofiling");
    pp->session_start = mp_time_ns();
    pp->last_dxgi_reset_time = INT64_MIN; // first reset always logged
    mp_mutex_init(&pp->lock);
    mp_cond_init(&pp->cond);

    char *base = pp_exe_dir(pp);
    if (!base)
        base = talloc_strdup(pp, ".");
    char *root = mp_path_join(pp, base, "perfprofiling");
    if (mp_mkdir(root, 0700) && errno != EEXIST) {
        mp_msg(pp->log, MSGL_WARN, "cannot create perf profiling dir %s: %s; "
               "profiling disabled\n", root, mp_strerror(errno));
        goto fail;
    }
    time_t wall = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &wall);
#else
    localtime_r(&wall, &tm);
#endif
    char *ts = talloc_asprintf(pp, "%04d-%02d-%02d_%02d-%02d-%02d",
                               tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                               tm.tm_hour, tm.tm_min, tm.tm_sec);
    char *dir = NULL;
    for (int n = 0; n < 100; n++) {
        char *name = n ? talloc_asprintf(pp, "%s-%d", ts, n) : ts;
        dir = mp_path_join(pp, root, name);
        if (mp_mkdir(dir, 0700) == 0)
            break;
        if (errno != EEXIST) {
            mp_msg(pp->log, MSGL_WARN, "cannot create perf profiling dir %s: %s; "
                   "profiling disabled\n", dir, mp_strerror(errno));
            goto fail;
        }
        dir = NULL;
    }
    if (!dir) {
        mp_msg(pp->log, MSGL_WARN, "too many same-second perf profiling dirs; "
               "profiling disabled\n");
        goto fail;
    }
    pp->dir = dir;

    pp->frames_file = fopen(mp_path_join(pp, pp->dir, "frames.tsv"), "w");
    pp->events_file = fopen(mp_path_join(pp, pp->dir, "events.jsonl"), "w");
    if (!pp->frames_file || !pp->events_file) {
        mp_msg(pp->log, MSGL_WARN, "cannot open perf profiling files in %s: %s; "
               "profiling disabled\n", pp->dir, mp_strerror(errno));
        goto fail;
    }
    // The consumer only reads slots the producer wrote (drains swap the two
    // buffers), so uninitialized memory is never read: no 8 MB memset.
    pp->ring = talloc_size(pp, PP_RING_SIZE * sizeof(struct pp_slot));
    pp->work = talloc_size(pp, PP_RING_SIZE * sizeof(struct pp_slot));
    if (!pp->ring || !pp->work) {
        mp_msg(pp->log, MSGL_WARN, "cannot allocate perf profiling ring buffer; "
               "profiling disabled\n");
        goto fail;
    }
    if (mp_thread_create(&pp->thread, pp_writer_thread, pp)) {
        mp_msg(pp->log, MSGL_WARN, "cannot start perf profiling writer thread; "
               "profiling disabled\n");
        goto fail;
    }
#ifdef _WIN32
    // The writer must never preempt the timing-critical VO thread.
    SetThreadPriority(pp->thread, THREAD_PRIORITY_BELOW_NORMAL);
#endif

    // Publish only after the writer thread is up and every field is set.
    atomic_store_explicit(&vo->perfprofiling, pp, memory_order_release);
    perfprofiling_event(vo, PP_EVENT_SESSION_START,
        "mpv %s, vo=%s, video_sync=%d, swapchain_depth=%d, timing_offset=%.3f, "
        "display_fps_override=%.3f",
        mpv_version, vo->driver->name, vo->opts->video_sync,
        vo->opts->swapchain_depth, vo->opts->timing_offset,
        vo->opts->display_fps_override);
    mp_msg(pp->log, MSGL_V, "performance profiling enabled, output in %s\n",
           pp->dir);
    return;

fail:
    if (pp->thread)
        mp_thread_join(pp->thread);
    if (pp->frames_file)
        fclose(pp->frames_file);
    if (pp->events_file)
        fclose(pp->events_file);
    mp_mutex_destroy(&pp->lock);
    mp_cond_destroy(&pp->cond);
    talloc_free(pp);
}

void perfprofiling_destroy(struct vo *vo)
{
    struct perfprofiling *pp = perfprofiling_get(vo);
    if (!pp)
        return;
    atomic_store_explicit(&vo->perfprofiling, NULL, memory_order_release);
    mp_mutex_lock(&pp->lock);
    pp->terminate = true;
    mp_cond_signal(&pp->cond);
    mp_mutex_unlock(&pp->lock);
    mp_thread_join(pp->thread);
    mp_mutex_destroy(&pp->lock);
    mp_cond_destroy(&pp->cond);
    talloc_free(pp);
}
