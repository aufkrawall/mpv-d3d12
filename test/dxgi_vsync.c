/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "video/out/dxgi_vsync.h"
#include "test_utils.h"

// Simulated QPC frequency of 10 MHz. Refresh periods in QPC ticks:
#define REFRESH_144 69444   // 144 Hz
#define REFRESH_120 83333   // 120 Hz
#define REFRESH_288 34722   // 288 Hz = 2x 144 Hz (counter aliasing)
#define REFRESH_48 208333   // 48 Hz = 144 Hz / 3 (a managed VRR grid)

static void test_seed_and_ema(void)
{
    struct mp_dxgi_vsync v;
    mp_dxgi_vsync_init(&v, 0);

    // The first snapshot only establishes the baseline and starts the
    // seeding window.
    assert_int_equal(mp_dxgi_vsync_update(&v, 100, 0), 0);
    assert_false(v.duration_qpc);

    // Single-refresh windows must not seed the estimate.
    for (int i = 1; i < MP_DXGI_VSYNC_SEED_REFRESHES; i++)
        assert_int_equal(mp_dxgi_vsync_update(&v, 100 + i, REFRESH_144 * i),
                         0);
    assert_false(v.duration_qpc);

    // The window now spans 4 refreshes: seed with the windowed average.
    assert_int_equal(mp_dxgi_vsync_update(&v, 104, REFRESH_144 * 4), 2);
    assert_true(v.duration_qpc);
    assert_int_equal(v.duration_qpc, REFRESH_144);

    // Steady-state in-band samples fold into the EMA (value unchanged).
    assert_int_equal(mp_dxgi_vsync_update(&v, 105, REFRESH_144 * 5), 1);
    assert_int_equal(v.duration_qpc, REFRESH_144);

    // A stale SyncQPCTime pair (refresh advanced, QPC not) is neutral.
    assert_int_equal(mp_dxgi_vsync_update(&v, 106, REFRESH_144 * 5), 0);
    assert_int_equal(v.duration_qpc, REFRESH_144);

    // A longer delta that spans the stale period averages out correctly.
    assert_int_equal(mp_dxgi_vsync_update(&v, 108, REFRESH_144 * 7), 1);
    assert_int_equal(v.duration_qpc, REFRESH_144);
}

static void test_outlier_rejected(void)
{
    struct mp_dxgi_vsync v;
    mp_dxgi_vsync_init(&v, 0);
    assert_int_equal(mp_dxgi_vsync_update(&v, 100, 0), 0);
    assert_int_equal(mp_dxgi_vsync_update(&v, 104, REFRESH_144 * 4), 2);

    // A 2x out-of-band sample (incoherent DXGI pair) must be rejected, not
    // folded into the EMA.
    assert_int_equal(mp_dxgi_vsync_update(&v, 105,
                                          REFRESH_144 * 4 + 2 * REFRESH_144),
                     0);
    assert_int_equal(v.duration_qpc, REFRESH_144);
    assert_int_equal(v.consecutive_rejects, 1);
}

static void test_relock_on_rate_change(void)
{
    struct mp_dxgi_vsync v;
    mp_dxgi_vsync_init(&v, 0);
    assert_int_equal(mp_dxgi_vsync_update(&v, 100, 0), 0);
    assert_int_equal(mp_dxgi_vsync_update(&v, 104, REFRESH_144 * 4), 2);
    assert_int_equal(v.duration_qpc, REFRESH_144);

    // The display switches to 120 Hz (mode change): every sample is out of
    // band, so after enough rejects the estimate is discarded (return 2) and
    // re-measured from the new rate.
    int64_t qpc = REFRESH_144 * 4;
    int result = 0;
    for (int i = 0; i < MP_DXGI_VSYNC_RELOCK_SAMPLES; i++) {
        qpc += REFRESH_120;
        result = mp_dxgi_vsync_update(&v, 105 + i, qpc);
    }
    assert_int_equal(result, 2);
    assert_false(v.duration_qpc);

    // Re-seeding takes another multi-refresh window, now at 120 Hz.
    for (int i = 0; i <= MP_DXGI_VSYNC_SEED_REFRESHES; i++) {
        qpc += REFRESH_120;
        result = mp_dxgi_vsync_update(&v, 105 + MP_DXGI_VSYNC_RELOCK_SAMPLES +
                                      i, qpc);
    }
    assert_int_equal(result, 2);
    assert_int_equal(v.duration_qpc, REFRESH_120);
}

static void test_aliased_seed_rejected(void)
{
    struct mp_dxgi_vsync v;
    // Nominal 144 Hz; a seed at exactly 2x (288 Hz) is typical DXGI counter
    // aliasing and must be rejected a few times before being trusted.
    mp_dxgi_vsync_init(&v, REFRESH_144);
    assert_int_equal(mp_dxgi_vsync_update(&v, 100, 0), 0);

    int64_t qpc = 0;
    int result = 0;
    int calls = 0;
    for (int refresh = 101; refresh <= 140 && !v.duration_qpc;
         refresh++, calls++)
    {
        qpc += REFRESH_288;
        result = mp_dxgi_vsync_update(&v, refresh, qpc);
    }

    // The first alias rejection must have happened (and been rejected).
    assert_true(v.aliased_seeds > 0 || v.duration_qpc);
    // It must not have been accepted immediately: needs several windows.
    assert_true(calls >= 2 * MP_DXGI_VSYNC_SEED_REFRESHES);
    assert_int_equal(result, 2);
    assert_int_equal(v.duration_qpc, REFRESH_288);
    assert_int_equal(v.aliased_seeds, 0);
}

// Under variable refresh the aliased-seed heuristic inverts: the panel is
// asked to run at a whole fraction of its nominal rate, and driver LFC puts
// it back on a whole multiple of the declared one. Rejecting those seeds
// stalls the estimator exactly where the D3D12 context needs it to verify
// that the panel followed the declared grid.
static void test_variable_refresh_skips_alias_check(void)
{
    struct mp_dxgi_vsync v;
    // Nominal 144 Hz, panel following a declared 48 Hz grid: exactly 1/3.
    mp_dxgi_vsync_init(&v, REFRESH_144);
    mp_dxgi_vsync_set_variable(&v, true);
    assert_int_equal(mp_dxgi_vsync_update(&v, 100, 0), 0);

    int64_t qpc = 0;
    int result = 0;
    for (int refresh = 101; refresh <= 104; refresh++) {
        qpc += REFRESH_48;
        result = mp_dxgi_vsync_update(&v, refresh, qpc);
    }
    // Seeded from the very first full window, with no alias rejection.
    assert_int_equal(result, 2);
    assert_int_equal(v.duration_qpc, REFRESH_48);
    assert_int_equal(v.aliased_seeds, 0);

    // The same stream on a fixed-grid display is still treated as aliasing.
    mp_dxgi_vsync_init(&v, REFRESH_144);
    assert_int_equal(mp_dxgi_vsync_update(&v, 100, 0), 0);
    qpc = 0;
    for (int refresh = 101; refresh <= 104; refresh++) {
        qpc += REFRESH_48;
        result = mp_dxgi_vsync_update(&v, refresh, qpc);
    }
    assert_int_equal(result, 0);
    assert_false(v.duration_qpc);
    assert_int_equal(v.aliased_seeds, 1);
}

static void test_backwards_reset(void)
{
    struct mp_dxgi_vsync v;
    mp_dxgi_vsync_init(&v, 0);
    assert_int_equal(mp_dxgi_vsync_update(&v, 100, 1000), 0);
    assert_int_equal(mp_dxgi_vsync_update(&v, 104, REFRESH_144 * 4), 2);

    // A counter/QPC regression (mode change without DISJOINT) is reported so
    // the caller can reset its vsync state.
    assert_int_equal(mp_dxgi_vsync_update(&v, 100, 0), -1);
    assert_int_equal(mp_dxgi_vsync_update(&v, 50, 0), -1);
}

static void test_reset_keeps_nominal(void)
{
    struct mp_dxgi_vsync v;
    mp_dxgi_vsync_init(&v, REFRESH_144);
    assert_int_equal(mp_dxgi_vsync_update(&v, 100, 0), 0);
    assert_int_equal(mp_dxgi_vsync_update(&v, 104, REFRESH_144 * 4), 2);
    mp_dxgi_vsync_reset(&v);
    assert_false(v.duration_qpc);
    assert_int_equal(v.nominal_duration_qpc, REFRESH_144);

    mp_dxgi_vsync_set_nominal(&v, REFRESH_120);
    assert_int_equal(v.nominal_duration_qpc, REFRESH_120);

    // The variable-refresh mode is display state, not sample history: it has
    // to survive the resets the context does on every engage/disengage.
    mp_dxgi_vsync_set_variable(&v, true);
    mp_dxgi_vsync_reset(&v);
    assert_true(v.variable_refresh);
    assert_int_equal(v.nominal_duration_qpc, REFRESH_120);
}

static void test_deadline_projects_stale_candidate(void)
{
    struct mp_dxgi_deadline d = {0};
    int skipped = -1;

    assert_int_equal(mp_dxgi_deadline_update(&d, 10, 1000, 900, 100, 6,
                                             &skipped), 1000);
    assert_int_equal(skipped, 0);

    // DXGI freezes at the first SyncQPCTime while local presents continue.
    // The result must remain a strictly one-slot cadence, never 2x/0x.
    assert_int_equal(mp_dxgi_deadline_update(&d, 11, 1000, 1010, 100, 6,
                                             &skipped), 1100);
    assert_int_equal(skipped, 0);
    assert_int_equal(mp_dxgi_deadline_update(&d, 12, 1000, 1110, 100, 6,
                                             &skipped), 1200);
    assert_int_equal(skipped, 0);
}

static void test_deadline_without_dxgi_candidate(void)
{
    struct mp_dxgi_deadline d = {0};
    int skipped = -1;

    // With no DXGI phase at all, anchor at the configured queue depth and
    // continue the local grid on later presents.
    assert_int_equal(mp_dxgi_deadline_update(&d, 1, 0, 1000, 100, 3,
                                             &skipped), 1300);
    assert_int_equal(skipped, 0);
    assert_int_equal(mp_dxgi_deadline_update(&d, 2, 0, 1100, 100, 3,
                                             &skipped), 1400);
    assert_int_equal(skipped, 0);
}

static void test_deadline_reports_real_submit_stall(void)
{
    struct mp_dxgi_deadline d = {0};
    int skipped = -1;

    assert_int_equal(mp_dxgi_deadline_update(&d, 1, 1000, 900, 100, 3,
                                             &skipped), 1000);
    // The next submission missed the 1100/1200/1300 slots. The first usable
    // display point is 1400, so the three unfilled slots are explicit.
    assert_int_equal(mp_dxgi_deadline_update(&d, 2, 0, 1350, 100, 3,
                                             &skipped), 1400);
    assert_int_equal(skipped, 3);
}

static void test_deadline_reset_and_serial_gap(void)
{
    struct mp_dxgi_deadline d = {0};
    int skipped = -1;

    assert_int_equal(mp_dxgi_deadline_update(&d, 20, 1000, 900, 100, 3,
                                             &skipped), 1000);
    // Two local presents since the previous query means two expected slots,
    // not one skipped slot.
    assert_int_equal(mp_dxgi_deadline_update(&d, 22, 1000, 1110, 100, 3,
                                             &skipped), 1200);
    assert_int_equal(skipped, 0);

    mp_dxgi_deadline_reset(&d);
    assert_false(d.valid);
    assert_int_equal(mp_dxgi_deadline_update(&d, 1, 500, 450, 100, 3,
                                             &skipped), 500);
    assert_int_equal(skipped, 0);
}

int main(void)
{
    test_seed_and_ema();
    test_outlier_rejected();
    test_relock_on_rate_change();
    test_aliased_seed_rejected();
    test_variable_refresh_skips_alias_check();
    test_backwards_reset();
    test_reset_keeps_nominal();
    test_deadline_projects_stale_candidate();
    test_deadline_without_dxgi_candidate();
    test_deadline_reports_real_submit_stall();
    test_deadline_reset_and_serial_gap();
    return 0;
}
