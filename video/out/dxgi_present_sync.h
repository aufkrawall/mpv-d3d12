/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef MP_DXGI_PRESENT_SYNC_H
#define MP_DXGI_PRESENT_SYNC_H

#include <stdbool.h>
#include <stdint.h>

// Confirmed presentation-delay detector for DXGI flip-model swapchains.
//
// DXGI_FRAME_STATISTICS only reports the last presented image, so a delayed
// present cannot be told apart from an intentionally skipped frame from a
// single sample. This detector waits for a queue-growth phase (more Present
// calls than presented images) and only reports a skipped vsync once a later
// sample confirms a vblank gap between two actually displayed images. A
// startup/seek grace period keeps initial queue filling from being mistaken
// for a delay.
struct mp_dxgi_present_sync {
    int sync_interval;

    bool have_prev;
    uint32_t prev_submit_count;
    uint32_t prev_present_count;
    uint32_t prev_present_refresh_count;

    bool delay_pending;
    int healthy_samples;
    bool armed;
};

void mp_dxgi_present_sync_init(struct mp_dxgi_present_sync *ps,
                               int sync_interval);

// Drop all history, keeping only sync_interval.
void mp_dxgi_present_sync_reset(struct mp_dxgi_present_sync *ps);

// Feed one coherent (GetLastPresentCount, PresentCount, PresentRefreshCount)
// sample. Returns the confirmed number of skipped physical vsyncs to report
// to the VO (0 if none), or -1 if the counters moved backwards/reset (in
// which case the detector has been reset).
int mp_dxgi_present_sync_update(struct mp_dxgi_present_sync *ps,
                                uint32_t submit_count,
                                uint32_t present_count,
                                uint32_t present_refresh_count);

// Whether the detector has an armed healthy baseline. While it is still
// arming (startup, after resets), the caller should report skipped_vsyncs
// as -1 so mpv's generic vsync-skip detection covers that phase.
bool mp_dxgi_present_sync_armed(const struct mp_dxgi_present_sync *ps);

#endif
