/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "video/out/d3d12/vrr.h"
#include "test_utils.h"

// The flagship case: 60 fps video on a 48-144 Hz VRR panel. The panel will
// not double an in-range rate by itself, so mpv must present every frame
// twice and declare 120 Hz, otherwise the display runs at 60 Hz deep in the
// VRR flicker region.
static void test_doubling_target(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_YES,
        .focus_only = true,
        .capable = true,
        .focused = true,
        .video_rate = 60,
        .display_rate = 144,
    };
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // 60 fps on 144: auto engages (2.4 is genuinely non-uniform), and the
    // LFC doubling target follows the yes-mode rule.
    in.mode = VRR_MODE_AUTO;
    in.min_rate = 0;
    in.video_rate = 60;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);
    in.mode = VRR_MODE_YES;

    // 24 fps content: driver-LFC-style doubling to 48 Hz.
    in.video_rate = 24;
    assert_float_equal(mp_d3d12_vrr_target(&in), 48.0, 0.001);

    // A floor raises the multiple: 90 Hz wanted from 24 fps needs 4x.
    in.min_rate = 90;
    assert_float_equal(mp_d3d12_vrr_target(&in), 96.0, 0.001);
    in.min_rate = 0;

    // Content faster than half the refresh rate cannot be doubled.
    in.video_rate = 100;
    assert_float_equal(mp_d3d12_vrr_target(&in), 100.0, 0.001);

    // Content at the refresh rate can never gain from VRR.
    in.video_rate = 144;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
    in.video_rate = 240;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
}

// auto mode must not pull the desktop off the maximum refresh rate when the
// fixed grid already produces a uniform cadence (video rate dividing the
// refresh rate), while explicit yes honors the user's request.
static void test_integer_cadence_escape(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_AUTO,
        .capable = true,
        .focused = true,
        .video_rate = 24,
        .display_rate = 144,     // 6.0 -> perfect fixed cadence
    };
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);

    // 23.976 fps at ratio 6.006 is still a uniform 6-vsync cadence.
    in.video_rate = 23.976;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);

    // 2.5 is genuinely non-uniform (3-2 pulldown): engage.
    in.video_rate = 24;
    in.display_rate = 60;
    assert_float_equal(mp_d3d12_vrr_target(&in), 48.0, 0.001);

    // 59.94 vs 60 is a uniform 1:1 with drift: stay on the fixed grid.
    in.video_rate = 59.94;
    in.display_rate = 60;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);

    // An explicit --d3d12-vrr-min-rate demand overrides the decline: 90 Hz
    // wanted from 24 fps needs 4x, capped below the refresh rate.
    in.video_rate = 24;
    in.display_rate = 144;
    in.min_rate = 90;
    assert_float_equal(mp_d3d12_vrr_target(&in), 96.0, 0.001);
    in.min_rate = 0;

    // yes overrides the escape.
    in.mode = VRR_MODE_YES;
    in.video_rate = 24;
    in.display_rate = 144;
    assert_float_equal(mp_d3d12_vrr_target(&in), 48.0, 0.001);
}

static void test_gates(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_AUTO,
        .focus_only = true,
        .capable = true,
        .focused = true,
        .video_rate = 60,
        .display_rate = 144,
    };
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // Focus gating.
    in.focused = false;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
    in.focus_only = false;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // Frame generation owns the temporal path on a fixed grid.
    in.focused = true;
    in.frame_gen = true;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
    in.frame_gen = false;

    // Capability and unknown rates.
    in.capable = false;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
    in.capable = true;
    in.video_rate = 0;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
    in.video_rate = 60;
    in.display_rate = 0;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
    in.display_rate = 144;

    // Mode off.
    in.mode = VRR_MODE_NO;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
}

static void test_confirmation(void)
{
    // The panel follows at the declared rate.
    assert_true(mp_d3d12_vrr_confirmed(119.9, 120.0));
    assert_true(mp_d3d12_vrr_confirmed(48.0, 48.0));

    // Driver LFC: the panel repeats frames below its VRR floor.
    assert_true(mp_d3d12_vrr_confirmed(96.0, 48.0));

    // The panel ignores us and stays at its maximum: not following.
    assert_false(mp_d3d12_vrr_confirmed(144.0, 120.0));

    // 144 is 3x the 48 target, so the multiple rule cannot distinguish it
    // from a following panel. That is fine: auto mode declines to engage
    // exactly this case up front (144/48 is an exact integer cadence), so a
    // target of 48 on a fixed 144 Hz display never reaches confirmation.
    assert_true(mp_d3d12_vrr_confirmed(144.0, 48.0));

    // Marginal refusal just above the target must not count as following.
    assert_false(mp_d3d12_vrr_confirmed(144.0, 139.0));

    // Invalid inputs.
    assert_false(mp_d3d12_vrr_confirmed(0, 120.0));
    assert_false(mp_d3d12_vrr_confirmed(120.0, 0));
}

// The pacer turns the declared rate into real present spacing. QPC units;
// the caller is expected to wait until the returned timestamp before
// presenting. These tests model the three regimes the render loop can be
// in: keep-up (arrives early, waits for the slot), render-limited (arrives
// late, presents immediately at loop speed) and stalled (missed a whole
// slot, grid restarts instead of bursting catch-up presents). Every grid
// (re)anchor must raise `jumped` so the caller can surface a timing
// discontinuity instead of letting the core diff across the gap.
static void test_pacer_grid(void)
{
    struct mp_d3d12_vrr_pacer p = {0};

    // First present anchors the grid immediately and flags the new timeline.
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 1000, 5000), 1000);
    assert_true(p.jumped);
    p.jumped = false;

    // Keep-up regime: an early caller waits for the next grid slot; the
    // timeline is continuous, so no discontinuity is flagged.
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 3000, 5000), 6000);
    assert_false(p.jumped);
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 6000, 5000), 11000);
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 6500, 5000), 16000);
    assert_false(p.jumped);

    // Render-limited regime: a caller that arrives within the current slot
    // window presents immediately - the panel cannot use faster presents,
    // and forcing them to wait would only add latency. Still continuous.
    p = (struct mp_d3d12_vrr_pacer){0};
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 0, 1000), 0);
    assert_true(p.jumped);
    p.jumped = false;
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 1500, 1000), 1000);
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 2500, 1000), 2000);
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 2600, 1000), 3000);
    assert_false(p.jumped);

    // Stall regime: after a whole missed slot (seek, resize, overload) the
    // grid restarts at the current time instead of bursting one present per
    // elapsed slot, and the restart flags the timeline jump.
    p = (struct mp_d3d12_vrr_pacer){0};
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 0, 1000), 0);
    p.jumped = false;
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 9500, 1000), 9500);
    assert_true(p.jumped);
    p.jumped = false;
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 9600, 1000), 10500);
    assert_false(p.jumped);

    // Degenerate slot: leave the state untouched so the next real engage
    // anchors a fresh grid.
    p = (struct mp_d3d12_vrr_pacer){0};
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 42, 0), 42);
    assert_false(p.valid);
    assert_false(p.jumped);
}

// The grid must realize exactly the declared rate: recomputing each slot
// from the origin (instead of accumulating slot durations) keeps the
// long-term rate free of per-slot rounding drift.
static void test_pacer_rate(void)
{
    struct mp_d3d12_vrr_pacer p = {0};

    // 119.969167 Hz on a 10 MHz QPC: slot 83354.857 QPC.
    double slot = 10000000.0 / 119.969167;
    int64_t t = 500;
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, t, slot), t);
    int64_t prev = t;
    double total = 0;
    for (int n = 0; n < 100000; n++) {
        // Always arrive one QPC tick after the previous slot: pure grid
        // spacing, no waiting and no lateness.
        int64_t got = mp_d3d12_vrr_pacer_slot(&p, prev + 1, slot);
        assert_true(got > prev);
        total += got - prev;
        prev = got;
    }
    // 100000 slots must span 100000 declared intervals within one QPC tick
    // (no per-slot rounding drift): per-slot error would accumulate to
    // dozens of ticks over a run of this length.
    double expected = 100000.0 * slot;
    assert_true(fabs(total - expected) <= 1.0);

    // Integer-rate sanity: 48 Hz on 10 MHz = 208333.33 QPC slots.
    p = (struct mp_d3d12_vrr_pacer){0};
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 0, 10000000.0 / 48), 0);
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 1, 10000000.0 / 48), 208333);
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 1, 10000000.0 / 48), 416667);
}

int main(void)
{
    test_doubling_target();
    test_integer_cadence_escape();
    test_gates();
    test_confirmation();
    test_pacer_grid();
    test_pacer_rate();
    return 0;
}
