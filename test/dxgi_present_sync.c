/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "video/out/dxgi_present_sync.h"
#include "test_utils.h"

static void arm_detector(struct mp_dxgi_present_sync *ps,
                         uint32_t *submit, uint32_t *present,
                         uint32_t *refresh)
{
    // The first call only establishes the baseline.
    assert_int_equal(mp_dxgi_present_sync_update(ps, *submit, *present,
                                                 *refresh), 0);
    for (int i = 0; i < 8; i++) {
        (*submit)++;
        (*present)++;
        (*refresh)++;
        assert_int_equal(mp_dxgi_present_sync_update(ps, *submit, *present,
                                                     *refresh), 0);
    }
    assert_true(ps->armed);
}

static void test_steady_state(void)
{
    struct mp_dxgi_present_sync ps;
    uint32_t submit = 10, present = 8, refresh = 98;
    mp_dxgi_present_sync_init(&ps, 1);
    arm_detector(&ps, &submit, &present, &refresh);

    for (int i = 0; i < 10; i++) {
        submit++;
        present++;
        refresh++;
        assert_int_equal(mp_dxgi_present_sync_update(&ps, submit, present,
                                                     refresh), 0);
    }
}

static void test_confirmed_delay(void)
{
    struct mp_dxgi_present_sync ps;
    uint32_t submit = 10, present = 8, refresh = 98;
    mp_dxgi_present_sync_init(&ps, 1);
    arm_detector(&ps, &submit, &present, &refresh);

    // Queue grows: a Present was submitted but no image was displayed.
    submit++;
    assert_int_equal(mp_dxgi_present_sync_update(&ps, submit, present,
                                                 refresh), 0);

    // The delayed image finally displays one vblank late.
    submit++;
    present++;
    refresh += 2;
    assert_int_equal(mp_dxgi_present_sync_update(&ps, submit, present,
                                                 refresh), 1);
    assert_false(ps.delay_pending);
}

static void test_drop_not_delayed(void)
{
    struct mp_dxgi_present_sync ps;
    uint32_t submit = 10, present = 8, refresh = 98;
    mp_dxgi_present_sync_init(&ps, 1);
    arm_detector(&ps, &submit, &present, &refresh);

    // One vblank passed without a presented image, but it was an intentional
    // frame drop: no queue growth happened, so no skipped vsync is reported.
    submit++;
    present++;
    refresh += 2;
    assert_int_equal(mp_dxgi_present_sync_update(&ps, submit, present,
                                                 refresh), 0);

    // Variant with queued frames catching up: two images displayed over two
    // vblanks while only one new Present was submitted.
    submit++;
    present++;
    refresh++;
    assert_int_equal(mp_dxgi_present_sync_update(&ps, submit, present,
                                                 refresh), 0);
}

static void test_recovery_without_gap(void)
{
    struct mp_dxgi_present_sync ps;
    uint32_t submit = 10, present = 8, refresh = 98;
    mp_dxgi_present_sync_init(&ps, 1);
    arm_detector(&ps, &submit, &present, &refresh);

    // Queue grows temporarily...
    submit++;
    assert_int_equal(mp_dxgi_present_sync_update(&ps, submit, present,
                                                 refresh), 0);
    assert_true(ps.delay_pending);

    // ...then recovers with two consecutive displays and no vblank gap.
    submit++;
    present += 2;
    refresh += 2;
    assert_int_equal(mp_dxgi_present_sync_update(&ps, submit, present,
                                                 refresh), 0);
    assert_false(ps.delay_pending);
}

static void test_startup_suppressed(void)
{
    struct mp_dxgi_present_sync ps;
    uint32_t submit = 10, present = 8, refresh = 98;
    mp_dxgi_present_sync_init(&ps, 1);

    // Initial queue filling: several submits, no displays yet.
    assert_int_equal(mp_dxgi_present_sync_update(&ps, submit, present,
                                                 refresh), 0);
    for (int i = 0; i < 3; i++) {
        submit++;
        assert_int_equal(mp_dxgi_present_sync_update(&ps, submit, present,
                                                     refresh), 0);
    }
    assert_false(ps.armed);

    // The first displayed image arrives with a vblank gap, but the detector
    // is not armed yet, so this must not be reported as a delay.
    submit++;
    present++;
    refresh += 2;
    assert_int_equal(mp_dxgi_present_sync_update(&ps, submit, present,
                                                 refresh), 0);
    assert_false(ps.armed);
}

static void test_interval_not_one(void)
{
    struct mp_dxgi_present_sync ps;
    mp_dxgi_present_sync_init(&ps, 2);

    for (int i = 0; i < 5; i++) {
        assert_int_equal(mp_dxgi_present_sync_update(&ps, 10 + i, 8 + i,
                                                     98 + 2 * i), 0);
    }
}

static void test_counter_reset(void)
{
    struct mp_dxgi_present_sync ps;
    uint32_t submit = 10, present = 8, refresh = 98;
    mp_dxgi_present_sync_init(&ps, 1);
    arm_detector(&ps, &submit, &present, &refresh);

    assert_int_equal(mp_dxgi_present_sync_update(&ps, 0, 0, 0), -1);
    assert_false(ps.have_prev);

    // A fresh baseline starts the grace period over.
    submit = 20;
    present = 15;
    refresh = 150;
    assert_int_equal(mp_dxgi_present_sync_update(&ps, submit, present,
                                                 refresh), 0);
    assert_false(ps.armed);
}

static void test_armed_semantics(void)
{
    struct mp_dxgi_present_sync ps;
    uint32_t submit = 10, present = 8, refresh = 98;
    mp_dxgi_present_sync_init(&ps, 1);

    // While unarmed the caller must report skipped_vsyncs = -1 so mpv's
    // generic skip detection covers startup/reset phases.
    assert_false(mp_dxgi_present_sync_armed(&ps));
    arm_detector(&ps, &submit, &present, &refresh);
    assert_true(mp_dxgi_present_sync_armed(&ps));

    // A counter reset disarms the detector again.
    assert_int_equal(mp_dxgi_present_sync_update(&ps, 0, 0, 0), -1);
    assert_false(mp_dxgi_present_sync_armed(&ps));
}

int main(void)
{
    test_steady_state();
    test_confirmed_delay();
    test_drop_not_delayed();
    test_recovery_without_gap();
    test_startup_suppressed();
    test_interval_not_one();
    test_counter_reset();
    test_armed_semantics();
    return 0;
}
