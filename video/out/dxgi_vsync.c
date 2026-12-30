/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <limits.h>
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

void mp_dxgi_deadline_reset(struct mp_dxgi_deadline *d)
{
    *d = (struct mp_dxgi_deadline) {0};
}

bool mp_dxgi_deadline_lost(struct mp_dxgi_deadline *d, bool discontinuity,
                           bool disjoint)
{
    bool report = discontinuity || (disjoint && d->valid);
    if (report)
        mp_dxgi_deadline_reset(d);
    return report;
}

void mp_dxgi_deadline_skip(struct mp_dxgi_deadline *d, int64_t slots,
                           int64_t duration_qpc)
{
    if (d->valid && slots > 0)
        d->display_qpc += slots * duration_qpc;
}

void mp_dxgi_deadline_delay(struct mp_dxgi_deadline *d, int64_t slots)
{
    if (d->valid && slots > 0)
        d->delay += slots;
}

static int64_t round_div(int64_t value, int64_t divisor)
{
    int64_t quotient = value / divisor;
    int64_t remainder = value % divisor;
    int64_t half = divisor / 2 + divisor % 2;
    if (remainder >= half)
        quotient++;
    if (remainder <= -half)
        quotient--;
    return quotient;
}

static int64_t advance_to_submit(int64_t display_qpc, int64_t submit_qpc,
                                 int64_t duration_qpc)
{
    if (display_qpc >= submit_qpc)
        return display_qpc;

    int64_t late = submit_qpc - display_qpc;
    int64_t advance = (late + duration_qpc - 1) / duration_qpc;
    return display_qpc + advance * duration_qpc;
}

int64_t mp_dxgi_deadline_update(struct mp_dxgi_deadline *d,
                                uint64_t submit_serial,
                                int64_t candidate_qpc,
                                int64_t submit_qpc,
                                int64_t duration_qpc,
                                int fallback_depth,
                                int *skipped)
{
    if (skipped)
        *skipped = 0;
    if (!submit_serial || submit_qpc <= 0 || duration_qpc <= 0)
        return 0;

    if (fallback_depth < 1)
        fallback_depth = 1;

    if (!d->valid || submit_serial <= d->submit_serial) {
        int64_t display_qpc = candidate_qpc > 0
            ? candidate_qpc
            : submit_qpc + (int64_t) fallback_depth * duration_qpc;
        display_qpc = advance_to_submit(display_qpc, submit_qpc,
                                        duration_qpc);
        *d = (struct mp_dxgi_deadline) {
            .valid = true,
            .submit_serial = submit_serial,
            .display_qpc = display_qpc,
        };
        return display_qpc;
    }

    uint64_t submit_gap = submit_serial - d->submit_serial;
    if (submit_gap > INT64_MAX / duration_qpc) {
        mp_dxgi_deadline_reset(d);
        return mp_dxgi_deadline_update(d, submit_serial, candidate_qpc,
                                       submit_qpc, duration_qpc,
                                       fallback_depth, skipped);
    }

    int64_t grid_advance = (int64_t) submit_gap * duration_qpc;
    if (d->display_qpc > INT64_MAX - grid_advance) {
        mp_dxgi_deadline_reset(d);
        return mp_dxgi_deadline_update(d, submit_serial, candidate_qpc,
                                       submit_qpc, duration_qpc,
                                       fallback_depth, skipped);
    }
    int64_t expected = d->display_qpc + grid_advance;
    int64_t display_qpc = expected;
    if (candidate_qpc > 0) {
        // Keep the candidate's refresh phase but select the occurrence nearest
        // the locally monotonic slot. This remains stable even when DXGI keeps
        // returning the exact same, arbitrarily old SyncQPCTime.
        int64_t slots = round_div(expected - candidate_qpc, duration_qpc);
        display_qpc = candidate_qpc + slots * duration_qpc;
    }

    if (display_qpc <= d->display_qpc) {
        int64_t behind = d->display_qpc - display_qpc;
        int64_t advance = behind / duration_qpc + 1;
        display_qpc += advance * duration_qpc;
    }
    display_qpc = advance_to_submit(display_qpc, submit_qpc, duration_qpc);

    // A present that did not have to wait for the queue is at most `depth` slots
    // ahead of the display. If this is not enough for the delay, then a part of it
    // was noticed before.
    int64_t max_qpc = submit_qpc + (int64_t) (fallback_depth + 1) * duration_qpc;
    for (; d->delay > 0 && display_qpc + duration_qpc <= max_qpc; d->delay--)
        display_qpc += duration_qpc;
    d->delay = 0;

    int64_t elapsed = display_qpc - d->display_qpc;
    int64_t elapsed_slots = (elapsed + duration_qpc / 2) / duration_qpc;
    if (skipped && elapsed_slots > (int64_t) submit_gap) {
        int64_t value = elapsed_slots - (int64_t) submit_gap;
        *skipped = value > INT_MAX ? INT_MAX : (int) value;
    }

    d->submit_serial = submit_serial;
    d->display_qpc = display_qpc;
    return display_qpc;
}
