/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef MP_D3D12_VRR_H
#define MP_D3D12_VRR_H

#include <stdbool.h>
#include <stdint.h>

// Pure byte-buffer header (no platform dependency) that owns
// enum mp_edid_vrr_source, carried by mp_d3d12_vrr_input below.
#include "video/out/win32/edid.h"

// Tuning constants (exposed for unit tests):
//
// VRR presentation can never exceed the panel's maximum refresh rate, so a
// target rate above this fraction of the reported refresh rate is rejected:
// the remaining headroom absorbs scheduling jitter without the panel missing
// refreshes.
#define MP_D3D12_VRR_MAX_DISPLAY_RATIO 0.98
// The declared rate should clear the panel's VRR floor, so that the declared
// grid *is* the panel's refresh grid. Below the floor the panel runs its own
// LFC and refreshes 2-3x per declared slot at an arbitrary phase, which is
// still judder-free but no longer the cadence mpv scheduled.
//
// The panel usually states its range in its EDID, and when it does,
// `mp_d3d12_vrr_input.vrr_floor` carries the real floor and the guess below is
// not used at all. When it does not, this fraction of the maximum refresh rate
// is a safe upper bound for the floor: LFC needs max >= 2 x min to work at
// all, so every LFC-capable display has its floor at or below half its maximum
// (48/144, 48/165, 48/240, 30/60). Targeting at least this rate therefore
// clears the floor of any panel that can do LFC, while keeping the multiple
// as small as the constraint allows - the point is to stop presenting into
// the panel's own LFC region, not to maximize the present rate.
//
// The guess is deliberately only a *preference*: it can be given up when the
// refresh-rate cap does not leave room for it. A stated floor cannot - see
// mp_d3d12_vrr_target().
#define MP_D3D12_VRR_FLOOR_RATIO 0.5
// Aim this far above a stated floor rather than exactly at it: a declared rate
// sitting on the floor lands on the panel's LFC hysteresis, where small timing
// variations flip the panel in and out of its own frame doubling. (This too is
// a preference; only the bare floor is hard.)
#define MP_D3D12_VRR_FLOOR_MARGIN 1.05
// Lower bound on the multiple, independent of the floor rule: presenting each
// frame at least twice is what driver LFC does, and it keeps the panel out of
// the low-rate region where VRR brightness flicker is most visible.
#define MP_D3D12_VRR_MIN_MULTIPLE 2
// A measured display rate confirms VRR engagement when it matches the target
// rate, or an integer LFC multiple of it (the panel repeating frames below
// its VRR floor), within this relative tolerance. An LFC multiple that also
// lands on the panel's own nominal refresh rate proves nothing and is
// rejected - see mp_d3d12_vrr_confirmed().
#define MP_D3D12_VRR_CONFIRM_TOLERANCE 0.03
#define MP_D3D12_VRR_CONFIRM_MULTIPLES 4

// dx_present_sync assumes presents land on a fixed refresh grid. The
// confirmed-delay detector is disabled while VRR is engaged, and
// confirmation gives the panel at least this much wall time (of actual
// presents) to leave its fixed rate before auto mode reverts: monitor VRR
// switch latency alone can be several hundred milliseconds, and the refresh
// rate then takes up to a few seconds to arrive at the declared one. It is also
// how long auto mode goes on without any usable measurement.
#define MP_D3D12_VRR_CONFIRM_TIME_NS INT64_C(3000000000) // 3 s
#define MP_D3D12_VRR_CONFIRM_MIN_SAMPLES 30
// Measuring the refresh clock, see struct mp_d3d12_vrr_evidence. A window has to
// be long enough for a DXGI sample that is off by one refresh to stay within the
// tolerance.
#define MP_D3D12_VRR_EVIDENCE_WINDOW_NS INT64_C(500000000) // 500 ms
#define MP_D3D12_VRR_EVIDENCE_MIN_REFRESHES 48
// How close to the nominal refresh rate counts as the fixed rate.
#define MP_D3D12_VRR_NOMINAL_TOLERANCE 0.03
// Consecutive windows needed for a verdict. Neighbors share the sample between
// them, so a bad one can't push two of them in the same direction.
#define MP_D3D12_VRR_EVIDENCE_FOLLOWS 2
#define MP_D3D12_VRR_EVIDENCE_IGNORES 3
// How often a refused display may prove that it has a variable refresh rate after
// all. Only limits the damage if one keeps changing its mind.
#define MP_D3D12_VRR_EVIDENCE_RETRIES 3
// When a refused display is tried again by itself: whatever kept it from following
// (e.g. another program) may be gone. Each failure doubles the time, because an
// attempt can tear for up to MP_D3D12_VRR_CONFIRM_TIME_NS on a fixed-rate display.
#define MP_D3D12_VRR_RETRY_MIN_NS INT64_C(10000000000)  // 10 s
#define MP_D3D12_VRR_RETRY_MAX_NS INT64_C(600000000000) // 10 min
// Window and stability gate for the source-rate estimate. The state machine
// feeds this once per *video frame*, not once per repeated present. A trimmed
// duration mean recovers fractional cadences from rounded container PTS while
// rejecting one short and one long outlier. A materially different cadence
// must then remain stable for several frames, so VFR transitions publish one
// new rate instead of walking through every mixed-window average.
#define MP_D3D12_VRR_RATE_WINDOW 9
#define MP_D3D12_VRR_RATE_TRACK_RATIO 0.02
#define MP_D3D12_VRR_RATE_STABLE_RATIO 0.005
#define MP_D3D12_VRR_RATE_STABLE_FRAMES 3
// Consecutive frames the core must present without display sync before VRR
// treats it as the sync mode having changed. Whether the core places frames
// on a vsync grid is a *mode*, but the signal reaching the VO is per frame,
// and it legitimately goes false for a frame or two around a seek. Acting on
// a single frame cost a full disengage/re-engage cycle mid-seek - present
// mode switch, estimator reset, interpolation un- and re-suppressed, two
// display-rate round trips through the core, and a fresh 3 s confirmation
// window - for a transient that was over before any of it finished.
#define MP_D3D12_VRR_UNSYNCED_FRAMES 10
// A present this far past its slot is not a render overrun but a break in
// playback (seek, resize, unpause, occlusion): the panel has long left the
// presented cadence, so the grid is re-anchored instead of keeping its phase.
// Shorter gaps keep the phase - see mp_d3d12_vrr_pacer_slot().
//
// This is a wall-clock horizon, not a slot count, because what it measures is
// a property of the *panel*: a VRR display self-refreshes at its own floor
// while it waits for a present, so after ~100 ms it has scanned out several
// frames on its own and the grid's phase means nothing. It is also the
// horizon vo.c uses to give up on a late frame. Expressed in slots the same
// number would be 250 ms at a declared 48 Hz and 50 ms at 240 Hz - i.e. it
// would restart (and throw away the core's whole vsync sample ring) far too
// eagerly exactly where slots are shortest.
#define MP_D3D12_VRR_PACER_RESTART_NS INT64_C(100000000) // 100 ms
// ...but never restart on a gap of only a few slots, whatever the declared
// rate: a restart costs the core its sample history, and at a low declared
// rate 100 ms is only a handful of slots.
#define MP_D3D12_VRR_PACER_RESTART_MIN_SLOTS 4

// After a late present, the grid gets its phase back in steps of at most this
// fraction of a slot. See mp_d3d12_vrr_pacer_min_gap().
#define MP_D3D12_VRR_PACER_RECOVER_RATIO 0.2

// Bounds on the busy-wait tail of the pacing wait, and the rate at which the
// margin relaxes. See mp_d3d12_vrr_spin_update(): a waitable timer's wake-up
// is late by a few hundred microseconds, which on a VRR panel is not a
// rounding error but the refresh interval itself - the panel refreshes when
// the present arrives, so every microsecond of wake-up jitter is refresh-rate
// jitter. Spinning out the last stretch is the only way to place a present
// with better than timer resolution on Windows.
#define MP_D3D12_VRR_SPIN_MIN_NS INT64_C(50000)    // 50 us
#define MP_D3D12_VRR_SPIN_MAX_NS INT64_C(1500000)  // 1.5 ms
// ...and never spend more than this fraction of a declared slot spinning: the
// bound above is a wall-clock figure, and at a 240 Hz declared rate 1.5 ms is
// more than a third of the slot.
#define MP_D3D12_VRR_SPIN_MAX_SLOT_RATIO 0.25
// Per-wait decay of the margin, so one long wake-up does not hold the margin
// (and the CPU it burns) high for the rest of the session. 1/64 halves it in
// ~44 presents, well under a second at any declared rate.
#define MP_D3D12_VRR_SPIN_DECAY 64

// Debounced view of "is the core placing frames on a vsync grid?". Pure data
// so the debounce can be unit tested without a VO.
struct mp_d3d12_vrr_sync_state {
    bool synced;    // the debounced answer
    int unsynced;   // consecutive non-display-synced frames seen
};

// Robust source-rate estimator. Pure data so fixed-rate, VFR and repeated
// presentation behavior can be unit tested without a VO.
struct mp_d3d12_vrr_rate_filter {
    double samples[MP_D3D12_VRR_RATE_WINDOW];
    int num_samples;
    int next_sample;
    uint64_t frame_id;
    bool have_frame;
    double rate;
    double candidate_rate;
    int candidate_samples;
};

// Feed the source-derived, playback-speed-adjusted duration of the currently
// queued video frame. Repeated presents carry the same frame_id and therefore
// do not bias the window. Returns the current stable rate, or 0 until a full
// window establishes the initial cadence.
double mp_d3d12_vrr_rate_update(struct mp_d3d12_vrr_rate_filter *st,
                                uint64_t frame_id, double duration);

// Feed one per-frame observation (1 display-synced, 0 not, -1 nothing queued)
// and return the debounced answer. A frame that is display-synced answers
// immediately - engaging late costs nothing, and the state machine has other
// reasons to wait. Losing display sync only takes effect after
// MP_D3D12_VRR_UNSYNCED_FRAMES consecutive frames without it, so a seek
// cannot flap the VRR state machine. "Nothing queued" is not an observation
// at all: an out-of-band redraw between frames must neither confirm nor deny.
bool mp_d3d12_vrr_sync_update(struct mp_d3d12_vrr_sync_state *st, int sample);

// Adaptive busy-wait margin for the pacing wait. Pure data so the adaptation
// can be unit tested without a timer.
struct mp_d3d12_vrr_spin {
    int64_t margin;  // QPC ticks spun rather than slept, 0 before the first
                     // observation
};

// Feed the overshoot of one timer wake-up (how much later than requested it
// returned, in QPC ticks) and return the margin the next wait should reserve
// for spinning, clamped to [lo, hi].
//
// The margin tracks the *worst* recent wake-up rather than the average one: a
// wake-up later than the margin puts the present past its slot, which is
// exactly the jitter the spin exists to remove, whereas a margin larger than
// needed only costs CPU. The decay keeps that from being a one-way ratchet.
int64_t mp_d3d12_vrr_spin_update(struct mp_d3d12_vrr_spin *st,
                                 int64_t overshoot, int64_t lo, int64_t hi);

// Present pacing state for the declared grid. Pure data so the scheduling
// decision can be unit tested without a D3D12 device.
struct mp_d3d12_vrr_pacer {
    bool valid;      // grid anchored (a present was paced since engage)
    bool jumped;     // grid re-anchored since the last present (break/engage)
    int64_t base;    // QPC timestamp of the grid origin
    int64_t count;   // slots consumed on the grid since the origin
    int64_t next;    // QPC timestamp of the next slot
    int64_t last;    // QPC timestamp the last present was paced to
    // Grid index of the slot the last present consumed, counted from the
    // origin (so `index` restarts at 0 on every re-anchor). The caller needs
    // it to count *unfilled* slots exactly: deriving that from the wall-clock
    // spacing of two presents rounds, and a present that arrives late is
    // deliberately not on its slot's timestamp, so the rounded difference
    // over-reports a skip whenever the overrun exceeds half a slot.
    int64_t index;
};

enum mp_d3d12_vrr_mode {
    VRR_MODE_NO = 0,    // never tear-present (default)
    VRR_MODE_YES,       // tear-present when eligible, unverified
    VRR_MODE_AUTO,      // tear-present when eligible and verified engaged
};

// Everything the engagement decision depends on. Pure data so the decision
// can be unit tested without a D3D12 device.
struct mp_d3d12_vrr_input {
    int mode;              // enum mp_d3d12_vrr_mode
    bool focus_only;       // only while the video window has focus
    double min_rate;       // target presentation rate floor, 0 = doubling
    bool capable;          // swapchain created with DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING
    bool focused;          // video window has keyboard focus
    bool frame_gen;        // frame generation owns the temporal path
    double video_rate;     // video frame rate, 0 = unknown
    double display_rate;   // reported refresh rate, 0 = unknown
    double vrr_floor;      // panel's stated VRR floor in Hz, 0 = no stated range
    // Where vrr_floor comes from (enum mp_edid_vrr_source). Only
    // MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC is an adaptive-sync statement;
    // the range-limits fallback states the mode range, which fixed-refresh
    // panels carry too. Backends never report a range-describing source
    // without its numeric range.
    enum mp_edid_vrr_source vrr_source;
    bool paused;           // playback is paused
    bool minimized;        // video window is minimized/occluded
    bool fps_override;     // --display-fps-override is in effect
    bool display_synced;   // the core places the frame on a vsync grid
};

// Paused refresh (--d3d12-vrr-pause-refresh). A variable-refresh panel
// refreshes when a frame arrives, and that holds for synchronized Present(1)
// as much as for tearing presents: driver windowed VRR (G-SYNC, FreeSync,
// Adaptive-Sync) follows the window's presents either way. Display-sync
// playback presents on every refresh, which keeps the panel at its maximum
// rate; a paused player stops presenting altogether, and the panel - with the
// mouse pointer and every other window - drops to its VRR floor until
// playback resumes. Leaving tearing presentation (the managed-VRR pause gate)
// cannot change that; only presents arriving at the refresh rate can.
//
// So while paused the VO loop keeps re-presenting the current frame with the
// configured (nonzero) sync interval. The flip queue paces it: every present
// waits for a free buffer, one lands per refresh, and the panel runs at its
// maximum rate as if VRR were off. Re-presents reuse the renderer's cached
// frame. The driver's display-wide VRR settings are never touched.
enum mp_d3d12_pause_refresh_mode {
    PAUSE_REFRESH_NO = 0,  // a paused window presents only on redraws
    PAUSE_REFRESH_YES,     // whenever paused and not minimized
    PAUSE_REFRESH_AUTO,    // only where a VRR panel would follow (default)
};

// Everything the paused-refresh decision depends on. Pure data so it can be
// unit tested without a window.
struct mp_d3d12_pause_refresh_input {
    int mode;              // enum mp_d3d12_pause_refresh_mode
    int sync_interval;     // configured --d3d12-sync-interval
    bool window;           // presenting to a window (not a composition target)
    bool focused;          // video window has keyboard focus
    bool minimized;        // video window is minimized
    double vrr_min_hz;     // panel's stated VRR range, 0 = not stated
    double vrr_max_hz;
    enum mp_edid_vrr_source vrr_source; // where vrr_min_hz/vrr_max_hz came from
};

// Should a paused window keep presenting its frame on every refresh?
//
// Never with sync interval 0: such a present does not wait for a refresh, so
// nothing would pace the re-presents. Never while minimized: nothing is shown.
// auto additionally requires the conditions under which the panel follows
// mpv at all - a window with keyboard focus (windowed driver VRR follows the
// foreground application) on a display whose EDID explicitly declares
// adaptive-sync support (CTA adaptive-sync vendor block or DisplayID 2.0
// Adaptive-Sync block; base-block range limits alone are carried by fixed
// displays too and do not count). A display that declares none is either
// fixed-refresh or unknown; yes covers the latter.
bool mp_d3d12_pause_refresh(const struct mp_d3d12_pause_refresh_input *in);

// Returns the presentation rate to declare (> 0) when VRR presentation
// should be engaged, or 0 when synchronized presentation must be used.
//
// auto requires the display to state an adaptive-sync range in its EDID
// (`vrr_source == MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC` with a usable numeric
// range). That statement is the only pre-present evidence that the panel can
// follow a declared rate; without it, sync interval 0 plus ALLOW_TEARING
// tears on a fixed-rate display until the confirmation window expires. The
// base block's range-limits descriptor does not count: it states the *mode*
// range, which fixed-refresh panels carry too, so a numeric floor alone is
// not evidence. A display that states its range only in a DisplayID 2.0
// Adaptive-Sync block (MP_EDID_VRR_SOURCE_DISPLAYID, unparsed) is refused as
// well - the refusal log directs those users to --d3d12-vrr=yes. yes skips
// the requirement, because some VRR-capable configurations forward no
// parseable EDID range; the confirmation window still protects auto-only
// correctness there by reverting at runtime.
//
// 0 also covers the case where the panel states a VRR range (`vrr_floor`) that
// no multiple of the video rate fits into: below the floor the panel is not in
// variable-refresh mode at all, above `display_rate` it cannot scan, and a
// narrow-range display (50-75 Hz, say) genuinely has content rates for which
// nothing lands in between. Guessing a rate outside the range would be worse
// than staying on the fixed grid.
//
// While engaged, the caller reports this rate as the display rate (via
// VOCTRL_GET_DISPLAY_FPS), so the display-sync scheduler places
// round(target / video_rate) vsync slots per video frame and the panel - if
// it follows the tearing presents - refreshes at exactly the target rate.
double mp_d3d12_vrr_target(const struct mp_d3d12_vrr_input *in);

// Does a measured display rate confirm that the panel follows the presented
// cadence? Accepts integer LFC multiples of the target: a panel whose VRR
// floor lies above the target repeats frames in hardware, which is still
// variable-refresh presentation (and still judder-free).
//
// `nominal_rate` is the panel's own (fixed-mode) refresh rate, or 0 if it is
// not known. An LFC multiple that coincides with it is *not* evidence: a
// display that ignores us entirely and keeps scanning at its nominal rate
// measures exactly the same, and tear-presenting into a fixed refresh grid
// at an exact divisor of it parks a stationary tear line on the screen. Only
// a measured rate that differs from the nominal one proves the panel changed
// its cadence because of us. The target itself is always below the nominal
// rate (see MP_D3D12_VRR_MAX_DISPLAY_RATIO), so the n = 1 case is never
// ambiguous as long as the measured rate is closer to it than to the nominal
// one, which the tolerance alone doesn't ensure for the highest targets.
bool mp_d3d12_vrr_confirmed(double measured_rate, double target_rate,
                            double nominal_rate);

// Does the display have a variable refresh rate? Answered by its refreshes alone, so
// that it does not matter how punctual the presents are.
//
// They come from vblank.h while managed VRR is active, and otherwise from DXGI
// (SyncRefreshCount, SyncQPCTime). DXGI can't be relied on for the former: its
// counters can stop while the display follows tearing presents.
//
// A display that ignores us refreshes at its nominal rate, no matter what happens
// on the CPU or GPU. Any other average rate over a whole window means that the presents
// control the refreshes. It doesn't have to be the declared rate. If the machine
// is too busy to fill every slot, the display follows that as well. Demanding the
// declared rate made auto mode give up on working displays under CPU load.
struct mp_d3d12_vrr_evidence {
    bool started;         // start_* are valid
    uint32_t start_count, last_count;
    int64_t start_qpc, last_qpc;
    int follows;          // consecutive windows with a variable rate
    int ignores;          // consecutive windows at the nominal rate
    double rate;          // average of the last window in Hz, 0 if none yet
};

enum mp_d3d12_vrr_verdict {
    VRR_VERDICT_NONE = 0, // not enough, or contradictory
    VRR_VERDICT_FOLLOWS,
    VRR_VERDICT_IGNORES,
};

// Feed one snapshot of the refresh clock. Returns whether it completed a window.
// `target_rate` can be 0 if nothing is declared.
bool mp_d3d12_vrr_evidence_update(struct mp_d3d12_vrr_evidence *ev,
                                  uint32_t refresh_count, int64_t qpc_time,
                                  int64_t perf_freq, double target_rate,
                                  double nominal_rate);

// The same for a window that was measured by something else.
void mp_d3d12_vrr_evidence_window(struct mp_d3d12_vrr_evidence *ev, double rate,
                                  double target_rate, double nominal_rate);

// Refresh rate from the time between vertical blanks, as seen by a thread that waits
// for them. If the machine is busy it may miss some, or notice them too late. So this
// is the median, which is right as long as most of them are.
#define MP_D3D12_VRR_MAX_INTERVALS 256
struct mp_d3d12_vrr_intervals {
    double samples[MP_D3D12_VRR_MAX_INTERVALS];
    int num;
    double elapsed;
};

// Add one interval in seconds. Returns the rate in Hz if this completes a window (of
// the same length as above), and starts the next one. Otherwise returns 0.
double mp_d3d12_vrr_intervals_add(struct mp_d3d12_vrr_intervals *iv, double interval);

// The counters start over, or have a gap. Keeps what was found out before.
void mp_d3d12_vrr_evidence_break(struct mp_d3d12_vrr_evidence *ev);

enum mp_d3d12_vrr_verdict
mp_d3d12_vrr_evidence_verdict(const struct mp_d3d12_vrr_evidence *ev);

// Dynamic Refresh Rate of Windows 11: Windows reports a low rate like 60 Hz to programs,
// but drives the display with its maximum rate and VRR. As soon as the swapchain is
// shown directly, instead of by the compositor, the display follows its presents, also
// with sync interval 1. Such a present does not wait for a refresh at the reported rate
// anymore, and if several are queued, not even for one at the maximum rate (measured: 216
// per second with 60 Hz reported and 144 Hz maximum). The frame statistics stop. So
// nothing but the player can keep the rate, and the display accepts any up to its maximum.
struct mp_d3d12_dynamic_input {
    double reported_hz;     // both 0 if Windows does not vary the refresh rate
    double max_hz;
    double fps_override;    // --display-fps-override, or 0
    int sync_interval;
    bool vrr_active;        // managed VRR paces the presents already
    bool display_synced;    // the core places frames on a grid of refreshes
};

// The rate that synchronized presents have to be paced at, or 0 if they must not be.
double mp_d3d12_dynamic_rate(const struct mp_d3d12_dynamic_input *in);

// mp_d3d12_vrr_evidence_window() for a dynamic refresh rate. The reported rate also means
// that the display does not follow: the compositor shows the frames then. Except if the
// target would be measured like that: while Windows raises its own rate (e.g. when the
// mouse is moved), programs only see every second refresh.
void mp_d3d12_vrr_evidence_dynamic(struct mp_d3d12_vrr_evidence *ev, double rate,
                                   double target_rate, double reported_hz,
                                   double max_hz);

// If auto confirmation fails, retain synchronized Present(1) but expose a
// lower logical fixed grid to the display-sync scheduler. The returned
// divisor is the largest whole physical-vblank divisor (up to the DXGI option
// range) whose resulting rate does not fall below the attempted VRR target.
// 1 means no reduced fixed grid is useful.
int mp_d3d12_vrr_fixed_divisor(double target_rate, double display_rate);

// Select the logical rate exposed after synchronized fixed-mode settling.
// Returns display_rate / divisor when a reduced whole-vblank divisor (> 1)
// fits, or 0 when no reduced whole-vblank grid fits (return to the native
// physical display grid with Present(1) and regular interpolation rather than
// pacing Present(1) at a non-divisor rate with pulldown judder).
double mp_d3d12_vrr_fixed_rate(double target_rate, double display_rate);

// After auto mode fails confirmation, that monitor's (rate, focus) signature
// stays blocked. A content-rate change is deliberately *not* a retry trigger:
// VFR, playlists and codec transitions may change it continuously, and a
// display that ignored one managed target must not be put back into tearing
// presentation every time that happens. A rate or focus change on the blocked
// monitor itself permits one fresh attempt (which re-blocks on failure), and so
// does time, see mp_d3d12_vrr_retry_due().
//
// Blocks are kept PER MONITOR (struct mp_d3d12_vrr_blocked_set), not in a
// single slot: with one slot, an A->B->A monitor oscillation overwrote the
// slot with B's failure and granted A a fresh bounded attempt on every
// visit. A blocked signature stays blocked until its next attempt is due, a rate
// or focus transition on that monitor, an explicit off/on cycle, or a runtime
// switch to `yes`.
// Visiting another monitor does not clear this monitor's block.
//
// Failures recorded while the monitor identity is unknown go to a dedicated
// slot: any later signature matching their rate and focus counts as blocked
// (the failure may have happened on this very monitor), which can over-block
// two same-rate monitors but never under-blocks. Known identities consult
// their own slot plus the unknown slot; unknown identities consult every
// slot.
#define MP_D3D12_VRR_MAX_MONITORS 16

struct mp_d3d12_vrr_blocked_monitor {
    bool blocked;
    double display_rate;   // nominal rate at the failed attempt
    bool focused;
    int failures;          // attempts in a row that failed with this signature
    int64_t retry_time;    // mp_time_ns() from which on it can be tried again
};

struct mp_d3d12_vrr_blocked_set {
    struct mp_d3d12_vrr_blocked_monitor monitors[MP_D3D12_VRR_MAX_MONITORS];
    struct mp_d3d12_vrr_blocked_monitor unknown; // failures with no identity
};

void mp_d3d12_vrr_blocked_clear(struct mp_d3d12_vrr_blocked_set *set);

// Record a failed auto attempt. monitor_id is the 1-based session index;
// 0 (or beyond the table) records into the unknown-identity slot. Returns the
// time in ns until the next attempt is due.
int64_t mp_d3d12_vrr_block(struct mp_d3d12_vrr_blocked_set *set,
                           unsigned monitor_id, double display_rate,
                           bool focused, int64_t now);

// Is the current (monitor, rate, focus) signature still blocked?
bool mp_d3d12_vrr_retry_blocked(const struct mp_d3d12_vrr_blocked_set *set,
                                unsigned monitor_id, double display_rate,
                                bool focused);

// Has enough time passed to try the blocked signature again? False if it is not
// blocked. If several entries block it, all of them have to be due.
bool mp_d3d12_vrr_retry_due(const struct mp_d3d12_vrr_blocked_set *set,
                            unsigned monitor_id, double display_rate,
                            bool focused, int64_t now);

// Permit another attempt with this signature. The failures are remembered, so that
// the time until the next one continues to grow.
void mp_d3d12_vrr_blocked_reopen(struct mp_d3d12_vrr_blocked_set *set,
                                 unsigned monitor_id, double display_rate,
                                 bool focused);

// Invalid rates must not erase an existing block.
bool mp_d3d12_vrr_retry_clear_allowed(double display_rate);

// A rate or focus change on a blocked monitor is the fresh-attempt permit:
// clear that monitor's entry so returning to the old signature does not
// re-block without an intervening attempt (this preserves the pre-set
// behavior where any display-mode or focus transition permitted one fresh
// attempt). Other monitors' entries are untouched - visiting monitor B must
// not clear monitor A's block (the A->B->A oscillation fix). monitor_id 0 or
// out of range means the unknown-identity slot. An entry that was reopened for the
// current signature is kept. Call only for a finite, positive current rate when
// retry_blocked() answered false for that signature.
void mp_d3d12_vrr_blocked_transition(struct mp_d3d12_vrr_blocked_set *set,
                                     unsigned monitor_id, double display_rate,
                                     bool focused);

// Forget the failures of a monitor, e.g. because it follows now.
void mp_d3d12_vrr_blocked_clear_monitor(struct mp_d3d12_vrr_blocked_set *set,
                                        unsigned monitor_id);

// Did the display the window is on change since engagement? The physical
// rate moving >= 0.5 Hz invalidates the engage-time multiple, and a different
// monitor identity invalidates everything: the new panel was never verified,
// so engagement must not carry over between same-rate monitors. Unknown
// identities (0) count as a change whenever exactly one side knows its
// identity (fail-closed); 0 vs 0 is not a change.
bool mp_d3d12_vrr_display_changed(double engage_rate, double real_rate,
                                  unsigned engage_monitor,
                                  unsigned current_monitor);

// Returns the QPC timestamp the current present belongs to, advancing the
// declared grid past it. The caller waits until the returned time before
// presenting. The grid is anchored at the first present after engage or
// retarget.
//
// A caller that arrives late presents immediately (the panel cannot use the
// missed slot, and holding the frame back would only add latency), and the
// grid resumes on its *original phase*: the skipped slots are dropped, the
// origin is not moved. Moving the origin - which is what a restart does - is
// only correct for a real break in playback. Doing it on every render
// overrun made every overrun permanent: the whole declared timeline shifted
// later, the video fell behind the audio one slot at a time, and the core
// paid for it with a frame drop, over and over, until playback collapsed.
// Only a gap of MP_D3D12_VRR_PACER_RESTART_SLOTS re-anchors, and that sets
// `jumped`, which the caller must surface as a timing discontinuity so the
// display-sync core discards its sample history instead of diffing across
// the gap.
//
// Dropping the missed slots (rather than bursting one present per elapsed
// slot) is what keeps the panel's cadence intact: a burst collapses several
// declared slots into a single panel refresh.
//
// `pacer->index` is left holding the grid index of the slot this present
// consumed, so the caller can report the number of slots that went unfilled
// exactly instead of rounding a wall-clock difference.
//
// This pacing is what makes the declared rate real. A sync-interval-0
// present never blocks, so without it the render loop free-runs, the panel
// stays at its maximum refresh rate, and every "hold for N vsyncs"
// correction from the display-sync scheduler collapses into a few
// milliseconds of repeated presents.
// `restart_qpc` is the gap (in QPC ticks, past the slot the present belongs
// to) that counts as a break in playback rather than a render overrun; see
// MP_D3D12_VRR_PACER_RESTART_NS. Callers derive it with
// mp_d3d12_vrr_pacer_restart_qpc().
// `min_gap_qpc` is the shortest distance to the previous present, or 0. See
// mp_d3d12_vrr_pacer_min_gap().
int64_t mp_d3d12_vrr_pacer_slot(struct mp_d3d12_vrr_pacer *pacer,
                                int64_t now_qpc, double slot_qpc,
                                int64_t restart_qpc, int64_t min_gap_qpc);

// Shortest distance between two presents on a variable refresh rate display.
//
// Returning to the grid right after a late present makes the next interval
// shorter by as much as the last one was longer: half a slot late at 120 Hz means
// 80 Hz, and then 240 Hz (or whatever the panel can do). This is visible as
// brightness flicker. So the rest is spread over the next presents, which are a
// fraction of a slot late, but keep their slots. It also never presents into the
// scanout of the previous frame.
int64_t mp_d3d12_vrr_pacer_min_gap(double slot_qpc, double scan_qpc);

// Leave out `slots` slots before the next present.
void mp_d3d12_vrr_pacer_skip(struct mp_d3d12_vrr_pacer *pacer, int slots,
                             double slot_qpc);

// How far the GPU may fall behind the presents before the next one waits for it.
//
// Until the swapchain is full, presents are accepted no matter whether the GPU
// keeps up, so an overloaded GPU ends up several frames behind (more than 100 ms
// at swapchain-depth=6) without the player noticing: it sees all presents on
// their slots. Waiting turns the backlog into late presents, which are accounted
// for as they happen. The limit is just above the 20 ms of A/V difference that
// the player tolerates anyway. That leaves enough room to catch up after a short
// spike without losing a frame.
#define MP_D3D12_VRR_MAX_BACKLOG_NS INT64_C(25000000) // 25 ms

// Whether a present may use ALLOW_TEARING, i.e. flip the moment it is made.
//
// Pacing only controls when a present is *made*. DXGI flips it when its
// rendering is finished, too, so with a GPU that is behind, the flips follow the
// GPU instead of the declared grid. They then land wherever the panel happens to
// be: in the scanout of the previous frame if the GPU is catching up, or in one
// of the refreshes the panel does by itself when a frame takes longer than its
// VRR floor. With tearing allowed, both show as a torn picture.
//
// So only a present that is certain to hit an idle panel may tear: its frame is
// finished, it is exactly one slot after the previous one, and the previous one
// has been scanned out. Everything else has to be presented with sync interval 1,
// which flips just as early on an idle panel, but waits for the scanout to end on
// a busy one: a late frame is shown late, but whole.
struct mp_d3d12_vrr_scanout {
    bool valid;
    int64_t last_index;  // grid index of the previous present
    int64_t busy_until;  // upper bound for the end of its scanout (QPC)
    int unfinished;      // presents since then which were still being rendered
};

struct mp_d3d12_vrr_present {
    int64_t now_qpc;     // when the present is made
    int64_t slot_qpc;    // the slot it was paced to
    int64_t index;       // the grid index of that slot
    bool finished;       // the GPU is done with this frame (and all before it)
    double slot_dur;     // length of a declared slot, in QPC ticks
    double scan_dur;     // shortest refresh interval of the panel
};

// Maximum in-flight presents tracked by `mp_d3d12_vrr_scanout.unfinished`
// (matches DXGI_MAX_SWAP_CHAIN_BUFFERS). Bounds `busy_until` recovery after a
// sustained GPU overload so a long streak of unfinished presents cannot keep
// tearing disabled for seconds after the GPU catches up.
#define MP_D3D12_VRR_MAX_UNFINISHED 16

// Must be called for every present made on the declared grid.
bool mp_d3d12_vrr_may_tear(struct mp_d3d12_vrr_scanout *st,
                           const struct mp_d3d12_vrr_present *pr);

// How far past its slot a present still counts as being on it, as a fraction of
// the slot. The pacer hits a slot within microseconds unless it was late.
#define MP_D3D12_VRR_ON_TIME_RATIO 0.02

// The restart gap for a declared grid of `slot_qpc` ticks on a QPC running at
// `perf_freq` ticks per second: the wall-clock horizon, but never fewer than
// MP_D3D12_VRR_PACER_RESTART_MIN_SLOTS slots.
int64_t mp_d3d12_vrr_pacer_restart_qpc(double slot_qpc, int64_t perf_freq);

#endif
