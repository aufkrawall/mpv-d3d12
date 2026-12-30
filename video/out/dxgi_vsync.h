/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef MP_DXGI_VSYNC_H
#define MP_DXGI_VSYNC_H

#include <stdbool.h>
#include <stdint.h>

// Tuning constants (exposed for unit tests):
#define MP_DXGI_VSYNC_BAND_PCT 10          // EMA acceptance band, percent
#define MP_DXGI_VSYNC_RELOCK_SAMPLES 12    // out-of-band samples until relock
#define MP_DXGI_VSYNC_SEED_REFRESHES 4     // refreshes in a seeding window
#define MP_DXGI_VSYNC_MAX_ALIASED_SEEDS 3  // alias rejections before trust

// Robust physical-refresh-rate estimator for DXGI flip-model swapchains.
//
// DXGI_FRAME_STATISTICS (SyncRefreshCount, SyncQPCTime) is the practical
// vsync clock on Windows, but the pair is documented (Chromium/ANGLE, sokol)
// to occasionally be stale or incoherent around mode changes, HDR switches,
// suspend/resume and at very high refresh rates. A single bad sample must
// never be able to lock the display-sync clock to a wrong rate (which makes
// video play at the wrong speed when interpolation is active).
//
// Design:
//  - A new estimate is only seeded from a multi-refresh window, which
//    averages out single-sample incoherence.
//  - Steady-state samples are folded into an EMA only when they stay within
//    +/-VSYNC_BAND_PCT of the running estimate; outliers are counted, not
//    applied.
//  - After enough consecutive out-of-band samples the estimate is discarded
//    and re-measured, so a genuine rate change (HDR/mode switch) or a
//    previously locked-in wrong value always recovers.
//  - Seeds landing on a suspicious integer multiple/fraction of the
//    system-reported nominal rate (2x, 1/2, ...) are rejected a few times,
//    since DXGI counter aliasing produces exactly those artifacts. That
//    check assumes a fixed refresh grid and is disabled under variable
//    refresh, where a whole-factor relation to the nominal rate is the
//    normal case rather than an aliasing artifact (the panel following a
//    declared 48 Hz grid on a 144 Hz panel measures exactly 1/3 nominal, and
//    driver LFC lands on the other multiples).
struct mp_dxgi_vsync {
    // System-reported refresh interval in QPC units; 0 if unknown. Only used
    // for the seed sanity check against aliased rates. This must stay the
    // *physical* refresh interval even when the caller declares a different
    // rate to the rest of the player (managed VRR).
    int64_t nominal_duration_qpc;
    // The display is in variable-refresh mode: skip the aliased-seed check.
    bool variable_refresh;

    int64_t duration_qpc;       // current estimate; 0 = unseeded
    bool have_prev;             // previous snapshot available
    uint32_t prev_refresh_count;
    int64_t prev_qpc_time;

    // Seeding window: first snapshot of the current window.
    bool seeding;
    uint32_t seed_refresh_count;
    int64_t seed_qpc_time;

    int consecutive_rejects;
    int aliased_seeds;
};

// Stable projection of the last queued present onto a fixed-refresh grid.
//
// DXGI_FRAME_STATISTICS may keep returning an old SyncQPCTime while
// GetLastPresentCount continues to advance. Re-anchoring every present to
// that old timestamp independently can then alternate between two slots and
// report 2x/0x refresh intervals. Keep a local present serial and project the
// DXGI candidate's phase onto the slot nearest the previous deadline instead.
// A missing candidate continues the same grid; the submission time only
// advances it when the render loop really missed one or more slots.
struct mp_dxgi_deadline {
    bool valid;
    uint64_t submit_serial;
    int64_t display_qpc;
    int64_t delay; // see mp_dxgi_deadline_delay()
};

void mp_dxgi_vsync_init(struct mp_dxgi_vsync *v, int64_t nominal_duration_qpc);

// Drop all history, keeping only the nominal duration.
void mp_dxgi_vsync_reset(struct mp_dxgi_vsync *v);

// Update only the nominal duration (e.g. after a display mode change).
void mp_dxgi_vsync_set_nominal(struct mp_dxgi_vsync *v,
                               int64_t nominal_duration_qpc);

// Tell the estimator whether the display currently refreshes at a variable
// rate. Both this and the nominal duration survive mp_dxgi_vsync_reset().
void mp_dxgi_vsync_set_variable(struct mp_dxgi_vsync *v, bool variable);

// Feed one coherent (SyncRefreshCount, SyncQPCTime.QuadPart) snapshot.
// Returns:
//   2  a new estimate was seeded or the old one was discarded for re-seeding
//   1  the running estimate was updated (EMA)
//   0  no change (baseline, no new vsync, stale pair, or rejected sample)
//  -1  the timeline went backwards; the caller should reset its vsync state
int mp_dxgi_vsync_update(struct mp_dxgi_vsync *v, uint32_t refresh_count,
                         int64_t qpc_time);

void mp_dxgi_deadline_reset(struct mp_dxgi_deadline *d);

// Call instead of mp_dxgi_deadline_update() if DXGI provides nothing to work with.
// `discontinuity` is set if the presents before this one are on another timeline,
// `disjoint` if DXGI said that about its statistics. Returns whether to report a
// discontinuity. This is the case only once: after that the caller has to do
// without deadlines, and the time of the present is good enough. The first
// deadline after that is a new one (`valid` was false before).
bool mp_dxgi_deadline_lost(struct mp_dxgi_deadline *d, bool discontinuity,
                           bool disjoint);

// Leave out `slots` slots of the grid on purpose, before the next present.
void mp_dxgi_deadline_skip(struct mp_dxgi_deadline *d, int64_t slots,
                           int64_t duration_qpc);

// The display missed `slots` refreshes while the queue was not empty, so whatever
// is queued now, and all that follows, becomes visible that much later. This does
// not show in the submission times until the queue has run dry. The next update
// reports them as skipped, unless the deadline already was that late.
void mp_dxgi_deadline_delay(struct mp_dxgi_deadline *d, int64_t slots);

// Return the projected QPC display deadline, or 0 when the inputs cannot form
// a valid fixed-refresh grid. `candidate_qpc` may be 0 (missing) or stale.
// `submit_serial` is a caller-owned counter incremented once per Present().
// `skipped` receives whole grid slots that elapsed without a submitted frame.
int64_t mp_dxgi_deadline_update(struct mp_dxgi_deadline *d,
                                uint64_t submit_serial,
                                int64_t candidate_qpc,
                                int64_t submit_qpc,
                                int64_t duration_qpc,
                                int fallback_depth,
                                int *skipped);

#endif
