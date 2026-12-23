/* Copyright (C) 2026 the mpv developers
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 */

#include "test_utils.h"

#include "player/av_phase.h"

#define EPS 1e-9

static void test_restart_does_not_hide_offset(void)
{
    // The first measurement after a restart is a transient, everything after
    // that is real. Audio that keeps running 180 ms ahead must be reported.
    struct av_phase ph = {0};
    av_phase_restarted(&ph);
    assert_float_equal(av_phase_update(&ph, 0.180), 0, EPS);
    for (int i = 0; i < 100; i++)
        assert_float_equal(av_phase_update(&ph, 0.180), 0.180, EPS);

    // A transient that goes away leaves nothing behind either.
    av_phase_restarted(&ph);
    assert_float_equal(av_phase_update(&ph, 0.180), 0, EPS);
    assert_float_equal(av_phase_update(&ph, 0.002), 0.002, EPS);
}

static void test_clock_change_keeps_phase(void)
{
    // The step that the new clock adds is removed, the phase from before the
    // change is kept, and real drift remains visible.
    struct av_phase ph = {0};
    assert_float_equal(av_phase_update(&ph, 0.004), 0.004, EPS);
    av_phase_clock_changed(&ph, 0.004);
    assert_float_equal(av_phase_update(&ph, 0.031), 0.004, EPS);
    assert_float_equal(av_phase_update(&ph, 0.031), 0.004, EPS);
    assert_float_equal(av_phase_update(&ph, 0.041), 0.014, EPS);

    // And back to the old clock.
    av_phase_clock_changed(&ph, 0.014);
    assert_float_equal(av_phase_update(&ph, 0.014), 0.014, EPS);
    assert_float_equal(ph.offset, 0, EPS);
}

static void test_clock_change_during_restart(void)
{
    // There is no measurement yet, so there is no phase to preserve. Rebasing
    // to the placeholder value would hide the offset permanently.
    struct av_phase ph = {0};
    av_phase_restarted(&ph);
    av_phase_clock_changed(&ph, 0);
    assert_float_equal(av_phase_update(&ph, 0.180), 0, EPS);
    assert_float_equal(av_phase_update(&ph, 0.180), 0.180, EPS);

    // The same if only the placeholder for the transient was returned so far.
    av_phase_restarted(&ph);
    double last = av_phase_update(&ph, 0.180);
    av_phase_clock_changed(&ph, last);
    assert_float_equal(av_phase_update(&ph, 0.180), 0, EPS);
    assert_float_equal(av_phase_update(&ph, 0.180), 0.180, EPS);
}

static void test_repeated_clock_change(void)
{
    // The player zeroes its last difference on every change, so the second
    // change has no usable value. The phase from before the first one counts.
    struct av_phase ph = {0};
    assert_float_equal(av_phase_update(&ph, 0.012), 0.012, EPS);
    av_phase_clock_changed(&ph, 0.012);
    av_phase_clock_changed(&ph, 0);
    assert_float_equal(av_phase_update(&ph, 0.040), 0.012, EPS);
}

static void test_restart_drops_old_offset(void)
{
    struct av_phase ph = {0};
    av_phase_update(&ph, 0);
    av_phase_clock_changed(&ph, 0);
    assert_float_equal(av_phase_update(&ph, 0.050), 0, EPS);
    av_phase_restarted(&ph);
    assert_float_equal(av_phase_update(&ph, 0.001), 0, EPS);
    assert_float_equal(av_phase_update(&ph, 0.001), 0.001, EPS);
}

static void test_not_finite(void)
{
    // Must not consume the pending state or poison the offset.
    struct av_phase ph = {0};
    av_phase_update(&ph, 0.004);
    av_phase_clock_changed(&ph, 0.004);
    av_phase_update(&ph, NAN);
    av_phase_update(&ph, INFINITY);
    assert_float_equal(av_phase_update(&ph, 0.050), 0.004, EPS);
}

int main(void)
{
    test_restart_does_not_hide_offset();
    test_clock_change_keeps_phase();
    test_clock_change_during_restart();
    test_repeated_clock_change();
    test_restart_drops_old_offset();
    test_not_finite();
    return 0;
}
