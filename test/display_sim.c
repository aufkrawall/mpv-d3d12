/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

// The simulated display of the acceptance tests, and what the VRR logic makes of it.
// All times are made up, so nothing depends on how fast the machine is.

#include "test_utils.h"
#include "video/out/d3d12/display_sim.h"
#include "video/out/d3d12/vrr.h"
#include "video/out/dxgi_vsync.h"

#define FREQ 10000000.0 // QueryPerformanceFrequency()
#define HZ 144.0

static int64_t ms(double t)
{
    return llrint(t * FREQ / 1000);
}

static struct mp_display_sim create(bool follows)
{
    struct mp_display_sim s;
    mp_display_sim_init(&s, FREQ, 48, HZ, follows, ms(1000));
    return s;
}

static int64_t present(struct mp_display_sim *s, int64_t now, int interval)
{
    struct mp_display_flip flip = mp_display_sim_plan(s, now, interval);
    assert_true(flip.time >= now);
    assert_true(mp_display_sim_flip(s, &flip, flip.time));
    return flip.time;
}

static void test_fixed(void)
{
    struct mp_display_sim s = create(false);
    // Refreshes at the same times, no matter when somebody looks.
    for (int n = 0; n < 100000; n++) {
        int64_t start = ms(1000) + llrint(n * FREQ / HZ);
        int64_t next = ms(1000) + llrint((n + 1) * FREQ / HZ);
        assert_int_equal(mp_display_sim_refresh(&s, start).count, n + 1);
        assert_int_equal(mp_display_sim_refresh(&s, start).time, start);
        assert_int_equal(mp_display_sim_refresh(&s, next - 1).count, n + 1);
    }
    // Presents that are queued at once are shown one after another.
    int64_t now = ms(1001);
    for (int n = 2; n < 6; n++) {
        struct mp_display_flip flip = mp_display_sim_plan(&s, now, 1);
        assert_int_equal(flip.at.count, n);
        assert_true(mp_display_sim_flip(&s, &flip, flip.time));
    }
    assert_int_equal(mp_display_sim_plan(&s, now, 3).at.count, 8);
    // One that is late has missed its refresh.
    assert_int_equal(mp_display_sim_plan(&s, ms(1100), 1).at.count, 16);
    // Waking up too late does not change when it was shown.
    struct mp_display_flip flip = mp_display_sim_plan(&s, ms(1100), 1);
    assert_true(mp_display_sim_flip(&s, &flip, ms(1500)));
    assert_int_equal(s.shown, 16);
    // Tears within the current refresh, and does not change its rate.
    now = ms(2000);
    struct mp_display_refresh before = mp_display_sim_refresh(&s, now);
    assert_int_equal(present(&s, now, 0), now);
    assert_int_equal(s.shown, before.count);
    assert_int_equal(mp_display_sim_refresh(&s, now).time, before.time);
    assert_false(s.variable);
}

static void test_variable(void)
{
    struct mp_display_sim s = create(true);
    int64_t now = present(&s, ms(1001), 0);
    uint32_t count = s.shown;
    for (int n = 0; n < 100; n++) {
        now += ms(10);
        assert_int_equal(present(&s, now, 0), now);
        assert_int_equal(s.shown, ++count);
    }
    // Not faster than its maximum rate
    assert_int_equal(present(&s, now + 1, 0), now + llrint(FREQ / HZ));
    now += llrint(FREQ / HZ);
    count++;
    // Repeats the image on its own if nothing arrives
    assert_int_equal(mp_display_sim_refresh(&s, now + ms(20)).count, count);
    assert_int_equal(mp_display_sim_refresh(&s, now + ms(21)).count, count + 1);
    // A flip that was planned before this is not possible anymore.
    struct mp_display_flip flip = mp_display_sim_plan(&s, now + ms(10), 0);
    assert_false(mp_display_sim_flip(&s, &flip, now + ms(21)));
    assert_int_equal(mp_display_sim_refresh(&s, now + ms(21)).count, count + 1);
    // Back to the fixed rate
    int64_t start = present(&s, now + ms(30), 1);
    assert_false(s.variable);
    count = s.shown;
    assert_int_equal(mp_display_sim_refresh(&s, start + ms(100)).count, count + 14);
}

// What the player measures while it presents at `rate`. Every now and then the machine
// is too busy for a while.
static double measure(bool follows, double rate, int interval)
{
    struct mp_display_sim s = create(follows);
    struct mp_dxgi_vsync v;
    mp_dxgi_vsync_init(&v, llrint(FREQ / HZ));
    mp_dxgi_vsync_set_variable(&v, interval == 0);
    uint32_t last = 0;
    int64_t last_time = 0;
    for (int n = 0; n < 1000; n++) {
        int64_t now = ms(1001) + llrint(n * FREQ / rate);
        if (interval && n % 50 > 40)
            continue;
        now = present(&s, now, interval);
        struct mp_display_refresh r = mp_display_sim_refresh(&s, now);
        assert_true((int32_t) (r.count - last) >= 0 && r.time >= last_time);
        last = r.count;
        last_time = r.time;
        assert_true(mp_dxgi_vsync_update(&v, r.count, r.time) >= 0);
    }
    assert_true(v.duration_qpc > 0);
    return (double) FREQ / v.duration_qpc;
}

static void test_measured(void)
{
    // The fixed rate, no matter how many refreshes the player misses.
    assert_float_equal(measure(false, HZ, 1), HZ, 0.05);
    assert_float_equal(measure(false, 50, 1), HZ, 0.05);
    assert_float_equal(measure(true, 50, 1), HZ, 0.05);

    double declared = measure(true, 72, 0);
    assert_float_equal(declared, 72, 0.1);
    assert_true(mp_d3d12_vrr_confirmed(declared, 72, HZ));
    double ignored = measure(false, 72, 0);
    assert_float_equal(ignored, HZ, 0.05);
    assert_false(mp_d3d12_vrr_confirmed(ignored, 72, HZ));
}

struct busy_result {
    enum mp_d3d12_vrr_verdict verdict; // after the time that auto mode waits
    int estimate_failed;    // samples for which the old check found no match
    double shortest;        // refresh interval in slots
    double presents;        // per second
};

// Managed VRR on a machine where other programs take the processor away, so that
// `percent` of the presents are up to `max_late` slots late.
static struct busy_result play(bool follows, double target, int percent,
                               double max_late, bool smooth, uint32_t seed)
{
    struct mp_display_sim s = create(follows);
    struct mp_d3d12_vrr_pacer pacer = {0};
    struct mp_d3d12_vrr_evidence ev = {0};
    struct mp_dxgi_vsync v;
    mp_dxgi_vsync_init(&v, llrint(FREQ / HZ));
    mp_dxgi_vsync_set_variable(&v, true);
    double slot = FREQ / target;
    int64_t restart = mp_d3d12_vrr_pacer_restart_qpc(slot, FREQ);
    int64_t gap = smooth ? mp_d3d12_vrr_pacer_min_gap(slot, FREQ / HZ) : 0;
    struct busy_result res = {.shortest = INFINITY};
    int64_t start = ms(1001), now = start, last = 0;
    int num = 0;
    while (now < start + ms(MP_D3D12_VRR_CONFIRM_TIME_NS * 1e-6)) {
        now += llrint(slot * 0.1);
        seed = seed * 1664525u + 1013904223u;
        if ((seed >> 16) % 100 < percent) {
            seed = seed * 1664525u + 1013904223u;
            now = MPMAX(now, pacer.next) +
                  llrint(slot * max_late * (seed >> 16) / 65536);
        }
        now = mp_d3d12_vrr_pacer_slot(&pacer, now, slot, restart, gap);
        int64_t shown = present(&s, now, 0);
        // The display is still busy with a refresh of its own at the first one.
        if (num > 1)
            res.shortest = MPMIN(res.shortest, (shown - last) / slot);
        last = shown;
        num++;
        struct mp_display_refresh r = mp_display_sim_refresh(&s, now);
        mp_dxgi_vsync_update(&v, r.count, r.time);
        mp_d3d12_vrr_evidence_update(&ev, r.count, r.time, FREQ, target, HZ);
        res.estimate_failed += !v.duration_qpc ||
            !mp_d3d12_vrr_confirmed(FREQ / v.duration_qpc, target, HZ);
    }
    res.verdict = mp_d3d12_vrr_evidence_verdict(&ev);
    res.presents = num * FREQ / (now - start);
    return res;
}

// How busy the machine is must not matter for what the player thinks of the display.
static void test_busy(void)
{
    const double targets[] = {120, 119.88, 96, 72, 71.928, 141};
    int undecided = 0;
    for (int t = 0; t < MP_ARRAY_SIZE(targets); t++) {
        for (int percent = 0; percent <= 100; percent += 10) {
            for (int seed = 1; seed <= 20; seed++) {
                struct busy_result res =
                    play(true, targets[t], percent, 2.5, true, seed);
                assert_int_equal(res.verdict, VRR_VERDICT_FOLLOWS);
                undecided += res.estimate_failed * 2 > res.presents * 3;
                res = play(false, targets[t], percent, 2.5, true, seed);
                assert_int_equal(res.verdict, VRR_VERDICT_IGNORES);
            }
        }
    }
    // Comparing the current estimate to the target does not work here: it is wrong
    // most of the time.
    assert_true(undecided > 100);

    // The refresh rate does not jump up after each late present. (Not later than
    // this, or the display repeats the image by itself: 72 Hz / 1.45 > 48 Hz.)
    double before = INFINITY;
    for (int seed = 1; seed <= 20; seed++) {
        before = MPMIN(before, play(true, 72, 10, 0.45, false, seed).shortest);
        assert_true(play(true, 72, 10, 0.45, true, seed).shortest > 0.79);
        // This doesn't cost any presents.
        assert_float_equal(play(true, 72, 10, 0.45, true, seed).presents, 72, 0.5);
    }
    assert_true(before < 0.6);
}

// Windows with a dynamic refresh rate: reports 60 Hz, and the display does 144 Hz.
static void test_dynamic(void)
{
    // Presents with sync interval 1 that don't wait for anything but each other
    struct mp_display_sim s = create(true);
    s.dynamic = true;
    int64_t start = ms(1001), now = start;
    for (int n = 0; n < 2160; n++)
        now = present(&s, now, 1);
    // Faster than the display itself, instead of at the reported rate
    assert_float_equal(2160 * FREQ / (now - start), 216, 1);

    // The same, paced
    struct mp_d3d12_dynamic_input in = {
        .reported_hz = 60,
        .max_hz = HZ,
        .sync_interval = 1,
        .display_synced = true,
    };
    double rate = mp_d3d12_dynamic_rate(&in);
    assert_float_equal(rate, 60, 1e-9);
    s = create(true);
    s.dynamic = true;
    struct mp_d3d12_vrr_pacer pacer = {0};
    double slot = FREQ / rate;
    now = start;
    uint32_t shown = 0;
    for (int n = 0; n < 600; n++) {
        now = mp_d3d12_vrr_pacer_slot(&pacer, now, slot,
                                      mp_d3d12_vrr_pacer_restart_qpc(slot, FREQ), 0);
        now = present(&s, now, 1);
        // Each has a refresh of its own, and the display does no others.
        assert_true(n == 0 || s.shown == shown + 1);
        shown = s.shown;
    }
    assert_float_equal(599 * FREQ / (now - start), 60, 0.1);
}

int main(void)
{
    test_dynamic();
    test_busy();
    test_fixed();
    test_variable();
    test_measured();
    return 0;
}
