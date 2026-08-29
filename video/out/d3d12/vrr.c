/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * Pure decision logic for variable-refresh-rate presentation on the D3D12
 * path. See vrr.h for the contract; the state machine around it (engage /
 * confirm / revert, logging, present-mode switching) lives in context.c.
 */

#include <math.h>

#include "common/common.h"

#include "vrr.h"

// Number of times each video frame is presented, i.e. how many declared slots
// it occupies. The multiple is the smallest one that satisfies every floor -
// so the panel does as little redundant scanning as the constraints allow:
//
//  - MP_D3D12_VRR_FLOOR_RATIO x the refresh rate, to clear the panel's own
//    (unreported) VRR floor. Below it the panel runs driver LFC and refreshes
//    several times per declared slot, so the declared grid stops being the
//    refresh grid - which is the whole point of declaring one. Plain doubling
//    does not achieve this: 24 fps doubled is 48 Hz, sitting exactly *on* the
//    typical 48 Hz floor, the worst place to be (LFC hysteresis, and the
//    low-rate region where VRR brightness flicker is most visible).
//  - MP_D3D12_VRR_MIN_MULTIPLE, the driver-LFC-style doubling floor.
//  - --d3d12-vrr-min-rate, when the user asked for more than either.
//
// and is then capped below the refresh rate, because the panel cannot scan
// faster and the leftover frames would tear mid-scanout.
static int vrr_multiple(const struct mp_d3d12_vrr_input *in)
{
    int m = (int) ceil(MP_D3D12_VRR_FLOOR_RATIO * in->display_rate /
                       in->video_rate);
    m = MPMAX(m, MP_D3D12_VRR_MIN_MULTIPLE);
    if (in->min_rate > in->video_rate)
        m = MPMAX(m, (int) ceil(in->min_rate / in->video_rate));
    // The cap wins over every floor: a rate the panel cannot reach is not a
    // usable target, so a demand that does not fit is met as closely as it
    // can be rather than refused.
    while (m > 1 &&
           m * in->video_rate >
               MP_D3D12_VRR_MAX_DISPLAY_RATIO * in->display_rate)
        m--;
    return m;
}

double mp_d3d12_vrr_target(const struct mp_d3d12_vrr_input *in)
{
    if (in->mode == VRR_MODE_NO || !in->capable || in->frame_gen)
        return 0;
    if (in->focus_only && !in->focused)
        return 0;
    if (in->video_rate <= 0 || in->display_rate <= 0)
        return 0;

    // Managed VRR is a display-sync mechanism: the declared rate only becomes
    // real because the scheduler places m whole vsync slots per video frame on
    // it. With --video-sync=audio nothing consumes it - the pacer degenerates
    // to a no-op because presents already arrive m slots apart, the core
    // ignores the reported slot timing entirely, and the declared rate is left
    // standing as a display-rate report that is m times the truth.
    if (!in->display_synced)
        return 0;

    // --display-fps-override replaces the reported rate inside the core
    // (vo.c: update_display_fps()), so the declared rate would never reach
    // the display-sync scheduler: it would place its vsync slots on the
    // overridden grid while the pacer presents on the declared one, and the
    // video would run at declared/override of its real speed. A forced
    // display rate and a managed declared rate are mutually exclusive.
    if (in->fps_override)
        return 0;

    // VRR can only lower the refresh rate below the panel maximum. Content at
    // (or above) the refresh rate gains nothing: it would present frames the
    // panel cannot show, dropping them mid-scanout with tearing.
    if (in->video_rate >=
        MP_D3D12_VRR_MAX_DISPLAY_RATIO * in->display_rate)
        return 0;

    // auto declines when the fixed grid is already uniform: a video rate
    // (nearly) dividing the refresh rate gives a perfect N-vsync cadence with
    // display-resample, and the desktop keeps its maximum refresh rate. An
    // explicit --d3d12-vrr-min-rate demand overrides this heuristic: the
    // user asked for a higher presentation rate than the video rate.
    if (in->mode == VRR_MODE_AUTO && in->min_rate <= 0) {
        double ratio = in->display_rate / in->video_rate;
        double nearest = round(ratio);
        if (nearest >= 1 &&
            fabs(ratio - nearest) / nearest <= MP_D3D12_VRR_INTEGER_TOLERANCE)
            return 0;
    }

    int m = vrr_multiple(in);
    return m * in->video_rate;
}

bool mp_d3d12_vrr_confirmed(double measured_rate, double target_rate,
                            double nominal_rate)
{
    if (measured_rate <= 0 || target_rate <= 0)
        return false;
    // A measured rate that still sits on the panel's fixed-mode rate is what
    // a display that ignores us looks like. Only n == 1 escapes this: the
    // target is always strictly below the nominal rate, so measuring the
    // target itself cannot be the untouched panel.
    bool at_nominal = nominal_rate > 0 &&
        fabs(measured_rate - nominal_rate) <=
            MP_D3D12_VRR_CONFIRM_TOLERANCE * nominal_rate;
    for (int n = 1; n <= MP_D3D12_VRR_CONFIRM_MULTIPLES; n++) {
        if (fabs(measured_rate - n * target_rate) >
            MP_D3D12_VRR_CONFIRM_TOLERANCE * n * target_rate)
            continue;
        return n == 1 || !at_nominal;
    }
    return false;
}

bool mp_d3d12_vrr_sync_update(struct mp_d3d12_vrr_sync_state *st, int sample)
{
    if (sample > 0) {
        st->unsynced = 0;
        st->synced = true;
    } else if (sample == 0) {
        if (++st->unsynced >= MP_D3D12_VRR_UNSYNCED_FRAMES)
            st->synced = false;
    }
    return st->synced;
}

int64_t mp_d3d12_vrr_pacer_restart_qpc(double slot_qpc, int64_t perf_freq)
{
    double wall = (double) MP_D3D12_VRR_PACER_RESTART_NS * 1e-9 *
                  (double) perf_freq;
    double slots = MP_D3D12_VRR_PACER_RESTART_MIN_SLOTS * MPMAX(slot_qpc, 0.0);
    return (int64_t) MPMAX(wall, slots);
}

int64_t mp_d3d12_vrr_pacer_slot(struct mp_d3d12_vrr_pacer *pacer,
                                int64_t now_qpc, double slot_qpc,
                                int64_t restart_qpc)
{
    if (slot_qpc <= 0)
        return now_qpc;
    if (!pacer->valid || now_qpc - pacer->next >= restart_qpc) {
        // Anchor (engage/retarget), or a gap long enough that the panel has
        // certainly left the presented cadence. The declared timeline changes
        // here, so the caller must surface a timing discontinuity.
        pacer->valid = true;
        pacer->jumped = true;
        pacer->base = now_qpc;
        pacer->count = 0;
        pacer->next = now_qpc;
    }

    int64_t slot_time = pacer->next;
    if (now_qpc > slot_time) {
        // Late, but not a break in playback: present now (the missed slot is
        // gone and delaying further only adds latency) and resume on the
        // grid's original phase. Skipping the elapsed slots - instead of
        // moving the origin, or bursting one present per elapsed slot - is
        // what lets a transient overrun stay transient.
        int64_t idx = (int64_t) ((now_qpc - pacer->base) / slot_qpc) + 1;
        // The grid must advance on every call, whatever the rounding.
        pacer->count = MPMAX(idx, pacer->count + 1);
        slot_time = now_qpc;
    } else {
        pacer->count += 1;
    }
    // `count` is now the number of slots the grid has handed out, so the one
    // this present consumed is the last of them. Exact in both branches, and
    // unlike the present's timestamp it is unaffected by how late the caller
    // was inside its slot.
    pacer->index = pacer->count - 1;
    // Recompute from the origin instead of accumulating slot durations, so
    // the long-term rate is exactly the declared target with no per-slot
    // rounding drift.
    pacer->next = pacer->base +
        (int64_t) ((double) pacer->count * slot_qpc + 0.5);
    return slot_time;
}
