/*
 * Performance profiling and debug logging for the D3D12/D3D11 VO paths.
 *
 * When --perfprofiling is enabled (default), every rendered frame, the
 * presentation feedback of the swapchain (DXGI frame statistics) and all
 * high-signal timing events (drops, delays, mistimed frames, vsync resets,
 * mode changes) are written into a timestamped subfolder next to the mpv
 * binary:
 *
 *   perfprofiling/<YYYY-MM-DD_HH-MM-SS>/
 *     frames.tsv     one line per rendered/attempted frame
 *     events.jsonl   one JSON object per notable event
 *     summary.txt    session-level aggregates (min/avg/max/p95 histograms)
 *
 * The producer side is deliberately cheap: records are copied into a fixed
 * ring buffer and a dedicated below-normal-priority writer thread formats
 * them into the files, so disk I/O can never stall the VO thread. If the
 * ring is full, records are dropped and counted instead of blocking.
 */

#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "common/msg.h"
#include "video/out/vo.h"

struct vo_frame;
struct vo_vsync_info;

// Read the profiling state. NULL while profiling is inactive. Safe from any
// thread: the VO thread publishes the pointer with release semantics once the
// writer thread is running and all fields are initialized.
static inline struct perfprofiling *perfprofiling_get(struct vo *vo)
{
    return atomic_load_explicit(&vo->perfprofiling, memory_order_acquire);
}

// Event types written to events.jsonl. Some are emitted by the producers
// (vo.c, player/video.c, the DXGI contexts), others (drops, delays, present
// delays) are derived by the writer thread from the frame/DXGI record stream.
enum perfprofiling_event {
    PP_EVENT_SESSION_START = 1,
    PP_EVENT_SESSION_END,
    PP_EVENT_RECONFIG,
    PP_EVENT_FPS_CHANGE,
    PP_EVENT_VSYNC_RESET,
    PP_EVENT_PAUSE,
    PP_EVENT_RESUME,
    PP_EVENT_MISTIMED,
    PP_EVENT_DROP_SKIP,
    PP_EVENT_DROP,              // derived: vo drop counter advanced
    PP_EVENT_DELAYED,           // derived: vo-delayed counter advanced
    PP_EVENT_PRESENT_DELAY,     // derived: DXGI confirmed skipped vsync(s)
    PP_EVENT_DXGI_RESET,        // derived: DXGI vsync statistics reset
    PP_EVENT_VRR_WARN,
    PP_EVENT_VRR_ENGAGE,        // VRR presentation engaged / retargeted / confirmed
    PP_EVENT_VRR_DISENGAGE,     // VRR presentation left (focus, eligibility, revert)
    PP_EVENT_DECODE_BEHIND,     // hwdec: frame decode fence not signaled yet
    PP_EVENT_RING_OVERFLOW,
    PP_EVENT_SWAPCHAIN_RESIZE,  // requested and actual output-buffer geometry
    PP_EVENT_LATE_FRAMES,       // GPU too slow for the video, or fast enough again
};

// DXGI presentation snapshot taken by the D3D12/D3D11 contexts during
// get_vsync(). Only filled while --perfprofiling is active.
struct pp_dxgi_sample {
    int64_t now;                 // mp_time_ns()
    int64_t perf_freq;           // QPC frequency
    int64_t sync_qpc_time;       // DXGI SyncQPCTime (QPC ticks)
    int64_t submit_qpc;          // QPC of last present submission
    uint64_t sync_refresh_count;
    uint64_t present_refresh_count;
    uint64_t present_count;
    uint64_t submit_count;
    int64_t measured_duration_qpc;
    int64_t nominal_duration_qpc;
    int32_t skipped;             // confirmed skipped vsyncs (mp_dxgi_present_sync)
    int32_t est;                 // vsync estimator state (-1 = reset)
    int32_t vsync_relocks;
    int32_t vsync_armed;
    int32_t vrr;                 // 1 while VRR (tearing) presentation is engaged
};

// Create the profiler (lazy: called on first reconfig, VO thread). No-op if
// --perfprofiling is disabled. On failure it logs a warning and stays NULL.
void perfprofiling_init(struct vo *vo);

// Stop the writer thread, flush remaining records and write summary.txt.
// Must be called before the vo is freed. Safe with a NULL/inactive profiler.
void perfprofiling_destroy(struct vo *vo);

// --- Hot-path frame hooks (VO thread only) ---

void perfprofiling_frame_begin(struct vo *vo, const struct vo_frame *frame,
                               bool paused);
void perfprofiling_frame_draw(struct vo *vo, bool visible);
// Draw-phase breakdown (swapchain acquire / OSD update / render), all in us.
// Called from the VO driver's draw_frame before it returns; fields stay 0
// for drivers that do not report phases.
void perfprofiling_frame_phases(struct vo *vo, int64_t acq_us, int64_t osd_us,
                                int64_t rnd_us);
// Frame-synthesis outcome for the current draw. `fg_us` is a delayed,
// non-blocking GPU timer observation (-1 when none retired on this draw), and
// `tier` is renderer-defined but stable within a session.
void perfprofiling_frame_generation(struct vo *vo, int64_t fg_us,
                                    float ratio, unsigned k, bool synthesized,
                                    bool repeated, bool passthrough, bool cut,
                                    bool fallback, int tier);
void perfprofiling_frame_flip_begin(struct vo *vo);
// Flip-phase breakdown (frame submit / swapchain swap / ahead-of-time
// prepare), all in us. Called from the VO driver's flip_page.
void perfprofiling_frame_flip_phases(struct vo *vo, int64_t submit_us,
                                     int64_t swap_us, int64_t prep_us);
// Split of the swap phase into the VRR present-pacing wait and the Present()
// call. Reported by the swapchain backend; 0 when it does not pace.
void perfprofiling_frame_present_phases(struct vo *vo, int64_t pace_us,
                                        int64_t present_us);
// hwdec surface readiness at map time: `behind` is how many decode-fence
// values the frame still needs (0 = already decoded). A non-zero value means
// a GPU wait was inserted into the render queue, which stalls everything
// submitted behind it. Called for every map, in both the draw and the
// ahead-of-time prepare phase.
void perfprofiling_frame_decode(struct vo *vo, int64_t behind);
void perfprofiling_frame_flip(struct vo *vo, const struct vo_vsync_info *vsync,
                              bool vsync_valid, int64_t prev_vsync,
                              int64_t base_vsync, double est_interval,
                              double est_jitter, int64_t drop_count,
                              int64_t delayed_count, int vsyncs_left,
                              bool more_frames);
void perfprofiling_frame_dropped(struct vo *vo, int64_t drop_count,
                                 int vsyncs_left);

// Called from the player thread when a frame is handed to the VO (locked
// internally; the VO thread is never blocked by this).
void perfprofiling_queue(struct vo *vo, uint64_t frame_id, int64_t pts);

// Thread-safe event emission (used by vo.c, player/video.c, DXGI contexts).
void perfprofiling_event(struct vo *vo, int type, const char *fmt, ...)
    MP_PRINTF_ATTRIBUTE(3, 4);

// Called by the D3D12/D3D11 contexts from get_vsync() (VO thread).
void perfprofiling_dxgi(struct vo *vo, const struct pp_dxgi_sample *sample);
