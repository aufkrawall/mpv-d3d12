/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <math.h>

#include "dxgi_vsync.h"

void mp_dxgi_vsync_init(struct mp_dxgi_vsync *v, int64_t nominal_duration_qpc)
{
    *v = (struct mp_dxgi_vsync) {
        .nominal_duration_qpc = nominal_duration_qpc,
    };
}

void mp_dxgi_vsync_reset(struct mp_dxgi_vsync *v)
{
    int64_t nominal = v->nominal_duration_qpc;
    bool variable = v->variable_refresh;
    mp_dxgi_vsync_init(v, nominal);
    v->variable_refresh = variable;
}

void mp_dxgi_vsync_set_nominal(struct mp_dxgi_vsync *v,
                               int64_t nominal_duration_qpc)
{
    v->nominal_duration_qpc = nominal_duration_qpc;
}

void mp_dxgi_vsync_set_variable(struct mp_dxgi_vsync *v, bool variable)
{
    v->variable_refresh = variable;
}

// A seed sitting exactly on an integer multiple/fraction of the nominal rate
// is almost certainly counter aliasing (2x, 3x, 1/2, ...); real refresh
// rates differ from each other by small fractions, never by whole factors.
//
// Under variable refresh that reasoning inverts: the panel is *asked* to run
// at a fraction of its nominal rate, and driver LFC puts it back on an
// integer multiple of that. Rejecting those seeds would stall the estimator
// exactly where the caller needs it to verify that the panel followed.
static bool aliased_seed(struct mp_dxgi_vsync *v, int64_t seed)
{
    if (v->variable_refresh || !v->nominal_duration_qpc || seed <= 0)
        return false;
    double ratio = (double) seed / (double) v->nominal_duration_qpc;
    for (int n = 2; n <= 4; n++) {
        if (fabs(ratio - n) <= 0.05 || fabs(ratio - 1.0 / n) <= 0.05)
            return true;
    }
    return false;
}

int mp_dxgi_vsync_update(struct mp_dxgi_vsync *v, uint32_t refresh_count,
                         int64_t qpc_time)
{
    if (!v->have_prev) {
        v->have_prev = true;
        v->prev_refresh_count = refresh_count;
        v->prev_qpc_time = qpc_time;
        if (!v->seeding) {
            v->seeding = true;
            v->seed_refresh_count = refresh_count;
            v->seed_qpc_time = qpc_time;
        }
        return 0;
    }

    if (refresh_count < v->prev_refresh_count || qpc_time < v->prev_qpc_time)
        return -1; // counters or QPC went backwards (mode change, reset)

    int64_t refreshes = (int64_t) refresh_count - v->prev_refresh_count;
    int64_t elapsed = qpc_time - v->prev_qpc_time;
    v->prev_refresh_count = refresh_count;
    v->prev_qpc_time = qpc_time;

    // No new vsync since the last call, or one of the pair was stale: not a
    // sample, but also not a timeline error. Skipping keeps the estimate
    // intact and lets the next, longer delta average the staleness out.
    if (refreshes <= 0 || elapsed <= 0)
        return 0;

    if (!v->duration_qpc) {
        // Grow the seeding window until it spans enough refreshes.
        if (!v->seeding) {
            v->seeding = true;
            v->seed_refresh_count = refresh_count;
            v->seed_qpc_time = qpc_time;
        }
        int64_t span = (int64_t) refresh_count - v->seed_refresh_count;
        int64_t span_elapsed = qpc_time - v->seed_qpc_time;
        if (span < MP_DXGI_VSYNC_SEED_REFRESHES || span_elapsed <= 0)
            return 0;
        int64_t seed = span_elapsed / span;
        if (seed <= 0)
            return 0;
        if (aliased_seed(v, seed)) {
            if (v->aliased_seeds < MP_DXGI_VSYNC_MAX_ALIASED_SEEDS) {
                v->aliased_seeds++;
                v->seeding = false; // re-measure from the next snapshot
                return 0;
            }
        }
        v->duration_qpc = seed;
        v->seeding = false;
        v->consecutive_rejects = 0;
        v->aliased_seeds = 0;
        return 2;
    }

    int64_t sample = elapsed / refreshes;
    if (sample <= 0)
        return 0;
    int64_t lower = v->duration_qpc * (100 - MP_DXGI_VSYNC_BAND_PCT) / 100;
    int64_t upper = v->duration_qpc * (100 + MP_DXGI_VSYNC_BAND_PCT) / 100;
    if (sample >= lower && sample <= upper) {
        v->duration_qpc = (v->duration_qpc * 7 + sample) / 8;
        v->consecutive_rejects = 0;
        return 1;
    }

    // The estimate no longer matches reality (rate change, or a previously
    // locked-in wrong value). Discard it and re-measure.
    if (++v->consecutive_rejects >= MP_DXGI_VSYNC_RELOCK_SAMPLES) {
        v->duration_qpc = 0;
        v->seeding = false;
        v->consecutive_rejects = 0;
        v->aliased_seeds = 0;
        return 2;
    }
    return 0;
}
