/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "test_utils.h"
#include "video/out/frame_slots.h"

static struct vo_frame make_frame(int num_vsyncs)
{
    return (struct vo_frame) {
        .display_synced = true,
        .num_vsyncs = num_vsyncs,
        .vsync_interval = 10,
        .vsync_offset = 20,
        .ideal_frame_vsync = 0.5,
        .ideal_frame_vsync_duration = 0.25,
    };
}

// Preparation of a video that is queued `ahead` frames early, with 2 phases for each
// frame. It has to be done `early` flips before the frame becomes the current one
// (interpolation blends it in before that). Loses `lost` flips once, and returns how
// many of the later frames were not ready in time.
static int prepare_unfinished(int flips_per_frame, int ahead, int early, int lost)
{
    enum { FRAMES = 60, LOST_AT = 10 };
    int phases[FRAMES + 4] = {0}; // still to do for each frame
    int unfinished = 0;
    for (int n = 0; n < FRAMES * flips_per_frame; n++) {
        int due = (n + early) / flips_per_frame;
        if (due >= FRAMES / 2 && phases[due])
            unfinished++;
        int last = n / flips_per_frame + ahead;
        if (n % flips_per_frame == 0)
            phases[last] = 2;
        if (n >= LOST_AT && n < LOST_AT + lost)
            continue;
        // As in prepare_frames_ahead(): the second phase of all started frames, then
        // the first phase of a single new one.
        int left = 0;
        for (int i = 0; i <= last; i++)
            left += phases[i];
        bool one = vo_prepare_one_phase(true, left);
        bool ran = false;
        for (int i = 0; i <= last; i++) {
            if (phases[i] == 1) {
                phases[i] = 0;
                ran = true;
            }
        }
        for (int i = 0; i <= last && !(ran && one); i++) {
            if (phases[i] == 2) {
                phases[i] = 1;
                break;
            }
        }
    }
    return unfinished;
}

// Without a present, the draws have to be limited to the refresh rate, also if the
// backend has waited for a part of that time.
static void test_no_present(void)
{
    int64_t now = 1000000000, start = now;
    int64_t last_flip = now;
    for (int n = 0; n < 60; n++) {
        now += 200000; // draw
        if (n % 3 == 0)
            now += 10000000;
        now = MPMAX(now, vo_frame_no_present_until(true, 1.0 / 60, last_flip));
        last_flip = now;
    }
    assert_float_equal((now - start) / 1e9, 1.0, 1e-3);

    // The player waits by itself without display-sync.
    assert_int_equal(vo_frame_no_present_until(false, 1.0 / 60, now), 0);
    assert_int_equal(vo_frame_no_present_until(true, 0, now), 0);
    assert_int_equal(vo_frame_no_present_until(true, NAN, now), 0);
    // Stay responsive.
    assert_int_equal(vo_frame_no_present_until(true, 5, now), now + 100000000);
}

int main(void)
{
    test_no_present();

    // Lost flips must not leave the preparation behind for good.
    for (int lost = 0; lost <= 3; lost++) {
        assert_int_equal(prepare_unfinished(2, 1, 0, lost), 0);
        assert_int_equal(prepare_unfinished(2, 2, 1, lost), 0);
        assert_int_equal(prepare_unfinished(5, 1, 0, lost), 0);
    }
    // The usual 2 phases of a new frame are not a backlog, they are still split.
    assert_true(vo_prepare_one_phase(true, 1));
    assert_true(vo_prepare_one_phase(true, 2));
    assert_false(vo_prepare_one_phase(true, 3));
    assert_false(vo_prepare_one_phase(false, 1));

    // Some repeats are left, the next draw continues at the right time.
    struct vo_frame f = make_frame(5);
    assert_int_equal(vo_frame_absorb_slots(&f, 2), 2);
    assert_int_equal(f.num_vsyncs, 3);
    assert_float_equal(f.vsync_offset, 40, 1e-9);
    assert_float_equal(f.ideal_frame_vsync, 1.0, 1e-9);

    // More slots were lost than there are repeats. Redraws stay on the last one.
    f = make_frame(3);
    assert_int_equal(vo_frame_absorb_slots(&f, 7), 3);
    assert_int_equal(f.num_vsyncs, 0);
    assert_float_equal(f.vsync_offset, 40, 1e-9);
    assert_float_equal(f.ideal_frame_vsync, 1.0, 1e-9);

    f = make_frame(1);
    assert_int_equal(vo_frame_absorb_slots(&f, 1), 1);
    assert_int_equal(f.num_vsyncs, 0);
    assert_float_equal(f.vsync_offset, 20, 1e-9);

    // Nothing to do.
    f = make_frame(0);
    assert_int_equal(vo_frame_absorb_slots(&f, 1), 0);
    f = make_frame(4);
    assert_int_equal(vo_frame_absorb_slots(&f, 0), 0);
    assert_int_equal(vo_frame_absorb_slots(&f, -1), 0);
    f.display_synced = false;
    assert_int_equal(vo_frame_absorb_slots(&f, 1), 0);
    assert_int_equal(f.num_vsyncs, 4);

    // Display-grid retiming: frame->vsync_interval is in seconds, while
    // old_interval / new_interval are in nanoseconds (vo_internal.vsync_interval).
    // 24 fps scheduled on 240 Hz (9 remaining repeats = 37.5 ms) -> 100 Hz:
    // repeats scale to round(9 * 100 / 240) = 4 (~40 ms), ideal_frame_vsync_duration
    // scales by 240/100 = 2.4x, and vsync_interval stays in seconds (0.01 s).
    struct vo_frame r = {
        .display_synced = true,
        .num_vsyncs = 9,
        .vsync_interval = 1.0 / 240.0,
        .vsync_offset = 0.001,
        .ideal_frame_duration = 1.0 / 24.0,
        .ideal_frame_vsync = 0.002,
        .ideal_frame_vsync_duration = 1.0 / 240.0,
    };
    vo_frame_retime_display_grid(&r, 1e9 / 240.0, 1e9 / 100.0);
    assert_int_equal(r.num_vsyncs, 4);
    assert_float_equal(r.vsync_interval, 1.0 / 100.0, 1e-9);
    assert_float_equal(r.ideal_frame_vsync_duration, 1.0 / 100.0, 1e-9);

    // Subsequent slot absorption must still advance vsync_offset in seconds,
    // not nanoseconds.
    assert_int_equal(vo_frame_absorb_slots(&r, 2), 2);
    assert_int_equal(r.num_vsyncs, 2);
    assert_float_equal(r.vsync_offset, 0.001 + 2.0 / 100.0, 1e-9);
    assert_float_equal(r.ideal_frame_vsync, 0.002 + 2.0 / 100.0, 1e-9);

    // Retiming back up (120 Hz -> 144 Hz) scales repeats up and shrinks the
    // per-vsync interpolation step proportionally.
    struct vo_frame up = {
        .display_synced = true,
        .num_vsyncs = 5,
        .vsync_interval = 1.0 / 120.0,
        .ideal_frame_vsync_duration = 1.0 / 120.0,
    };
    vo_frame_retime_display_grid(&up, 1e9 / 120.0, 1e9 / 144.0);
    assert_int_equal(up.num_vsyncs, 6);
    assert_float_equal(up.vsync_interval, 1.0 / 144.0, 1e-9);
    assert_float_equal(up.ideal_frame_vsync_duration, 1.0 / 144.0, 1e-9);

    // Non-display-synced or invalid intervals are ignored.
    struct vo_frame noop = {
        .display_synced = false,
        .num_vsyncs = 5,
        .vsync_interval = 1.0 / 144.0,
        .ideal_frame_vsync_duration = 1.0 / 144.0,
    };
    vo_frame_retime_display_grid(&noop, 1e9 / 144.0, 1e9 / 120.0);
    assert_int_equal(noop.num_vsyncs, 5);
    assert_float_equal(noop.vsync_interval, 1.0 / 144.0, 1e-9);

    // vo_frame_to_late_draw() converts vo_frame's seconds into late_frames' ns.
    struct vo_frame src = {
        .display_synced = true,
        .num_vsyncs = 3,
        .vsync_interval = 1.0 / 144.0,
        .ideal_frame_duration = 1.0 / 60.0,
        .can_drop = true,
        .repeat = false,
    };
    struct mp_late_frames_draw ld =
        vo_frame_to_late_draw(&src, INT64_C(5000000000), true, false);
    assert_int_equal(ld.display_time, INT64_C(5000000000));
    assert_float_equal(ld.vsync, 1e9 / 144.0, 1.0);
    assert_float_equal(ld.duration, 1e9 / 60.0, 1.0);
    assert_int_equal(ld.num_vsyncs, 3);
    assert_true(ld.first);
    assert_true(ld.can_drop);
    assert_true(ld.interpolated);
    assert_false(ld.paced);

    // vo_frame_split_prepare(): split PRE/POST across flips when each source
    // frame has at least ~2 refreshes (including all m >= 2 managed-VRR grids),
    // and run both per flip near 1 refresh per source frame.
    struct vo_frame sp = { .display_synced = true };
    sp.vsync_interval = 1.0 / 120.0; sp.ideal_frame_duration = 1.0 / 60.0;
    assert_true(vo_frame_split_prepare(&sp));  // 60 fps @ 120 Hz (2x VRR)
    sp.vsync_interval = 1.0 / 72.0;  sp.ideal_frame_duration = 1.0 / 24.0;
    assert_true(vo_frame_split_prepare(&sp));  // 24 fps @ 72 Hz (3x VRR)
    sp.vsync_interval = 1.0 / 48.0;  sp.ideal_frame_duration = 1.0 / 24.0;
    assert_true(vo_frame_split_prepare(&sp));  // 24 fps @ 48 Hz (2x VRR)
    sp.vsync_interval = 1.0 / 144.0; sp.ideal_frame_duration = 1.0 / 60.0;
    assert_true(vo_frame_split_prepare(&sp));  // 60 fps @ 144 Hz (2.4x)
    sp.vsync_interval = 1.0 / 120.0; sp.ideal_frame_duration = 1.0 / 120.0;
    assert_false(vo_frame_split_prepare(&sp)); // 120 fps @ 120 Hz (1x)
    sp.vsync_interval = 1.0 / 144.0; sp.ideal_frame_duration = 1.0 / 100.0;
    assert_false(vo_frame_split_prepare(&sp)); // 100 fps @ 144 Hz (1.44x)
    sp.vsync_interval = 1.0 / 60.0;  sp.ideal_frame_duration = 1.0 / 60.0;
    assert_false(vo_frame_split_prepare(&sp)); // 60 fps @ 60 Hz (1x)
    sp.vsync_interval = 1.0 / 120.0; sp.ideal_frame_duration = 1.0 / 60.0;
    sp.display_synced = false;
    assert_false(vo_frame_split_prepare(&sp));
    sp.display_synced = true; sp.vsync_interval = 0;
    assert_false(vo_frame_split_prepare(&sp));
    assert_false(vo_frame_split_prepare(NULL));
    return 0;
}
