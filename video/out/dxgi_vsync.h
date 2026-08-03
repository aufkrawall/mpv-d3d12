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
//    since DXGI counter aliasing produces exactly those artifacts.
struct mp_dxgi_vsync {
    // System-reported refresh interval in QPC units; 0 if unknown. Only used
    // for the seed sanity check against aliased rates.
    int64_t nominal_duration_qpc;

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

void mp_dxgi_vsync_init(struct mp_dxgi_vsync *v, int64_t nominal_duration_qpc);

// Drop all history, keeping only the nominal duration.
void mp_dxgi_vsync_reset(struct mp_dxgi_vsync *v);

// Update only the nominal duration (e.g. after a display mode change).
void mp_dxgi_vsync_set_nominal(struct mp_dxgi_vsync *v,
                               int64_t nominal_duration_qpc);

// Feed one coherent (SyncRefreshCount, SyncQPCTime.QuadPart) snapshot.
// Returns:
//   2  a new estimate was seeded or the old one was discarded for re-seeding
//   1  the running estimate was updated (EMA)
//   0  no change (baseline, no new vsync, stale pair, or rejected sample)
//  -1  the timeline went backwards; the caller should reset its vsync state
int mp_dxgi_vsync_update(struct mp_dxgi_vsync *v, uint32_t refresh_count,
                         int64_t qpc_time);

#endif
