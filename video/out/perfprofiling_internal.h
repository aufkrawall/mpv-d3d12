/*
 * Internal layout shared between the perfprofiling producer (VO/player
 * threads) and its dedicated writer thread. Not installed; the public API
 * lives in perfprofiling.h.
 */

#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "osdep/threads.h"

struct vo;
struct mp_log;

#define PP_SLOT_SIZE 320
#define PP_RING_SHIFT 14                     // 16384 slots x 320 B = 5 MB
#define PP_RING_SIZE (1u << PP_RING_SHIFT)
#define PP_RING_MASK (PP_RING_SIZE - 1)

// Histogram: 0.25 ms bins covering 0..32 ms (larger values go to overflow).
#define PP_HIST_BINS 128
#define PP_HIST_BIN_US 250

enum pp_rec_type {
    PP_REC_FRAME = 1,
    PP_REC_DXGI = 2,
    PP_REC_EVENT = 3,
    PP_REC_QUEUE = 4,
};

struct pp_slot {
    uint32_t type;
    uint32_t size;
    uint8_t data[PP_SLOT_SIZE - 8];
};
_Static_assert(sizeof(struct pp_slot) == PP_SLOT_SIZE, "pp slot size");

#define PP_F_DISPLAY_SYNCED (1u << 0)
#define PP_F_REPEAT         (1u << 1)
#define PP_F_REDRAW         (1u << 2)
#define PP_F_STILL          (1u << 3)
#define PP_F_DROPPED        (1u << 4)
#define PP_F_PAUSED         (1u << 5)
#define PP_F_VISIBLE        (1u << 6)

struct pp_frame_rec {
    int64_t now;                 // mp_time_ns() at frame start
    int64_t pts;                 // frame pts (ns, mp_time base; -1 unknown)
    uint64_t frame_id;
    int32_t num_vsyncs;
    int32_t vsyncs_left;
    double vsync_offset;         // seconds (copied from vo_frame)
    double vsync_interval;       // seconds (copied from vo_frame)
    double ideal_duration;       // seconds (copied from vo_frame)
    uint32_t flags;
    int64_t draw_us;
    int64_t wait_us;
    int64_t flip_us;
    int64_t acq_us;              // draw phase: swapchain buffer acquire
    int64_t osd_us;              // draw phase: OSD overlay update
    int64_t rnd_us;              // draw phase: pl_render_image_mix
    // flip phase breakdown; flip_us = submit + swap + prep (+ hook overhead)
    int32_t submit_us;           // flip phase: pl_swapchain_submit_frame
    int32_t swap_us;             // flip phase: ra_swapchain swap_buffers
    int32_t prep_us;             // flip phase: ahead-of-time frame prepare
    int32_t pace_us;             // within swap: VRR present-pacing wait
    int32_t present_us;          // within swap: the Present() call itself
    // hwdec surface readiness, summed over every map this frame performed
    // (the displayed frame in the draw phase, the pre-rendered one in prep)
    int32_t dec_behind;          // largest decode-fence deficit seen (frames)
    int32_t dec_late_maps;       // maps whose decode fence had not signaled
    int64_t fg_us;               // delayed non-blocking FG GPU observation
    float fg_ratio;              // display/source frame-rate ratio
    int32_t fg_k;                // whole-vsync hold factor
    int32_t fg_synth;
    int32_t fg_repeat;
    int32_t fg_passthrough;
    int32_t fg_cut;
    int32_t fg_fallback;
    int32_t fg_tier;
    int64_t vsync_duration;      // ns, -1 unknown
    int64_t skipped_vsyncs;      // -1 unknown
    int64_t lqdt;                // last_queue_display_time (ns)
    int64_t prev_vsync;          // ns
    int64_t base_vsync;          // ns
    double est_interval;         // ns
    double est_jitter;           // ratio
    int64_t drop_count;
    int64_t delayed_count;
    int32_t vsync_valid;
    int32_t more_frames;
};
_Static_assert(sizeof(struct pp_frame_rec) <= PP_SLOT_SIZE - 8, "frame rec");

struct pp_dxgi_rec {
    int64_t now;
    int64_t perf_freq;
    int64_t sync_qpc_time;
    int64_t submit_qpc;
    uint64_t sync_refresh_count;
    uint64_t present_refresh_count;
    uint64_t present_count;
    uint64_t submit_count;
    int64_t measured_duration_qpc;
    int64_t nominal_duration_qpc;
    int32_t skipped;
    int32_t est;
    int32_t vsync_relocks;
    int32_t vsync_armed;
    int32_t vrr;
};
_Static_assert(sizeof(struct pp_dxgi_rec) <= PP_SLOT_SIZE - 8, "dxgi rec");

struct pp_event_rec {
    int64_t now;
    int32_t type;
    int32_t pad;
    int64_t i[4];
    double d[4];
    char text[160];
};
_Static_assert(sizeof(struct pp_event_rec) <= PP_SLOT_SIZE - 8, "event rec");

struct pp_queue_rec {
    int64_t now;
    uint64_t frame_id;
    int64_t pts;
};

struct pp_hist {
    uint32_t bins[PP_HIST_BINS];
    uint64_t overflow;
};

struct pp_aggr {
    uint64_t n;
    int64_t min, max;
    double sum, sum2;
    struct pp_hist hist;
};

struct pp_dstats {               // double statistics (jitter, Hz)
    uint64_t n;
    double min, max, sum;
};

struct perfprofiling {
    struct mp_log *log;
    struct vo *vo;
    char *dir;
    FILE *frames_file;
    FILE *events_file;

    mp_mutex lock;               // protects ring + enqueue
    mp_cond cond;
    struct pp_slot *ring;        // producer buffer
    struct pp_slot *work;        // consumer buffer (swapped each drain)
    unsigned head;               // next free slot in ring (tail is always 0;
                                 // the consumer fully drains before swapping)
    unsigned batch;              // records in work[] to process
    atomic_ulong overflow_count; // records dropped because the ring was full
    uint64_t overflow_seen;      // writer-side copy (already reported)
    bool terminate;
    mp_thread thread;

    // VO-thread scratch state for the frame currently being processed
    struct pp_frame_rec cur;
    bool cur_valid;
    int64_t t_draw_end;
    int64_t t_flip_begin;

    // Writer-thread state (touched only by the writer thread)
    uint64_t last_queue[64];     // mp_time_ns() per frame_id & 63
    uint64_t last_queue_id[64];
    int64_t last_drop_total, last_delayed_total;
    bool have_baseline;
    struct pp_dxgi_rec pending_dxgi;
    bool have_dxgi;
    bool wrote_header;
    int64_t last_flush;          // rate-limit fflush to 4/s per session
    int64_t last_dxgi_reset_time;
    int64_t session_start;       // mp_time_ns()
    uint64_t frame_count;
    uint64_t drop_events, delayed_events, mistimed_events;
    uint64_t dxgi_count, dxgi_present_delays, dxgi_resets;
    uint64_t vrr_samples;
    uint64_t fg_synths, fg_repeats, fg_passthroughs, fg_cuts, fg_fallbacks;
    struct pp_aggr draw, wait, flip, acq, osd, rnd, fg, total, queue_age,
                   lqdt_lead;
    struct pp_aggr present_interval, est_interval, phase;
    struct pp_aggr submit, swap, prep, pace, present;
    uint64_t dec_late_frames;   // frames that mapped an undecoded surface
    uint64_t dec_late_maps;     // such maps in total
    int64_t dec_behind_max;     // worst decode-fence deficit seen
    struct pp_dstats jitter, measured_hz, nominal_hz;
};

// Producer-side enqueue (lock-protected; drops and counts when full).
void pp_enqueue(struct perfprofiling *pp, uint32_t type,
                const void *data, size_t size);

// Writer thread entry point (perfprofiling_writer.c).
MP_THREAD_VOID pp_writer_thread(void *ptr);
