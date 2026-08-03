/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <limits.h>

#include "dxgi_present_sync.h"

// Samples of a stable presentation sequence needed before arming the delay
// detector. At 60 Hz this is ~130 ms; at 240 Hz ~33 ms.
#define ARM_SAMPLES 8

static uint64_t counter_delta(uint32_t new_count, uint32_t old_count)
{
    if (new_count >= old_count)
        return (uint64_t) new_count - old_count;

    // Counters are UINT and can legitimately wrap. A wrapped delta is small;
    // a huge delta means the DXGI timeline was reset (mode change etc.).
    uint64_t delta = (uint64_t) new_count + (UINT64_C(1) << 32) - old_count;
    return delta <= (UINT64_C(1) << 31) ? delta : UINT64_MAX;
}

void mp_dxgi_present_sync_init(struct mp_dxgi_present_sync *ps,
                               int sync_interval)
{
    *ps = (struct mp_dxgi_present_sync) { .sync_interval = sync_interval };
}

void mp_dxgi_present_sync_reset(struct mp_dxgi_present_sync *ps)
{
    mp_dxgi_present_sync_init(ps, ps->sync_interval);
}

int mp_dxgi_present_sync_update(struct mp_dxgi_present_sync *ps,
                                uint32_t submit_count,
                                uint32_t present_count,
                                uint32_t present_refresh_count)
{
    // The caller only presents on every physical vsync at interval 1; any
    // other interval intentionally skips vsyncs.
    if (ps->sync_interval != 1)
        return 0;

    if (!ps->have_prev) {
        ps->prev_submit_count = submit_count;
        ps->prev_present_count = present_count;
        ps->prev_present_refresh_count = present_refresh_count;
        ps->have_prev = true;
        return 0;
    }

    uint64_t submits = counter_delta(submit_count, ps->prev_submit_count);
    uint64_t displays = counter_delta(present_count, ps->prev_present_count);
    uint64_t refresh = counter_delta(present_refresh_count,
                                     ps->prev_present_refresh_count);
    if (submits == UINT64_MAX || displays == UINT64_MAX ||
        refresh == UINT64_MAX)
    {
        mp_dxgi_present_sync_reset(ps);
        return -1;
    }

    ps->prev_submit_count = submit_count;
    ps->prev_present_count = present_count;
    ps->prev_present_refresh_count = present_refresh_count;

    // Vblanks that elapsed between actually displayed images, minus the
    // expected per-image spacing. Positive values are only meaningful if we
    // also saw the queue grow (submits > displays); otherwise they can be
    // intentional frame drops or catch-up after a stall.
    uint64_t expected = displays * (uint64_t) ps->sync_interval;
    uint64_t gap = refresh > expected ? refresh - expected : 0;

    if (!ps->armed) {
        if (displays && displays >= submits && gap == 0) {
            if (++ps->healthy_samples >= ARM_SAMPLES)
                ps->armed = true;
        } else {
            ps->healthy_samples = 0;
        }
        ps->delay_pending = false;
        return 0;
    }

    if (submits > displays)
        ps->delay_pending = true;

    if (ps->delay_pending && gap > 0) {
        if (submits <= displays)
            ps->delay_pending = false;
        return gap > INT_MAX ? INT_MAX : (int) gap;
    }

    if (ps->delay_pending && displays >= submits && gap == 0) {
        // Queue recovered without any confirmed display gap (startup burst,
        // a dropped Present, or catch-up), so no vsync was actually skipped.
        ps->delay_pending = false;
    }

    return 0;
}

bool mp_dxgi_present_sync_armed(const struct mp_dxgi_present_sync *ps)
{
    return ps->armed;
}
