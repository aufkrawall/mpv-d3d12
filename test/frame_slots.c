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
    return 0;
}
