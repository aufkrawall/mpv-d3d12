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

int main(void)
{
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
