/*
 * Writer side of --perfprofiling: a dedicated below-normal-priority thread
 * drains the producer ring (perfprofiling.c), formats binary records into
 * frames.tsv / events.jsonl, derives high-signal events (drops, delayed,
 * mistimed, DXGI present delays/resets) and writes the session summary.
 * All file I/O happens here, never on the VO thread.
 */

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/common.h"
#include "common/msg.h"
#include "misc/path_utils.h"
#include "mpv_talloc.h"
#include "osdep/io.h"
#include "osdep/timer.h"
#include "osdep/threads.h"
#include "video/out/perfprofiling.h"
#include "video/out/perfprofiling_internal.h"

static const char *pp_event_name(int type)
{
    switch (type) {
    case PP_EVENT_SESSION_START: return "session-start";
    case PP_EVENT_SESSION_END: return "session-end";
    case PP_EVENT_RECONFIG: return "reconfig";
    case PP_EVENT_FPS_CHANGE: return "fps-change";
    case PP_EVENT_VSYNC_RESET: return "vsync-reset";
    case PP_EVENT_PAUSE: return "pause";
    case PP_EVENT_RESUME: return "resume";
    case PP_EVENT_MISTIMED: return "mistimed";
    case PP_EVENT_DROP_SKIP: return "drop-skip";
    case PP_EVENT_DROP: return "drop";
    case PP_EVENT_DELAYED: return "delayed";
    case PP_EVENT_PRESENT_DELAY: return "present-delay";
    case PP_EVENT_DXGI_RESET: return "dxgi-vsync-reset";
    case PP_EVENT_VRR_WARN: return "vrr-warning";
    case PP_EVENT_VRR_ENGAGE: return "vrr-engage";
    case PP_EVENT_VRR_DISENGAGE: return "vrr-disengage";
    case PP_EVENT_DECODE_BEHIND: return "decode-behind";
    case PP_EVENT_RING_OVERFLOW: return "ring-overflow";
    case PP_EVENT_SWAPCHAIN_RESIZE: return "swapchain-resize";
    case PP_EVENT_LATE_FRAMES: return "late-frames";
    }
    return "unknown";
}

static void pp_write_json_string(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        unsigned char c = *s;
        switch (c) {
        case '"': fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        case '\t': fputs("\\t", f); break;
        default:
            if (c < 0x20)
                fprintf(f, "\\u%04x", c);
            else
                fputc(c, f);
        }
    }
    fputc('"', f);
}

static void pp_write_event_at(struct perfprofiling *pp, int64_t ts, int type,
                              const char *fmt, ...)
{
    if (!pp->events_file)
        return;
    char text[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    fprintf(pp->events_file, "{\"ts\":%.6f,\"event\":\"%s\",\"text\":",
            (double)(ts - pp->session_start) / 1e9, pp_event_name(type));
    pp_write_json_string(pp->events_file, text);
    fprintf(pp->events_file, "}\n");
}

static void pp_aggr_add(struct pp_aggr *a, int64_t v)
{
    if (v < 0)
        return;
    if (!a->n) {
        a->min = a->max = v;
    } else {
        if (v < a->min) a->min = v;
        if (v > a->max) a->max = v;
    }
    a->n++;
    a->sum += v;
    a->sum2 += (double)v * v;
    uint64_t idx = (uint64_t)v / PP_HIST_BIN_US;
    if (idx < PP_HIST_BINS)
        a->hist.bins[idx]++;
    else
        a->hist.overflow++;
}

static void pp_dadd(struct pp_dstats *a, double v)
{
    if (v < 0)
        return;
    if (!a->n) {
        a->min = a->max = v;
    } else {
        if (v < a->min) a->min = v;
        if (v > a->max) a->max = v;
    }
    a->n++;
    a->sum += v;
}

static int64_t pp_p95(const struct pp_aggr *a)
{
    if (!a->n)
        return -1;
    uint64_t target = (a->n * 95 + 99) / 100;
    uint64_t cum = 0;
    for (int i = 0; i < PP_HIST_BINS; i++) {
        cum += a->hist.bins[i];
        if (cum >= target)
            return (int64_t)(i + 1) * PP_HIST_BIN_US;
    }
    return (int64_t)PP_HIST_BINS * PP_HIST_BIN_US + 1000;
}

static double pp_stddev(const struct pp_aggr *a)
{
    if (a->n < 2)
        return 0;
    double mean = a->sum / a->n;
    double var = a->sum2 / a->n - mean * mean;
    return var > 0 ? sqrt(var) : 0;
}

static void pp_write_frame_line(struct perfprofiling *pp,
                                const struct pp_frame_rec *r,
                                const struct pp_dxgi_rec *d,
                                int64_t queue_age_us)
{
    if (!pp->frames_file)
        return;
    FILE *f = pp->frames_file;
    if (!pp->wrote_header) {
        fprintf(f, "# session %s\n", pp->dir);
        fprintf(f, "# time_s\tframe_id\tqueue_age_us\tpts_s\tnum_vsyncs\t"
                   "vsyncs_left\tflags\tdraw_us\tacq_us\tosd_us\trnd_us\t"
                   "wait_us\tflip_us\ttotal_us\t"
                   "submit_us\tswap_us\tprep_us\tpace_us\tpresent_us\t"
                   "dec_behind\tdec_late_maps\t"
                   "lqdt_lead_us\tpresent_interval_us\tvsync_dur_us\t"
                   "skipped_vsyncs\test_interval_us\tjitter_pct\tdrop_total\t"
                   "delayed_total\tmore_frames\t"
                   "fg_us\tfg_ratio\tfg_k\tfg_synth\tfg_repeat\t"
                   "fg_passthrough\tfg_cut\tfg_fallback\tfg_tier\t"
                   "dx_skipped\tdx_est\t"
                   "dx_measured_hz\tdx_nominal_hz\tdx_sync_refresh\t"
                   "dx_present_refresh\tdx_present_count\tdx_submit_count\t"
                   "dx_phase_us\tdx_relocks\tdx_vrr\n");
        pp->wrote_header = true;
    }
    int64_t total = r->draw_us + r->wait_us + r->flip_us;
    double pts_s = r->pts > 0 ? (double)r->pts / 1e9 : -1.0;
    int64_t lead = -1, interval = -1;
    if (r->vsync_valid) {
        int64_t flip_end = r->now + total * 1000;
        lead = (r->lqdt - flip_end) / 1000;
        if (r->prev_vsync > 0)
            interval = (r->lqdt - r->prev_vsync) / 1000;
    }
    fprintf(f, "%.6f\t%" PRIu64 "\t%lld\t%.6f\t%d\t%d\t0x%x"
               "\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld"
               "\t%d\t%d\t%d\t%d\t%d\t%d\t%d"
               "\t%lld\t%lld\t%lld"
               "\t%lld\t%.3f\t%.4f\t%lld\t%lld\t%d"
               "\t%lld\t%.3f\t%d\t%d\t%d\t%d\t%d\t%d\t%d",
            (double)(r->now - pp->session_start) / 1e9,
            r->frame_id, (long long)queue_age_us, pts_s,
            r->num_vsyncs, r->vsyncs_left, r->flags,
            (long long)r->draw_us, (long long)r->acq_us, (long long)r->osd_us,
            (long long)r->rnd_us, (long long)r->wait_us, (long long)r->flip_us,
            (long long)total,
            r->submit_us, r->swap_us, r->prep_us, r->pace_us, r->present_us,
            r->dec_behind, r->dec_late_maps,
            (long long)lead, (long long)interval,
            (long long)(r->vsync_duration >= 0 ? r->vsync_duration / 1000 : -1),
            (long long)r->skipped_vsyncs,
            r->est_interval > 0 ? (double)r->est_interval / 1000.0 : -1.0,
            r->est_jitter >= 0 ? r->est_jitter * 100.0 : -1.0,
            (long long)r->drop_count, (long long)r->delayed_count,
            r->more_frames, (long long)r->fg_us, r->fg_ratio, r->fg_k,
            r->fg_synth, r->fg_repeat, r->fg_passthrough, r->fg_cut,
            r->fg_fallback, r->fg_tier);
    if (d) {
        double mhz = d->measured_duration_qpc > 0 && d->perf_freq > 0 ?
                     (double)d->perf_freq / d->measured_duration_qpc : -1.0;
        double nhz = d->nominal_duration_qpc > 0 && d->perf_freq > 0 ?
                     (double)d->perf_freq / d->nominal_duration_qpc : -1.0;
        int64_t phase_us = -1;
        if (d->measured_duration_qpc > 0 && d->sync_qpc_time) {
            int64_t dur = d->measured_duration_qpc;
            int64_t diff = d->submit_qpc - d->sync_qpc_time;
            diff %= dur;
            if (diff < 0) diff += dur;
            // Phase within the vsync, in us: ticks -> us via the QPC rate.
            if (d->perf_freq > 0)
                phase_us = diff * INT64_C(1000000) / d->perf_freq;
        }
        fprintf(f, "\t%d\t%d\t%.3f\t%.3f\t%" PRIu64 "\t%" PRIu64
                   "\t%" PRIu64 "\t%" PRIu64 "\t%lld\t%d\t%d",
                d->skipped, d->est, mhz, nhz,
                d->sync_refresh_count, d->present_refresh_count,
                d->present_count, d->submit_count,
                (long long)phase_us, d->vsync_relocks, d->vrr);
    }
    fputc('\n', f);
}

static void pp_process_event_rec(struct perfprofiling *pp,
                                 struct pp_event_rec *r)
{
    if (r->type == PP_EVENT_MISTIMED)
        pp->mistimed_events++;
    pp_write_event_at(pp, r->now, r->type, "%s", r->text);
}

static void pp_process_dxgi(struct perfprofiling *pp, struct pp_dxgi_rec *r)
{
    pp->pending_dxgi = *r;
    pp->have_dxgi = true;
}

static void pp_process_frame(struct perfprofiling *pp, struct pp_frame_rec *r)
{
    // Pair with the queue record from vo_queue_frame() (player thread).
    int64_t qage = -1;
    unsigned qidx = r->frame_id & 63;
    if (pp->last_queue_id[qidx] == r->frame_id) {
        qage = (r->now - pp->last_queue[qidx]) / 1000;
        pp->last_queue_id[qidx] = 0;
    }

    // Derive high-signal events from the vo counters (they are reset by
    // seeks/reconfigs, which shows up as a negative delta: just rebaseline).
    if (pp->have_baseline) {
        if (r->drop_count > pp->last_drop_total) {
            int64_t d = r->drop_count - pp->last_drop_total;
            pp->drop_events += d;
            pp_write_event_at(pp, r->now, PP_EVENT_DROP,
                "frame %" PRIu64 ": +%" PRId64 " vo drop(s), total %" PRId64
                " (draw %" PRId64 " us, wait %" PRId64 " us, flip %" PRId64 " us)",
                r->frame_id, d, r->drop_count, r->draw_us, r->wait_us, r->flip_us);
        }
        if (r->delayed_count > pp->last_delayed_total) {
            int64_t d = r->delayed_count - pp->last_delayed_total;
            pp->delayed_events += d;
            pp_write_event_at(pp, r->now, PP_EVENT_DELAYED,
                "frame %" PRIu64 ": +%" PRId64 " delayed, total %" PRId64
                " (est interval %.3f us, jitter %.4f)",
                r->frame_id, d, r->delayed_count,
                r->est_interval / 1000.0, r->est_jitter);
        }
    }
    pp->last_drop_total = r->drop_count;
    pp->last_delayed_total = r->delayed_count;
    pp->have_baseline = true;

    pp->frame_count++;
    pp_aggr_add(&pp->draw, r->draw_us);
    pp_aggr_add(&pp->acq, r->acq_us);
    pp_aggr_add(&pp->osd, r->osd_us);
    pp_aggr_add(&pp->rnd, r->rnd_us);
    pp_aggr_add(&pp->fg, r->fg_us);
    pp_aggr_add(&pp->wait, r->wait_us);
    pp_aggr_add(&pp->flip, r->flip_us);
    pp_aggr_add(&pp->submit, r->submit_us);
    pp_aggr_add(&pp->swap, r->swap_us);
    pp_aggr_add(&pp->prep, r->prep_us);
    pp_aggr_add(&pp->pace, r->pace_us);
    pp_aggr_add(&pp->present, r->present_us);
    pp_aggr_add(&pp->total, r->draw_us + r->wait_us + r->flip_us);
    if (r->dec_late_maps) {
        pp->dec_late_frames++;
        pp->dec_late_maps += r->dec_late_maps;
        pp->dec_behind_max = MPMAX(pp->dec_behind_max, r->dec_behind);
    }
    pp->fg_synths += !!r->fg_synth;
    pp->fg_repeats += !!r->fg_repeat;
    pp->fg_passthroughs += !!r->fg_passthrough;
    pp->fg_cuts += !!r->fg_cut;
    pp->fg_fallbacks += !!r->fg_fallback;
    if (qage >= 0)
        pp_aggr_add(&pp->queue_age, qage);
    if (r->vsync_valid) {
        int64_t flip_end = r->now + (r->draw_us + r->wait_us + r->flip_us) * 1000;
        pp_aggr_add(&pp->lqdt_lead, (r->lqdt - flip_end) / 1000);
        if (r->prev_vsync > 0)
            pp_aggr_add(&pp->present_interval, (r->lqdt - r->prev_vsync) / 1000);
    }
    if (r->est_interval > 0)
        pp_aggr_add(&pp->est_interval, r->est_interval / 1000);
    if (r->est_jitter >= 0)
        pp_dadd(&pp->jitter, r->est_jitter);

    // Pair with the DXGI sample from the swapchain's get_vsync() (it is
    // enqueued right before the frame record by the same thread).
    struct pp_dxgi_rec *d = pp->have_dxgi ? &pp->pending_dxgi : NULL;
    if (d) {
        pp->dxgi_count++;
        pp->vrr_samples += !!d->vrr;
        pp->have_dxgi = false;
        if (d->skipped > 0) {
            pp->dxgi_present_delays += d->skipped;
            pp_write_event_at(pp, r->now, PP_EVENT_PRESENT_DELAY,
                "frame %" PRIu64 ": DXGI confirmed %d skipped vsync(s)",
                r->frame_id, d->skipped);
        }
        if (d->est == -1) {
            pp->dxgi_resets++;
            if (pp->last_dxgi_reset_time == INT64_MIN ||
                r->now - pp->last_dxgi_reset_time > MP_TIME_S_TO_NS(1)) {
                pp->last_dxgi_reset_time = r->now;
                pp_write_event_at(pp, r->now, PP_EVENT_DXGI_RESET,
                    "frame %" PRIu64 ": DXGI vsync statistics reset",
                    r->frame_id);
            }
        }
        if (d->perf_freq > 0) {
            if (d->measured_duration_qpc > 0)
                pp_dadd(&pp->measured_hz,
                        (double)d->perf_freq / d->measured_duration_qpc);
            if (d->nominal_duration_qpc > 0)
                pp_dadd(&pp->nominal_hz,
                        (double)d->perf_freq / d->nominal_duration_qpc);
            if (d->measured_duration_qpc > 0 && d->sync_qpc_time) {
                int64_t dur = d->measured_duration_qpc;
                int64_t diff = d->submit_qpc - d->sync_qpc_time;
                diff %= dur;
                if (diff < 0) diff += dur;
                // Phase within the vsync, in us: ticks -> us via the QPC rate.
                if (d->perf_freq > 0)
                    pp_aggr_add(&pp->phase,
                                diff * INT64_C(1000000) / d->perf_freq);
            }
        }
    }

    pp_write_frame_line(pp, r, d, qage);
}

static void pp_process_batch(struct perfprofiling *pp)
{
    uint64_t overflow = atomic_load(&pp->overflow_count);
    if (overflow != pp->overflow_seen) {
        pp->overflow_seen = overflow;
        pp_write_event_at(pp, mp_time_ns(), PP_EVENT_RING_OVERFLOW,
            "%llu record(s) dropped (ring full); profiling is lagging "
            "behind playback", (unsigned long long)overflow);
    }
    for (unsigned i = 0; i < pp->batch; i++) {
        struct pp_slot *slot = &pp->work[i];
        switch (slot->type) {
        case PP_REC_FRAME:
            pp_process_frame(pp, (struct pp_frame_rec *)(void *)slot->data);
            break;
        case PP_REC_DXGI:
            pp_process_dxgi(pp, (struct pp_dxgi_rec *)(void *)slot->data);
            break;
        case PP_REC_EVENT:
            pp_process_event_rec(pp, (struct pp_event_rec *)(void *)slot->data);
            break;
        case PP_REC_QUEUE: {
            struct pp_queue_rec *r = (struct pp_queue_rec *)(void *)slot->data;
            unsigned idx = r->frame_id & 63;
            pp->last_queue_id[idx] = r->frame_id;
            pp->last_queue[idx] = r->now;
            break;
        }
        }
    }
    pp->batch = 0;
    // Rate-limit the flush so 16 parallel acceptance instances do not pound
    // the disk; a crash loses at most the last ~250 ms of records.
    if (mp_time_ns() - pp->last_flush >= MP_TIME_MS_TO_NS(250)) {
        if (pp->frames_file)
            fflush(pp->frames_file);
        if (pp->events_file)
            fflush(pp->events_file);
        pp->last_flush = mp_time_ns();
    }
}

// Swap producer/consumer buffers under the lock. Returns true if there is
// work to process (records and/or a new overflow count).
static bool pp_swap_locked(struct perfprofiling *pp)
{
    unsigned count = pp->head;   // tail is always 0 (fully drained each swap)
    if (!count && atomic_load(&pp->overflow_count) == pp->overflow_seen)
        return false;
    struct pp_slot *tmp = pp->ring;
    pp->ring = pp->work;
    pp->work = tmp;
    pp->head = 0;
    pp->batch = count;
    return true;
}

static void pp_summary_line(FILE *f, const char *name, const struct pp_aggr *a)
{
    if (!a->n) {
        fprintf(f, "  %-18s (no samples)\n", name);
        return;
    }
    fprintf(f, "  %-18s %8" PRIu64 "  %8.1f  %8.1f  %8.1f  %8.1f  %8.1f\n",
            name, a->n, (double)a->min, a->sum / a->n, (double)a->max,
            (double)pp_p95(a), pp_stddev(a));
}

static void pp_summary_dstats(FILE *f, const char *name,
                              const struct pp_dstats *a, const char *unit)
{
    if (!a->n) {
        fprintf(f, "  %-18s (no samples)\n", name);
        return;
    }
    fprintf(f, "  %-18s %8" PRIu64 "  %.3f..%.3f (avg %.3f) %s\n",
            name, a->n, a->min, a->max, a->sum / a->n, unit);
}

static void pp_write_summary(struct perfprofiling *pp, int64_t end)
{
    if (!pp->dir)
        return;
    char *path = mp_path_join(pp, pp->dir, "summary.txt");
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    double dur = (double)(end - pp->session_start) / 1e9;
    fprintf(f, "mpv performance profiling summary\n");
    fprintf(f, "=================================\n");
    fprintf(f, "session:      %s\n", pp->dir);
    fprintf(f, "duration:     %.2f s\n", dur);
    fprintf(f, "frames:       %" PRIu64 " (%.2f fps)\n",
            pp->frame_count, dur > 0 ? pp->frame_count / dur : 0);
    fprintf(f, "ring drops:   %llu record(s)\n",
            (unsigned long long)atomic_load(&pp->overflow_count));
    fprintf(f, "\ncounters:\n");
    fprintf(f, "  output drops (vo drop_count delta): %" PRIu64 "\n",
            pp->drop_events);
    fprintf(f, "  vo-delayed frames:                  %" PRIu64 "\n",
            pp->delayed_events);
    fprintf(f, "  mistimed frames:                    %" PRIu64 "\n",
            pp->mistimed_events);
    fprintf(f, "  present delays (DXGI confirmed):    %" PRIu64 "\n",
            pp->dxgi_present_delays);
    fprintf(f, "  DXGI vsync resets:                  %" PRIu64 "\n",
            pp->dxgi_resets);
    fprintf(f, "  VRR present samples:                %" PRIu64 "\n",
            pp->vrr_samples);
    fprintf(f, "  FG synthesized/repeated:            %" PRIu64 " / %" PRIu64 "\n",
            pp->fg_synths, pp->fg_repeats);
    fprintf(f, "  FG passthrough/cut/fallback:         %" PRIu64 " / %" PRIu64
               " / %" PRIu64 "\n",
            pp->fg_passthroughs, pp->fg_cuts, pp->fg_fallbacks);
    // A frame mapped while its decode fence is unsignaled inserts a GPU wait
    // into the render queue: everything submitted behind it (including the
    // present) waits for the decoder. Non-zero here means the decoder is not
    // running ahead of the renderer.
    fprintf(f, "  hwdec maps before decode done:      %" PRIu64 " map(s) in %"
               PRIu64 " frame(s), worst deficit %" PRId64 " fence value(s)\n",
            pp->dec_late_maps, pp->dec_late_frames, pp->dec_behind_max);
    fprintf(f, "\ntiming (us):\n");
    fprintf(f, "  %-18s %8s  %8s  %8s  %8s  %8s  %8s\n",
            "metric", "n", "min", "avg", "max", "p95", "stddev");
    pp_summary_line(f, "draw", &pp->draw);
    pp_summary_line(f, "acq", &pp->acq);
    pp_summary_line(f, "osd", &pp->osd);
    pp_summary_line(f, "rnd", &pp->rnd);
    pp_summary_line(f, "fg_gpu", &pp->fg);
    pp_summary_line(f, "wait", &pp->wait);
    pp_summary_line(f, "flip", &pp->flip);
    pp_summary_line(f, "  flip:submit", &pp->submit);
    pp_summary_line(f, "  flip:swap", &pp->swap);
    pp_summary_line(f, "    swap:pace", &pp->pace);
    pp_summary_line(f, "    swap:present", &pp->present);
    pp_summary_line(f, "  flip:prepare", &pp->prep);
    pp_summary_line(f, "total", &pp->total);
    pp_summary_line(f, "queue_age", &pp->queue_age);
    pp_summary_line(f, "lqdt_lead", &pp->lqdt_lead);
    pp_summary_line(f, "present_interval", &pp->present_interval);
    pp_summary_line(f, "est_interval", &pp->est_interval);
    pp_summary_dstats(f, "jitter", &pp->jitter, "(ratio)");
    if (pp->dxgi_count) {
        fprintf(f, "\nDXGI (D3D12/D3D11):\n");
        fprintf(f, "  samples:      %" PRIu64 "\n", pp->dxgi_count);
        pp_summary_dstats(f, "measured_hz", &pp->measured_hz, "Hz");
        pp_summary_dstats(f, "nominal_hz", &pp->nominal_hz, "Hz");
        pp_summary_line(f, "phase", &pp->phase);
    }
    if (pp->total.n) {
        fprintf(f, "\ntotal_us histogram (0.25 ms bins, top 16):\n");
        struct {
            int idx;
            uint32_t cnt;
        } top[16] = {0};
        for (int i = 0; i < PP_HIST_BINS; i++) {
            uint32_t c = pp->total.hist.bins[i];
            if (!c)
                continue;
            int p = 0;
            while (p < 16 && top[p].cnt >= c)
                p++;
            if (p < 16) {
                memmove(&top[p + 1], &top[p],
                        (16 - p - 1) * sizeof(top[0]));
                top[p].idx = i;
                top[p].cnt = c;
            }
        }
        for (int i = 0; i < 16 && top[i].cnt; i++) {
            fprintf(f, "  %6.2f..%6.2f ms  %8u\n",
                    (double)top[i].idx * PP_HIST_BIN_US / 1000.0,
                    (double)(top[i].idx + 1) * PP_HIST_BIN_US / 1000.0,
                    top[i].cnt);
        }
        if (pp->total.hist.overflow)
            fprintf(f, "  > %.2f ms        %8" PRIu64 "\n",
                    (double)PP_HIST_BINS * PP_HIST_BIN_US / 1000.0,
                    pp->total.hist.overflow);
    }
    fclose(f);
}

static void pp_finish(struct perfprofiling *pp)
{
    int64_t end = mp_time_ns();
    pp_write_event_at(pp, end, PP_EVENT_SESSION_END,
        "duration %.3f s, frames %" PRIu64 ", drops %" PRIu64
        ", delayed %" PRIu64 ", mistimed %" PRIu64,
        (double)(end - pp->session_start) / 1e9, pp->frame_count,
        pp->drop_events, pp->delayed_events, pp->mistimed_events);
    pp_write_summary(pp, end);
    if (pp->frames_file) {
        fclose(pp->frames_file);
        pp->frames_file = NULL;
    }
    if (pp->events_file) {
        fclose(pp->events_file);
        pp->events_file = NULL;
    }
    mp_msg(pp->log, MSGL_V, "performance profiling summary written to %s\n",
           pp->dir);
}

MP_THREAD_VOID pp_writer_thread(void *ptr)
{
    struct perfprofiling *pp = ptr;
    mp_thread_set_name("perfprofiling");
    for (;;) {
        mp_mutex_lock(&pp->lock);
        bool got = pp_swap_locked(pp);
        bool term = pp->terminate;
        if (!got && !term)
            mp_cond_timedwait(&pp->cond, &pp->lock, MP_TIME_S_TO_NS(1));
        mp_mutex_unlock(&pp->lock);
        if (got)
            pp_process_batch(pp);
        if (term) {
            // One last drain for records enqueued before the terminate flag.
            mp_mutex_lock(&pp->lock);
            pp_swap_locked(pp);
            mp_mutex_unlock(&pp->lock);
            if (pp->batch)
                pp_process_batch(pp);
            break;
        }
    }
    pp_finish(pp);
    MP_THREAD_RETURN();
}
