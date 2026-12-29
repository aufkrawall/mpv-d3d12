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

// The pacer tests drive a synthetic QPC. Unless a case is about the restart
// horizon itself they use a 12-slot break threshold, which is what
// mp_d3d12_vrr_pacer_restart_qpc() yields for a 120 Hz declared grid.
#define TEST_RESTART_SLOTS 12
static int64_t pace(struct mp_d3d12_vrr_pacer *p, int64_t now, double slot)
{
    return mp_d3d12_vrr_pacer_slot(p, now, slot,
                                   (int64_t) (TEST_RESTART_SLOTS * slot), 0);
}

// The flagship case: 60 fps video on a 48-144 Hz VRR panel. The panel will
// not double an in-range rate by itself, so mpv must present every frame
// twice and declare 120 Hz, otherwise the display runs at 60 Hz deep in the
// VRR flicker region.
//
// The multiple is the smallest one that clears every floor, the widest of
// which is MP_D3D12_VRR_FLOOR_RATIO x the refresh rate - the bound below
// which the panel runs its own LFC and the declared grid stops being the
// refresh grid.
static void test_multiple_selection(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_YES,
        .focus_only = true,
        .capable = true,
        .focused = true,
        .display_synced = true,
        .video_rate = 60,
        .display_rate = 144,
    };
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // 60 fps on 144: auto engages (2.4 is genuinely non-uniform), and the
    // target follows the yes-mode rule. auto needs a stated adaptive-sync
    // range, which a 48-144 panel provides.
    in.mode = VRR_MODE_AUTO;
    in.vrr_floor = 48;
    in.vrr_source = MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC;
    in.min_rate = 0;
    in.video_rate = 60;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);
    in.mode = VRR_MODE_YES;
    in.vrr_floor = 0;   // back to the no-statement (guess-the-floor) case
    in.vrr_source = MP_EDID_VRR_SOURCE_NONE;

    // 24 fps content: doubling would declare 48 Hz, which is exactly the VRR
    // floor of a typical 144 Hz panel - the panel would sit on its own LFC
    // boundary. 3x clears it.
    in.video_rate = 24;
    assert_float_equal(mp_d3d12_vrr_target(&in), 72.0, 0.001);

    // The same reasoning scales with the panel: a 240 Hz display can have a
    // floor as high as 120 Hz, so 24 fps needs 5x there. It does not run away
    // with the present rate either - 5x is the smallest multiple that clears
    // the bound, not the largest that fits (which would be 9x / 216 Hz).
    in.display_rate = 240;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);
    in.display_rate = 144;

    // Very low content rates need a correspondingly high multiple.
    in.video_rate = 15;
    assert_float_equal(mp_d3d12_vrr_target(&in), 75.0, 0.001);

    // 30 fps on a 165 Hz panel: 3x, not the doubled 60 Hz that would sit
    // below the floor of a panel that wide.
    in.video_rate = 30;
    in.display_rate = 165;
    assert_float_equal(mp_d3d12_vrr_target(&in), 90.0, 0.001);
    in.display_rate = 144;

    // An explicit floor raises the multiple further: 90 Hz from 24 fps needs
    // 4x, above the 3x the VRR-floor rule already asked for.
    in.video_rate = 24;
    in.min_rate = 90;
    assert_float_equal(mp_d3d12_vrr_target(&in), 96.0, 0.001);
    in.min_rate = 0;

    // The refresh-rate cap wins over every floor: content above half the
    // refresh rate cannot be doubled, so it is presented once per frame even
    // though that is below the VRR-floor bound. A rate the panel cannot scan
    // is not a usable target.
    in.video_rate = 100;
    assert_float_equal(mp_d3d12_vrr_target(&in), 100.0, 0.001);

    // Content at the refresh rate can never gain from VRR.
    in.video_rate = 144;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
    in.video_rate = 240;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
}

// auto requests managed VRR for every eligible cadence, including exact
// integer ratios. A driver can already put the window onto a variable clock;
// declining the managed path then leaves sync-interval-0 presents without the
// pacer that makes the declared slots real.
static void test_auto_all_eligible_cadences(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_AUTO,
        .capable = true,
        .focused = true,
        .display_synced = true,
        .video_rate = 24,
        .display_rate = 144,     // 6.0 -> exact integer cadence
        .vrr_floor = 48,
        .vrr_source = MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC,
    };
    assert_float_equal(mp_d3d12_vrr_target(&in), 72.0, 0.001);

    // The field case: 60 fps on a 92-240 Hz panel declares 120 Hz instead of
    // declining on the exact 4:1 fixed-mode ratio.
    in.video_rate = 60;
    in.display_rate = 240;
    in.vrr_floor = 92;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // The hard maximum-rate gate still wins: VRR cannot create headroom for
    // content already at the panel's refresh rate.
    in.video_rate = 59.94;
    in.display_rate = 60;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);

    // An explicit floor still raises the selected multiple.
    in.video_rate = 24;
    in.display_rate = 144;
    in.vrr_floor = 48;
    in.min_rate = 90;
    assert_float_equal(mp_d3d12_vrr_target(&in), 96.0, 0.001);
    in.min_rate = 0;

    // yes and auto select the same target; auto differs by verifying the
    // physical display and reverting if it does not follow.
    in.mode = VRR_MODE_YES;
    assert_float_equal(mp_d3d12_vrr_target(&in), 72.0, 0.001);
}

// auto may only tear-present where the display states an adaptive-sync range
// in its EDID. Before the first present there is no other evidence that the
// panel follows a declared rate, and sync interval 0 plus ALLOW_TEARING is
// genuine tearing on a fixed-rate display until the confirmation window
// expires. A numeric range alone is not evidence: the base block's
// range-limits descriptor states the *mode* range, which fixed-refresh
// panels carry too. A display that states its range only in an unparsed
// DisplayID 2.0 Adaptive-Sync block is refused as well, and the refusal log
// directs those users to --d3d12-vrr=yes (the explicit override for
// VRR-capable setups whose range does not reach mpv in parseable form).
static void test_auto_requires_adaptive_sync_source(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_AUTO,
        .capable = true,
        .focused = true,
        .display_synced = true,
        .video_rate = 60,
        .display_rate = 144,
    };
    // No statement at all: auto stays on the synchronized grid.
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);

    // The base block's range-limits fallback: a numeric floor without an
    // adaptive-sync source is not evidence, and auto refuses.
    in.vrr_floor = 48;
    in.vrr_source = MP_EDID_VRR_SOURCE_RANGE_LIMITS;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);

    // Same for a range the monitor states only in an unparsed DisplayID 2.0
    // Adaptive-Sync block.
    in.vrr_source = MP_EDID_VRR_SOURCE_DISPLAYID;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);

    // yes is the explicit override and never required the statement; the
    // numeric floor still shapes the multiple.
    in.mode = VRR_MODE_YES;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);
    in.vrr_floor = 0;
    in.vrr_source = MP_EDID_VRR_SOURCE_NONE;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // A CTA adaptive-sync statement is what unblocks auto.
    in.mode = VRR_MODE_AUTO;
    in.vrr_floor = 48;
    in.vrr_source = MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // The source without a usable numeric range is not a statement (the
    // win32 backend never packs that combination): auto still refuses.
    in.vrr_floor = 0;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);

    // A stated adaptive-sync range can still leave no legal multiple (60 fps
    // has nothing between a 130 Hz floor and 144 * 0.98 Hz); that declines
    // for the multiple reason, not the missing statement.
    in.vrr_floor = 130;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);

    // `no` never engages, stated range or not.
    in.vrr_floor = 48;
    in.mode = VRR_MODE_NO;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
}

static void test_gates(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_AUTO,
        .focus_only = true,
        .capable = true,
        .focused = true,
        .display_synced = true,
        .video_rate = 60,
        .display_rate = 144,
        .vrr_floor = 48,
        .vrr_source = MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC,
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

    // A minimized swapchain is occluded and cannot sustain the declared
    // presentation cadence, even when focus-only is disabled.
    in.minimized = true;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
    in.minimized = false;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // Mode off.
    in.mode = VRR_MODE_NO;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
}

// A panel that states its variable-refresh range in its EDID replaces the
// half-the-maximum guess with the real floor. Two things follow: the multiple
// can be smaller (the guess deliberately over-estimates), and a narrow-range
// panel - one that cannot do LFC at all, so the guess is simply wrong for it -
// is finally handled correctly.
static void test_stated_vrr_floor(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_YES,
        .capable = true,
        .focused = true,
        .display_synced = true,
        .video_rate = 24,
        .display_rate = 165,
    };

    // Without a stated range the floor is guessed at half the refresh rate,
    // so 24 fps on 165 Hz needs 4x.
    assert_float_equal(mp_d3d12_vrr_target(&in), 96.0, 0.001);

    // The panel actually states 48 Hz, well under the 82.5 Hz guess: 3x
    // clears it with the hysteresis margin, and the panel scans a third less.
    in.vrr_floor = 48;
    assert_float_equal(mp_d3d12_vrr_target(&in), 72.0, 0.001);

    // The margin matters: 2x would be exactly 48 Hz, on the floor.
    in.video_rate = 24;
    in.display_rate = 144;
    assert_float_equal(mp_d3d12_vrr_target(&in), 72.0, 0.001);

    // 60 fps still doubles: the doubling preference is above the floor here.
    in.video_rate = 60;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // A narrow 50-75 Hz panel, the case the guess gets wrong: half of 75 is
    // 37.5, so the guess would have declared 48 Hz - below the panel's floor,
    // where it stops varying its refresh at all. With the stated floor, 24 fps
    // goes to 3x = 72 Hz, inside the range.
    in.video_rate = 24;
    in.display_rate = 75;
    in.vrr_floor = 50;
    assert_float_equal(mp_d3d12_vrr_target(&in), 72.0, 0.001);

    // 25 fps: the margin (52.5 Hz) wants 3x = 75 Hz, which the refresh cap
    // rejects. Dropping to 2x = 50 Hz still satisfies the bare floor, so it
    // is used - preferences yield to the cap, the floor does not.
    in.video_rate = 25;
    assert_float_equal(mp_d3d12_vrr_target(&in), 50.0, 0.001);

    // 40 fps has nothing in range: 1x is under the 50 Hz floor and 2x is over
    // the 73.5 Hz cap. Declining is the answer, not a rate outside the panel's
    // range.
    in.video_rate = 40;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);

    // A stated floor never blocks the case the cap already forces to 1x: 120
    // fps on a 48-144 Hz panel presents once per frame, comfortably above 48.
    in.video_rate = 120;
    in.display_rate = 144;
    in.vrr_floor = 48;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // An explicit --d3d12-vrr-min-rate still raises the multiple over the
    // stated floor's own preference.
    in.video_rate = 24;
    in.min_rate = 90;
    assert_float_equal(mp_d3d12_vrr_target(&in), 96.0, 0.001);
}

// Pausing must suspend the declared grid. With no presents arriving, a
// variable-refresh panel falls back to self-refreshing at its own floor and
// takes the desktop's refresh rate down with it, for as long as the video
// stays paused.
static void test_pause_gate(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_YES,
        .capable = true,
        .focused = true,
        .display_synced = true,
        .video_rate = 60,
        .display_rate = 144,
    };
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    in.paused = true;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);

    // ...and it is only a suspension: resuming re-declares the same rate.
    in.paused = false;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);
}

// Suspending managed VRR does not hold a paused panel off its floor - driver
// windowed VRR follows Present(1) as well - so a paused window keeps
// re-presenting on every refresh. The gate decides when that is wanted and,
// above all, when it would not be paced by the display.
static void test_pause_refresh_gate(void)
{
    struct mp_d3d12_pause_refresh_input in = {
        .mode = PAUSE_REFRESH_AUTO,
        .sync_interval = 1,
        .window = true,
        .focused = true,
        .vrr_min_hz = 48,
        .vrr_max_hz = 144,
        .vrr_source = MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC,
    };
    // The default: a focused window on a panel that declares CTA adaptive-sync.
    assert_true(mp_d3d12_pause_refresh(&in));

    // Base-block range limits alone are carried by fixed-refresh displays too
    // and must NOT keep a paused GPU re-presenting every refresh in auto mode.
    in.vrr_source = MP_EDID_VRR_SOURCE_RANGE_LIMITS;
    assert_false(mp_d3d12_pause_refresh(&in));
    in.vrr_source = MP_EDID_VRR_SOURCE_NONE;
    assert_false(mp_d3d12_pause_refresh(&in));

    // DisplayID 2.0 Adaptive-Sync proves VRR support even without a parsed
    // numeric floor.
    in.vrr_source = MP_EDID_VRR_SOURCE_DISPLAYID;
    in.vrr_min_hz = in.vrr_max_hz = 0;
    assert_true(mp_d3d12_pause_refresh(&in));

    // Restore CTA adaptive-sync for the remaining range and gate checks.
    in.vrr_source = MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC;
    in.vrr_min_hz = 48;
    in.vrr_max_hz = 144;

    // Windowed driver VRR follows the foreground application; an unfocused
    // mpv does not own the panel's refresh rate.
    in.focused = false;
    assert_false(mp_d3d12_pause_refresh(&in));
    in.focused = true;

    // No stated range (a fixed-refresh panel, or one that only states it
    // somewhere mpv does not parse) is left to an explicit yes.
    in.vrr_min_hz = in.vrr_max_hz = 0;
    assert_false(mp_d3d12_pause_refresh(&in));
    in.mode = PAUSE_REFRESH_YES;
    assert_true(mp_d3d12_pause_refresh(&in));
    in.mode = PAUSE_REFRESH_AUTO;

    // An inverted or non-finite range is a mis-parse, not a VRR panel.
    in.vrr_min_hz = 144;
    in.vrr_max_hz = 48;
    assert_false(mp_d3d12_pause_refresh(&in));
    in.vrr_min_hz = NAN;
    in.vrr_max_hz = 144;
    assert_false(mp_d3d12_pause_refresh(&in));
    in.vrr_min_hz = 48;

    // A composition swapchain has no window whose focus or monitor is known.
    in.window = false;
    assert_false(mp_d3d12_pause_refresh(&in));
    in.window = true;

    // Hard gates, which yes does not override either: a sync-interval-0
    // present does not wait for a refresh, so re-presents would free-run;
    // a minimized window shows nothing.
    for (int mode = PAUSE_REFRESH_YES; mode <= PAUSE_REFRESH_AUTO; mode++) {
        in.mode = mode;
        assert_true(mp_d3d12_pause_refresh(&in));
        in.sync_interval = 0;
        assert_false(mp_d3d12_pause_refresh(&in));
        in.sync_interval = 2;
        assert_true(mp_d3d12_pause_refresh(&in));
        in.sync_interval = 1;
        in.minimized = true;
        assert_false(mp_d3d12_pause_refresh(&in));
        in.minimized = false;
    }

    // yes ignores focus and the range; no wins over everything.
    in.mode = PAUSE_REFRESH_YES;
    in.focused = false;
    in.window = false;
    assert_true(mp_d3d12_pause_refresh(&in));
    in.mode = PAUSE_REFRESH_NO;
    in.focused = in.window = true;
    assert_false(mp_d3d12_pause_refresh(&in));
}

// The busy-wait margin has to cover the *worst* recent timer wake-up, because
// a wake-up later than the margin lands the present past its slot - which is
// the jitter the spin exists to remove - while an oversized margin only costs
// CPU. It must still come back down.
static void test_spin_margin(void)
{
    struct mp_d3d12_vrr_spin st = {0};
    const int64_t lo = 100, hi = 10000;

    // It rises to the observed overshoot immediately.
    assert_int_equal(mp_d3d12_vrr_spin_update(&st, 4000, lo, hi), 4000);
    // A shorter wake-up does not pull it down in one step.
    assert_true(mp_d3d12_vrr_spin_update(&st, 200, lo, hi) > 3000);
    // A longer one raises it at once.
    assert_int_equal(mp_d3d12_vrr_spin_update(&st, 8000, lo, hi), 8000);

    // Both ends are clamped: a huge outlier cannot make the pacer spin for a
    // whole slot, and a perfect timer still leaves a floor of spin.
    assert_int_equal(mp_d3d12_vrr_spin_update(&st, 1000000, lo, hi), hi);
    for (int i = 0; i < 10000; i++)
        mp_d3d12_vrr_spin_update(&st, 0, lo, hi);
    assert_int_equal(st.margin, lo);

    // A slot too short for the nominal bound collapses the range instead of
    // inverting it.
    struct mp_d3d12_vrr_spin tight = {0};
    assert_int_equal(mp_d3d12_vrr_spin_update(&tight, 5000, 100, 50), 100);
}

static void test_confirmation(void)
{
    // The panel follows at the declared rate. The target is always below the
    // panel's nominal rate, so this case is never ambiguous.
    assert_true(mp_d3d12_vrr_confirmed(119.9, 120.0, 144.0));
    assert_true(mp_d3d12_vrr_confirmed(120.0, 120.0, 240.0));
    assert_true(mp_d3d12_vrr_confirmed(48.0, 48.0, 144.0));

    // Driver LFC: the panel repeats frames below its VRR floor. 96 Hz is not
    // a rate a 144 Hz panel produces on its own, so it is evidence.
    assert_true(mp_d3d12_vrr_confirmed(96.0, 48.0, 144.0));

    // The panel ignores us and stays at its maximum: not following.
    assert_false(mp_d3d12_vrr_confirmed(144.0, 120.0, 144.0));
    assert_false(mp_d3d12_vrr_confirmed(240.0, 120.0, 240.0));

    // 144 Hz is 3x a 48 Hz target, but it is also exactly what a display
    // that ignores us produces. Without the nominal rate the multiple rule
    // has to accept it; with it, an LFC multiple sitting on the panel's own
    // rate is no evidence at all. auto now reaches this at every eligible
    // cadence, so rejecting a nominal-rate multiple is what keeps its
    // aggressive engagement safe on a display that ignores tearing presents.
    assert_false(mp_d3d12_vrr_confirmed(144.0, 48.0, 144.0));
    assert_true(mp_d3d12_vrr_confirmed(144.0, 48.0, 165.0));
    assert_true(mp_d3d12_vrr_confirmed(144.0, 48.0, 0));

    // Marginal refusal just above the target must not count as following.
    assert_false(mp_d3d12_vrr_confirmed(144.0, 139.0, 144.0));
    // 3 x 47 fps is the highest target, and within the tolerance of 144 Hz.
    assert_false(mp_d3d12_vrr_confirmed(144.0, 141.0, 144.0));
    assert_true(mp_d3d12_vrr_confirmed(141.1, 141.0, 144.0));

    // Invalid inputs.
    assert_false(mp_d3d12_vrr_confirmed(0, 120.0, 144.0));
    assert_false(mp_d3d12_vrr_confirmed(120.0, 0, 144.0));
}

// Feed `num` windows of a clock that runs at `hz`, on a 10 MHz QPC.
static void feed(struct mp_d3d12_vrr_evidence *ev, uint32_t *count, int64_t *qpc,
                 double hz, int num, double target, double nominal)
{
    int64_t start = *qpc;
    for (int n = 1; num > 0; n++) {
        ++*count;
        *qpc = start + llrint(n * 1e7 / hz);
        num -= mp_d3d12_vrr_evidence_update(ev, *count, *qpc, 10000000, target,
                                            nominal);
    }
}

static void test_evidence(void)
{
    struct mp_d3d12_vrr_evidence ev = {0};
    uint32_t count = UINT32_MAX - 50; // wraps around in the first window
    int64_t qpc = 12345678;

    // The declared rate
    feed(&ev, &count, &qpc, 120, 1, 120, 144);
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_NONE);
    feed(&ev, &count, &qpc, 120, 1, 120, 144);
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_FOLLOWS);
    assert_float_equal(ev.rate, 120, 0.1);

    // Too few presents to get there. Only a variable refresh rate does this.
    ev = (struct mp_d3d12_vrr_evidence){0};
    feed(&ev, &count, &qpc, 97, 2, 120, 144);
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_FOLLOWS);

    // The nominal rate, also if it is a multiple of the target or close to it
    const double targets[] = {120, 72, 48, 141, 0};
    for (int n = 0; n < MP_ARRAY_SIZE(targets); n++) {
        ev = (struct mp_d3d12_vrr_evidence){0};
        feed(&ev, &count, &qpc, 143.86, 2, targets[n], 144);
        assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_NONE);
        feed(&ev, &count, &qpc, 143.86, 1, targets[n], 144);
        assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_IGNORES);
    }

    // A display that needs a while to switch
    feed(&ev, &count, &qpc, 110, 1, 120, 144);
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_NONE);
    feed(&ev, &count, &qpc, 119, 1, 120, 144);
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_FOLLOWS);

    // Lost counters don't end up in a window, and don't undo what is known.
    mp_d3d12_vrr_evidence_break(&ev);
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_FOLLOWS);
    count = 1;
    qpc += 100000000;
    feed(&ev, &count, &qpc, 120, 1, 120, 144);
    assert_float_equal(ev.rate, 120, 0.1);
    // They went backwards.
    count = 1;
    feed(&ev, &count, &qpc, 120, 1, 120, 144);
    assert_float_equal(ev.rate, 120, 0.1);

    // Nothing is known about the display, except that it does what it should.
    ev = (struct mp_d3d12_vrr_evidence){0};
    feed(&ev, &count, &qpc, 97, 5, 120, 0);
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_NONE);
    feed(&ev, &count, &qpc, 120, 2, 120, 0);
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_FOLLOWS);

    // Not possible
    ev = (struct mp_d3d12_vrr_evidence){0};
    feed(&ev, &count, &qpc, 300, 5, 120, 144);
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_NONE);

    // No or frozen statistics
    ev = (struct mp_d3d12_vrr_evidence){0};
    for (int n = 0; n < 1000; n++) {
        assert_false(mp_d3d12_vrr_evidence_update(&ev, 0, 0, 10000000, 120, 144));
        assert_false(mp_d3d12_vrr_evidence_update(&ev, 7, 1000, 10000000, 120, 144));
    }
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_NONE);

    // Samples where one of both is off by a refresh, on the slowest display that
    // makes sense.
    ev = (struct mp_d3d12_vrr_evidence){0};
    count = 1;
    qpc = 1000;
    for (int n = 0; n < 2000; n++) {
        count++;
        qpc += llrint(1e7 / 60);
        int64_t off = n % 3 == 0 ? llrint(1e7 / 60) : 0;
        mp_d3d12_vrr_evidence_update(&ev, count, qpc - off, 10000000, 0, 60);
        assert_true(mp_d3d12_vrr_evidence_verdict(&ev) != VRR_VERDICT_FOLLOWS);
    }
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_IGNORES);
}

// Median rate of the vertical blanks of a display that refreshes at `hz`, as seen by a
// thread that misses `missed` percent of them and is up to `late` seconds late.
static double measure_vblanks(double hz, int missed, double late, uint32_t seed)
{
    struct mp_d3d12_vrr_intervals iv = {0};
    double last = 0, rate = 0;
    for (int n = 1; !rate; n++) {
        assert_true(n < 1000);
        seed = seed * 1664525u + 1013904223u;
        if ((seed >> 16) % 100 < missed)
            continue;
        seed = seed * 1664525u + 1013904223u;
        double now = n / hz + late * (seed >> 16) / 65536;
        rate = mp_d3d12_vrr_intervals_add(&iv, now - last);
        last = now;
    }
    assert_int_equal(iv.num, 0);
    return rate;
}

static void test_vblank_intervals(void)
{
    // Measured on a real 144 Hz display: 6.945 ms if it ignores the presents, and 8.33
    // ms if it follows them at 120 Hz, both with little jitter.
    for (int seed = 1; seed <= 200; seed++) {
        for (int missed = 0; missed <= 30; missed += 10) {
            // Missed ones make it a bit slower (2 % at worst here). It must not be so
            // much that a fixed refresh rate looks like a variable one.
            const double rates[] = {143.963, 120, 72};
            for (int n = 0; n < MP_ARRAY_SIZE(rates); n++) {
                assert_float_equal(measure_vblanks(rates[n], missed, 0.0002, seed),
                                   rates[n], MP_D3D12_VRR_NOMINAL_TOLERANCE * rates[n]);
            }
        }
    }

    struct mp_d3d12_vrr_evidence ev = {0};
    for (int n = 0; n < 3; n++)
        mp_d3d12_vrr_evidence_window(&ev, 143.98, 120, 143.963);
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_IGNORES);
    for (int n = 0; n < 2; n++)
        mp_d3d12_vrr_evidence_window(&ev, 119.8, 120, 143.963);
    assert_int_equal(mp_d3d12_vrr_evidence_verdict(&ev), VRR_VERDICT_FOLLOWS);

    // Nonsense is not counted, and a very fast display does not overflow anything.
    struct mp_d3d12_vrr_intervals iv = {0};
    assert_true(mp_d3d12_vrr_intervals_add(&iv, 0) == 0);
    assert_true(mp_d3d12_vrr_intervals_add(&iv, NAN) == 0);
    assert_int_equal(iv.num, 0);
    double rate = 0;
    for (int n = 0; n < 1001 && !rate; n++)
        rate = mp_d3d12_vrr_intervals_add(&iv, 0.0005);
    assert_float_equal(rate, 2000, 0.01);
}

// The failed-signature block is per monitor: an A->B->A oscillation must not
// grant a fresh bounded attempt on every visit (the single-slot design was
// defeatable exactly that way). Rate/focus changes on the blocked monitor
// itself remain the fresh-attempt permit.
static void test_blocked_set(void)
{
    struct mp_d3d12_vrr_blocked_set set = {0};

    // Empty set: nothing is blocked, for known and unknown identities.
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 1, 144, true));
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 0, 144, true));

    // A failure on monitor 1 blocks that monitor's signature only.
    mp_d3d12_vrr_block(&set, 1, 144, true, 0);
    assert_true(mp_d3d12_vrr_retry_blocked(&set, 1, 144.2, true));
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 1, 144, false)); // focus
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 1, 120, true));  // rate
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 2, 144, true)); // monitor

    // A->B->A: B's failure must not overwrite A's block. This is the
    // regression test for the single-slot design, where visiting B cleared
    // the only slot and A got a fresh attempt on every return.
    mp_d3d12_vrr_block(&set, 2, 144, true, 0);
    assert_true(mp_d3d12_vrr_retry_blocked(&set, 1, 144, true));
    assert_true(mp_d3d12_vrr_retry_blocked(&set, 2, 144, true));
    mp_d3d12_vrr_block(&set, 1, 144, true, 0); // A fails again on a revisit
    assert_true(mp_d3d12_vrr_retry_blocked(&set, 1, 144, true));
    assert_true(mp_d3d12_vrr_retry_blocked(&set, 2, 144, true));

    // A rate change on the blocked monitor permits one fresh attempt: the
    // entry is cleared (clear_monitor), so returning to the old rate without
    // an intervening attempt does not re-block by itself...
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 1, 120, true));
    mp_d3d12_vrr_blocked_clear_monitor(&set, 1);
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 1, 144, true));
    assert_true(mp_d3d12_vrr_retry_blocked(&set, 2, 144, true)); // B untouched
    // ...and a failure at the new rate re-blocks that signature.
    mp_d3d12_vrr_block(&set, 1, 120, true, 0);
    assert_true(mp_d3d12_vrr_retry_blocked(&set, 1, 120, true));
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 1, 144, true));

    // Focus change behaves the same way.
    mp_d3d12_vrr_block(&set, 3, 144, true, 0);
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 3, 144, false));
    mp_d3d12_vrr_blocked_clear_monitor(&set, 3);
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 3, 144, true));

    // Unknown identity: any matching entry blocks (conservative), including
    // the dedicated unknown slot; a non-matching signature does not.
    struct mp_d3d12_vrr_blocked_set set2 = {0};
    mp_d3d12_vrr_block(&set2, 0, 144, true, 0); // failure with no identity
    assert_true(mp_d3d12_vrr_retry_blocked(&set2, 0, 144, true));
    assert_true(mp_d3d12_vrr_retry_blocked(&set2, 1, 144, true));
    assert_false(mp_d3d12_vrr_retry_blocked(&set2, 0, 120, true));
    assert_false(mp_d3d12_vrr_retry_blocked(&set2, 1, 144, false));
    mp_d3d12_vrr_block(&set2, 5, 120, false, 0);
    assert_true(mp_d3d12_vrr_retry_blocked(&set2, 0, 120, false));
    assert_true(mp_d3d12_vrr_retry_blocked(&set2, 5, 120, false));
    // Out-of-range ids behave like unknown.
    assert_true(mp_d3d12_vrr_retry_blocked(&set2, 99, 120, false));

    // A non-finite current rate matches nothing (the engagement gate fails
    // closed on it separately).
    assert_false(mp_d3d12_vrr_retry_blocked(&set2, 1, NAN, true));

    // Clearing everything re-opens all signatures (explicit off/on cycle or
    // switch to forced mode).
    mp_d3d12_vrr_blocked_clear(&set2);
    assert_false(mp_d3d12_vrr_retry_blocked(&set2, 0, 144, true));
    assert_false(mp_d3d12_vrr_retry_blocked(&set2, 5, 120, false));
}

// What kept the display from following may go away without any event, so it is tried again.
static void test_timed_retry(void)
{
    const int64_t s = INT64_C(1000000000);
    struct mp_d3d12_vrr_blocked_set set = {0};
    int64_t now = 5 * s;
    assert_false(mp_d3d12_vrr_retry_due(&set, 1, 144, true, now)); // not blocked

    // Each failure doubles the time, up to the limit
    static const int seconds[] = {10, 20, 40, 80, 160, 320, 600, 600};
    for (int i = 0; i < MP_ARRAY_SIZE(seconds); i++) {
        int64_t delay = mp_d3d12_vrr_block(&set, 1, 144, true, now);
        assert_true(delay == seconds[i] * s);
        assert_true(mp_d3d12_vrr_retry_blocked(&set, 1, 144, true));
        assert_false(mp_d3d12_vrr_retry_due(&set, 1, 144, true, now + delay - 1));
        now += delay;
        assert_true(mp_d3d12_vrr_retry_due(&set, 1, 144, true, now));
        // Only for the signature that failed
        assert_false(mp_d3d12_vrr_retry_due(&set, 1, 120, true, now));
        assert_false(mp_d3d12_vrr_retry_due(&set, 2, 144, true, now));

        mp_d3d12_vrr_blocked_reopen(&set, 1, 144, true);
        assert_false(mp_d3d12_vrr_retry_blocked(&set, 1, 144, true));
        assert_false(mp_d3d12_vrr_retry_due(&set, 1, 144, true, now));
        // The gate runs on each frame of the attempt; it must not reset the count
        mp_d3d12_vrr_blocked_transition(&set, 1, 144.2, true);
    }

    // Many failures don't overflow
    for (int i = 0; i < 100; i++)
        assert_true(mp_d3d12_vrr_block(&set, 1, 144, true, now) == 600 * s);

    // Losing the focus permits a fresh attempt, and starts over
    mp_d3d12_vrr_blocked_transition(&set, 1, 144, false);
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 1, 144, true));
    assert_true(mp_d3d12_vrr_block(&set, 1, 144, true, now) == 10 * s);
    // So does another rate, also without a transition in between
    assert_true(mp_d3d12_vrr_block(&set, 1, 144, true, now) == 20 * s);
    assert_true(mp_d3d12_vrr_block(&set, 1, 120, true, now) == 10 * s);
    // And a success
    mp_d3d12_vrr_blocked_clear_monitor(&set, 1);
    assert_true(mp_d3d12_vrr_block(&set, 1, 120, true, now) == 10 * s);

    // If a failure without identity blocks it as well, both have to be due
    mp_d3d12_vrr_block(&set, 0, 120, true, now + 5 * s);
    assert_false(mp_d3d12_vrr_retry_due(&set, 1, 120, true, now + 10 * s));
    assert_true(mp_d3d12_vrr_retry_due(&set, 1, 120, true, now + 15 * s));
    mp_d3d12_vrr_blocked_reopen(&set, 1, 120, true);
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 1, 120, true));

    // Unknown identity: all matching entries, but no others
    mp_d3d12_vrr_blocked_clear(&set);
    mp_d3d12_vrr_block(&set, 1, 144, true, now);
    mp_d3d12_vrr_block(&set, 16, 144, true, now + s);
    mp_d3d12_vrr_block(&set, 3, 60, true, now);
    assert_false(mp_d3d12_vrr_retry_due(&set, 0, 144, true, now + 10 * s));
    assert_true(mp_d3d12_vrr_retry_due(&set, 0, 144, true, now + 11 * s));
    mp_d3d12_vrr_blocked_reopen(&set, 0, 144, true);
    assert_false(mp_d3d12_vrr_retry_blocked(&set, 0, 144, true));
    assert_true(mp_d3d12_vrr_retry_blocked(&set, 3, 60, true));
}

static void test_retry_clear_allowed(void)
{
    assert_false(mp_d3d12_vrr_retry_clear_allowed(NAN));
    assert_false(mp_d3d12_vrr_retry_clear_allowed(0));
    assert_false(mp_d3d12_vrr_retry_clear_allowed(-1));
    assert_true(mp_d3d12_vrr_retry_clear_allowed(144));
}

// Engagement must not carry over between monitors: a different monitor
// identity while active invalidates everything (the new panel was never
// verified), exactly like a physical rate change invalidates the multiple.
static void test_display_changed(void)
{
    // Same monitor, stable rate: no change.
    assert_false(mp_d3d12_vrr_display_changed(144, 144, 1, 1));
    assert_false(mp_d3d12_vrr_display_changed(144, 144.4, 1, 1));
    // Rate moved past the 0.5 Hz threshold: changed (the pre-existing rule).
    assert_true(mp_d3d12_vrr_display_changed(144, 144.5, 1, 1));
    assert_true(mp_d3d12_vrr_display_changed(144, 120, 1, 1));
    // Unknown rates are not a change, as before.
    assert_false(mp_d3d12_vrr_display_changed(144, 0, 1, 1));
    assert_false(mp_d3d12_vrr_display_changed(0, 144, 1, 1));
    assert_false(mp_d3d12_vrr_display_changed(NAN, 144, 1, 1));

    // Two same-rate monitors: moving between them is a change even though
    // the rate is identical - the second panel was never verified.
    assert_true(mp_d3d12_vrr_display_changed(144, 144, 1, 2));
    assert_true(mp_d3d12_vrr_display_changed(144, 144, 2, 1));
    // Identity appearing or disappearing mid-engagement is a change
    // (fail-closed); both unknown is not.
    assert_true(mp_d3d12_vrr_display_changed(144, 144, 1, 0));
    assert_true(mp_d3d12_vrr_display_changed(144, 144, 0, 1));
    assert_false(mp_d3d12_vrr_display_changed(144, 144, 0, 0));
}

static void test_fixed_fallback_divisor(void)
{
    // A failed 100/120 Hz managed target on a 240 Hz panel retains a
    // synchronized 120 Hz logical grid while Present stays at interval 1.
    assert_int_equal(mp_d3d12_vrr_fixed_divisor(100.0, 240.0), 2);
    assert_int_equal(mp_d3d12_vrr_fixed_divisor(120.0, 240.0), 2);

    // Exact 24 -> 48 on a 144 Hz panel can use every third physical vblank.
    assert_int_equal(mp_d3d12_vrr_fixed_divisor(48.0, 144.0), 3);

    // Never choose a divisor whose grid would be slower than the attempted
    // target, and leave invalid/non-reducing inputs unchanged.
    assert_int_equal(mp_d3d12_vrr_fixed_divisor(92.0, 240.0), 2);
    assert_int_equal(mp_d3d12_vrr_fixed_divisor(100.0, 144.0), 1);
    assert_int_equal(mp_d3d12_vrr_fixed_divisor(0, 240.0), 1);
    assert_int_equal(mp_d3d12_vrr_fixed_divisor(240.0, 240.0), 1);
    assert_int_equal(mp_d3d12_vrr_fixed_divisor(NAN, 240.0), 1);
    assert_int_equal(mp_d3d12_vrr_fixed_divisor(120.0, INFINITY), 1);

    // Expose the whole-vblank grid where a divisor > 1 fits. When no reduced
    // whole-vblank divisor fits (divisor == 1), return 0 so playback returns
    // to the native physical display grid with regular interpolation instead
    // of pacing Present(1) at a non-divisor rate with pulldown judder.
    assert_float_equal(mp_d3d12_vrr_fixed_rate(100.0, 240.0), 120.0, 0.001);
    assert_float_equal(mp_d3d12_vrr_fixed_rate(72.0, 144.0), 72.0, 0.001);
    assert_float_equal(mp_d3d12_vrr_fixed_rate(48.0, 144.0), 48.0, 0.001);
    assert_float_equal(mp_d3d12_vrr_fixed_rate(120.0, 144.0), 0.0, 0.001);
    assert_float_equal(mp_d3d12_vrr_fixed_rate(200.0, 240.0), 0.0, 0.001);
    assert_float_equal(mp_d3d12_vrr_fixed_rate(100.0, 144.0), 0.0, 0.001);
    assert_float_equal(mp_d3d12_vrr_fixed_rate(0, 240.0), 0, 0.001);
    assert_float_equal(mp_d3d12_vrr_fixed_rate(240.0, 240.0), 0, 0.001);
    assert_float_equal(mp_d3d12_vrr_fixed_rate(NAN, 240.0), 0, 0.001);
    assert_float_equal(mp_d3d12_vrr_fixed_rate(120.0, INFINITY), 0, 0.001);
}

static void test_min_rate_overflow(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_YES,
        .capable = true,
        .focused = true,
        .display_synced = true,
        .video_rate = 24,
        .display_rate = 144,
    };

    // An absurd --d3d12-vrr-min-rate must clamp to the refresh cap and take
    // the largest whole multiple that fits, not overflow the integer
    // conversion (a wrapped value silently engaged at the bare video rate).
    in.min_rate = 1e18;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // The cap is a hard constraint even under the overflow clamp: 5x24 = 120
    // fits below 0.98 * 144 = 141.12, and the stated floor is cleared.
    in.vrr_floor = 48;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);

    // A floor the clamped multiple cannot reach still declines.
    in.vrr_floor = 130;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
}

static void test_rate_filter(void)
{
    struct mp_d3d12_vrr_rate_filter st = {0};

    // Repeated presents of one real frame are one sample, even if a caller
    // accidentally supplies a different duration for the repeat.
    assert_float_equal(mp_d3d12_vrr_rate_update(&st, 1, 1.0 / 24.0),
                       0.0, 0.001);
    assert_float_equal(mp_d3d12_vrr_rate_update(&st, 1, 1.0 / 100.0),
                       0.0, 0.001);
    assert_int_equal(st.num_samples, 1);

    // Fill a stable 24 fps window. A new 100 fps cadence does not publish the
    // mixed-window averages: the old rate remains until the window contains
    // only the new cadence and that estimate stays stable for three frames.
    for (uint64_t id = 2; id < MP_D3D12_VRR_RATE_WINDOW; id++)
        assert_float_equal(mp_d3d12_vrr_rate_update(&st, id, 1.0 / 24.0),
                           0.0, 0.001);
    assert_float_equal(mp_d3d12_vrr_rate_update(
                           &st, MP_D3D12_VRR_RATE_WINDOW, 1.0 / 24.0),
                       24.0, 0.001);
    for (uint64_t id = 10; id <= 13; id++)
        assert_float_equal(mp_d3d12_vrr_rate_update(&st, id, 1.0 / 100.0),
                           24.0, 0.001);
    for (uint64_t id = 14; id <= 18; id++)
        assert_float_equal(mp_d3d12_vrr_rate_update(&st, id, 1.0 / 100.0),
                           24.0, 0.001);
    assert_float_equal(mp_d3d12_vrr_rate_update(&st, 19, 1.0 / 100.0),
                       100.0, 0.001);

    // One bad PTS duration and invalid metadata do not move the established
    // cadence or produce NaN/Inf downstream.
    assert_float_equal(mp_d3d12_vrr_rate_update(&st, 20, 1.0 / 12.0),
                       100.0, 0.001);
    assert_float_equal(mp_d3d12_vrr_rate_update(&st, 21, NAN),
                       100.0, 0.001);
    assert_float_equal(mp_d3d12_vrr_rate_update(&st, 22, INFINITY),
                       100.0, 0.001);

    // A non-monotonic ID identifies a new timeline and discards the old
    // window rather than blending unrelated playlist/decoder histories.
    assert_float_equal(mp_d3d12_vrr_rate_update(&st, 1, 1.0 / 25.0),
                       0.0, 0.001);
    assert_int_equal(st.num_samples, 1);
}

static void test_all_standard_rates_and_properties(void)
{
    static const double rates[] = {
        24000.0 / 1001.0, 24.0, 25.0, 30000.0 / 1001.0, 30.0,
        48.0, 50.0, 60000.0 / 1001.0, 60.0, 72.0, 90.0,
        100.0, 120000.0 / 1001.0, 120.0, 144.0, 165.0, 200.0,
    };
    static const double expected_240[] = {
        120000.0 / 1001.0, 120.0, 100.0, 120000.0 / 1001.0, 120.0,
        144.0, 100.0, 120000.0 / 1001.0, 120.0, 144.0, 180.0,
        200.0, 120000.0 / 1001.0, 120.0, 144.0, 165.0, 200.0,
    };
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_AUTO,
        .capable = true,
        .focused = true,
        .display_synced = true,
        .display_rate = 240.0,
        .vrr_floor = 92.0,
        .vrr_source = MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC,
    };

    for (size_t n = 0; n < MP_ARRAY_SIZE(rates); n++) {
        in.video_rate = rates[n];
        double target = mp_d3d12_vrr_target(&in);
        assert_float_equal(target, expected_240[n], 0.001);
        assert_true(isfinite(target));
        assert_true(target >= in.video_rate);
        assert_true(target <= MP_D3D12_VRR_MAX_DISPLAY_RATIO *
                              in.display_rate + 0.001);
        assert_true(target >= in.vrr_floor);
        assert_float_equal(target / in.video_rate,
                           round(target / in.video_rate), 0.00001);
    }

    // Sweep arbitrary fractional rates and common panel modes. Every usable
    // answer must be a finite integer multiple inside both hard bounds.
    static const double displays[] = {60, 75, 120, 144, 165, 240, 360};
    for (size_t d = 0; d < MP_ARRAY_SIZE(displays); d++) {
        in.display_rate = displays[d];
        in.vrr_floor = displays[d] * 0.4;
        for (double rate = 1.125; rate < displays[d] * 1.05; rate += 0.125) {
            in.video_rate = rate;
            double target = mp_d3d12_vrr_target(&in);
            if (rate >= MP_D3D12_VRR_MAX_DISPLAY_RATIO * displays[d]) {
                assert_float_equal(target, 0, 0.00001);
                continue;
            }
            if (target <= 0)
                continue; // a narrow VRR range may have no legal multiple
            assert_true(isfinite(target));
            assert_true(target >= rate);
            assert_true(target >= in.vrr_floor);
            assert_true(target <= MP_D3D12_VRR_MAX_DISPLAY_RATIO *
                                  displays[d] + 0.001);
            assert_float_equal(target / rate, round(target / rate), 0.00001);
        }
    }

    // Invalid or corrupt rate metadata always declines safely instead of
    // reaching cadence arithmetic with NaN/Inf.
    in.display_rate = 240;
    in.vrr_floor = 92;
    in.video_rate = NAN;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0, 0.001);
    in.video_rate = INFINITY;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0, 0.001);
    in.video_rate = 60;
    in.display_rate = NAN;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0, 0.001);
    in.display_rate = 240;
    in.vrr_floor = NAN;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0, 0.001);
    in.vrr_floor = 92;
    in.min_rate = INFINITY;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0, 0.001);
    in.min_rate = 0;

    // Negative rates are corrupt metadata too: every input the cadence
    // arithmetic would consume must fail closed, in auto (adaptive-sync
    // statement present) and yes mode alike.
    in.video_rate = -60;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0, 0.001);
    in.video_rate = 60;
    in.display_rate = -240;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0, 0.001);
    in.display_rate = 240;
    in.vrr_floor = -48;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0, 0.001);
    in.vrr_floor = 92;
    in.min_rate = -90;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0, 0.001);
    in.min_rate = 0;
    in.mode = VRR_MODE_YES;
    in.vrr_floor = -48;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0, 0.001);
    in.vrr_floor = 92;
    in.min_rate = -90;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0, 0.001);
    in.min_rate = 0;
    in.mode = VRR_MODE_AUTO;

    assert_false(mp_d3d12_vrr_confirmed(NAN, 120, 240));
    assert_false(mp_d3d12_vrr_confirmed(120, INFINITY, 240));
    assert_false(mp_d3d12_vrr_confirmed(-120, 120, 240));
    assert_false(mp_d3d12_vrr_confirmed(120, -120, 240));
}

// --display-fps-override replaces the reported rate inside the core, so the
// declared grid would never reach the display-sync scheduler: it would place
// its vsync slots on the overridden rate while the pacer presents on the
// declared one. Managed VRR must decline instead of running the video at the
// wrong speed.
static void test_fps_override_gate(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_YES,
        .capable = true,
        .focused = true,
        .display_synced = true,
        .video_rate = 60,
        .display_rate = 144,
    };
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);
    in.fps_override = true;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
    // Not even with an explicit rate floor, which overrides every other
    // heuristic in the decision.
    in.mode = VRR_MODE_AUTO;
    in.vrr_floor = 48;
    in.vrr_source = MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC;
    in.min_rate = 90;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
    in.fps_override = false;
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);
}

// Whether the core places frames on a vsync grid is a mode, but the signal
// reaching the VO is per frame and legitimately goes false for a frame or two
// around a seek. Acting on a single frame cost a full disengage/re-engage
// cycle mid-seek (field log 16-28-37: a seek reset at 15.273 s, "display sync
// is off" at 15.274, re-engaged at 15.282 - present mode switched twice,
// estimator reset, interpolation un- and re-suppressed, two display-rate
// round trips, and a fresh 3 s confirmation window, for an 8 ms transient).
static void test_sync_debounce(void)
{
    struct mp_d3d12_vrr_sync_state st = {0};

    // A display-synced frame answers immediately.
    assert_true(mp_d3d12_vrr_sync_update(&st, 1));

    // A seek-length run of non-display-synced frames does not flip it.
    for (int n = 0; n < MP_D3D12_VRR_UNSYNCED_FRAMES - 1; n++)
        assert_true(mp_d3d12_vrr_sync_update(&st, 0));
    // ...and a single display-synced frame clears the run, so the next burst
    // starts from zero rather than accumulating across seeks.
    assert_true(mp_d3d12_vrr_sync_update(&st, 1));
    for (int n = 0; n < MP_D3D12_VRR_UNSYNCED_FRAMES - 1; n++)
        assert_true(mp_d3d12_vrr_sync_update(&st, 0));

    // A real mode change persists, and then it does flip.
    assert_false(mp_d3d12_vrr_sync_update(&st, 0));
    assert_false(mp_d3d12_vrr_sync_update(&st, 0));

    // "Nothing queued" is not an observation: an out-of-band redraw between
    // frames must neither confirm nor deny the mode.
    for (int n = 0; n < 100; n++)
        assert_false(mp_d3d12_vrr_sync_update(&st, -1));
    assert_true(mp_d3d12_vrr_sync_update(&st, 1));
    for (int n = 0; n < 100; n++)
        assert_true(mp_d3d12_vrr_sync_update(&st, -1));
}

// Managed VRR is a display-sync mechanism. The declared rate only becomes
// real because the scheduler places m whole vsync slots per video frame on
// it; with --video-sync=audio nothing consumes it, the pacer degenerates to a
// no-op (presents already arrive m slots apart), and the declared rate is
// left standing as a display-rate report that is m times the truth.
static void test_display_sync_gate(void)
{
    struct mp_d3d12_vrr_input in = {
        .mode = VRR_MODE_YES,
        .capable = true,
        .focused = true,
        .display_synced = true,
        .video_rate = 60,
        .display_rate = 144,
    };
    assert_float_equal(mp_d3d12_vrr_target(&in), 120.0, 0.001);
    in.display_synced = false;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
    // An explicit rate floor does not buy past it either: without display
    // sync there is no grid for the declared rate to describe.
    in.min_rate = 90;
    assert_float_equal(mp_d3d12_vrr_target(&in), 0.0, 0.001);
}

// The unfilled-slot count the context reports to the display-sync core comes
// from the pacer's grid indices, never from the wall-clock spacing of two
// presents: a late present is deliberately not on its slot's timestamp, so
// the rounded time difference invents a skip as soon as the overrun passes
// half a slot. Each phantom skip costs a vo-delayed and shrinks the interval
// sample vo.c derives from the pair.
static void test_pacer_slot_index(void)
{
    struct mp_d3d12_vrr_pacer p = {0};
    const int64_t slot = 1000;

    assert_int_equal(pace(&p, 0, slot), 0);
    assert_int_equal(p.index, 0);
    // Consecutive on-time presents fill consecutive slots.
    assert_int_equal(pace(&p, 100, slot), 1000);
    assert_int_equal(p.index, 1);
    assert_int_equal(pace(&p, 1100, slot), 2000);
    assert_int_equal(p.index, 2);

    // An overrun of 0.6 slots: the present lands inside slot 3, so nothing
    // went unfilled. The wall-clock difference from slot 2 is 1.6 slots,
    // which rounds to 2 and would have reported one phantom skip.
    assert_int_equal(pace(&p, 3600, slot), 3600);
    assert_int_equal(p.index, 3);

    // A two-and-a-half slot overrun really does leave slots 4 and 5 empty.
    assert_int_equal(pace(&p, 6500, slot), 6500);
    assert_int_equal(p.index, 6);

    // A real break restarts the grid, and the indices restart with it - the
    // caller must drop its previous index instead of differencing across the
    // gap (it raises a timing discontinuity for exactly that reason).
    assert_int_equal(pace(&p, 100000, slot), 100000);
    assert_true(p.jumped);
    assert_int_equal(p.index, 0);
}

// The break threshold is a wall-clock horizon, not a slot count. What it
// measures is a property of the panel: a VRR display self-refreshes at its
// own floor while it waits for a present, so how much *time* has passed is
// what decides whether the grid's phase still means anything. As a slot count
// the same number restarts after 50 ms at a declared 240 Hz but only after
// 250 ms at 48 Hz - throwing away the core's whole vsync sample ring most
// eagerly exactly where the slots are shortest.
static void test_pacer_restart_horizon(void)
{
    const int64_t freq = 10000000;      // 10 MHz QPC
    const int64_t ms100 = freq / 10;

    // The same wall time at every declared rate.
    assert_int_equal(mp_d3d12_vrr_pacer_restart_qpc((double) freq / 120, freq),
                     ms100);
    assert_int_equal(mp_d3d12_vrr_pacer_restart_qpc((double) freq / 240, freq),
                     ms100);
    assert_int_equal(mp_d3d12_vrr_pacer_restart_qpc((double) freq / 48, freq),
                     ms100);

    // ...but never fewer than a few slots, so an absurdly low declared rate
    // cannot re-anchor the grid on a gap of one or two slots.
    double slow = (double) freq / 10;   // 100 ms per slot
    assert_int_equal(mp_d3d12_vrr_pacer_restart_qpc(slow, freq),
                     (int64_t) (MP_D3D12_VRR_PACER_RESTART_MIN_SLOTS * slow));

    // And the threshold is what the pacer actually acts on: a gap one tick
    // short of it is a render overrun that keeps the phase, a gap on it is a
    // break that re-anchors.
    struct mp_d3d12_vrr_pacer p = {0};
    const double slot = 1000;
    const int64_t restart = 10 * (int64_t) slot;
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 0, slot, restart, 0), 0);
    p.jumped = false;
    int64_t late = 1000 + restart - 1;
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, late, slot, restart, 0), late);
    assert_false(p.jumped);
    int64_t broken = p.next + restart;
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, broken, slot, restart, 0),
                     broken);
    assert_true(p.jumped);
    assert_int_equal(p.index, 0);
}

// The pacer turns the declared rate into real present spacing. QPC units;
// the caller is expected to wait until the returned timestamp before
// presenting. These tests model the regimes the render loop can be in:
// keep-up (arrives early, waits for the slot), render-limited (arrives late,
// presents immediately and rejoins the grid) and a real break in playback
// (the grid restarts). Every grid (re)anchor must raise `jumped` so the
// caller can surface a timing discontinuity instead of letting the core diff
// across the gap.
static void test_pacer_grid(void)
{
    struct mp_d3d12_vrr_pacer p = {0};

    // First present anchors the grid immediately and flags the new timeline.
    assert_int_equal(pace(&p, 1000, 5000), 1000);
    assert_true(p.jumped);
    p.jumped = false;

    // Keep-up regime: an early caller waits for the next grid slot; the
    // timeline is continuous, so no discontinuity is flagged.
    assert_int_equal(pace(&p, 3000, 5000), 6000);
    assert_false(p.jumped);
    assert_int_equal(pace(&p, 6000, 5000), 11000);
    assert_int_equal(pace(&p, 6500, 5000), 16000);
    assert_false(p.jumped);

    // Render-limited regime: a caller that arrives past its slot presents
    // immediately - the panel cannot use the missed slot, and holding the
    // frame back would only add latency - and the grid keeps its phase.
    p = (struct mp_d3d12_vrr_pacer){0};
    assert_int_equal(pace(&p, 0, 1000), 0);
    assert_true(p.jumped);
    p.jumped = false;
    assert_int_equal(pace(&p, 1500, 1000), 1500);
    assert_int_equal(pace(&p, 2500, 1000), 2500);
    assert_int_equal(pace(&p, 2600, 1000), 3000);
    assert_false(p.jumped);

    // Overrun regime (the field regression): missing whole slots must not
    // move the grid origin. The elapsed slots are dropped - no catch-up
    // burst - and the next on-time present lands on the original phase
    // again. Re-anchoring here is what made a transient overrun permanent:
    // every restart pushed the declared timeline later, so the video fell
    // behind the audio one slot at a time until the core dropped a frame,
    // over and over.
    p = (struct mp_d3d12_vrr_pacer){0};
    assert_int_equal(pace(&p, 0, 1000), 0);
    p.jumped = false;
    assert_int_equal(pace(&p, 5400, 1000), 5400);
    assert_false(p.jumped);
    // The next slot is the next grid point, not 5400 + one slot.
    assert_int_equal(pace(&p, 5500, 1000), 6000);
    assert_int_equal(pace(&p, 6100, 1000), 7000);
    assert_false(p.jumped);

    // Break regime: a gap of TEST_RESTART_SLOTS or more (seek,
    // resize, unpause) is not an overrun - the panel has long left the
    // presented cadence, so the grid restarts and flags the timeline jump.
    p = (struct mp_d3d12_vrr_pacer){0};
    assert_int_equal(pace(&p, 0, 1000), 0);
    p.jumped = false;
    int64_t gap = 1000 + TEST_RESTART_SLOTS * 1000 + 500;
    assert_int_equal(pace(&p, gap, 1000), gap);
    assert_true(p.jumped);
    p.jumped = false;
    // The new grid is anchored on the restart, not on the old phase.
    assert_int_equal(pace(&p, gap + 100, 1000), gap + 1000);
    assert_false(p.jumped);

    // Degenerate slot: leave the state untouched so the next real engage
    // anchors a fresh grid.
    p = (struct mp_d3d12_vrr_pacer){0};
    assert_int_equal(pace(&p, 42, 0), 42);
    assert_false(p.valid);
    assert_false(p.jumped);
}

// An occasional overrun must not accumulate delay. The pacer is a one-sided
// rate limiter (a present is never earlier than its slot), so a grid whose
// origin moves on every overrun turns each hiccup into permanent latency:
// the video falls behind the audio until the core drops frames to catch up,
// which drains the queue, which produces the next hiccup. At m = 1 (120 fps
// content on a 120 Hz declared grid - no spare slot anywhere) that loop does
// not recover, and playback collapsed a few seconds in.
//
// Against the re-anchoring pacer this run raised 100 spurious
// discontinuities, left 950 of the on-time presents off the declared grid,
// and stretched a 2000-present run by 150 slots instead of the 100 the
// overruns actually cost.
static void test_pacer_no_delay_accumulation(void)
{
    struct mp_d3d12_vrr_pacer p = {0};
    const int64_t slot = 1000;
    int64_t first = pace(&p, 0, slot);
    assert_int_equal(first, 0);
    p.jumped = false;

    // A render loop that keeps up, interrupted every 20th present by a GPU
    // hiccup that overruns the slot by more than a whole slot.
    int64_t last = first;
    int overruns = 0;
    for (int n = 0; n < 2000; n++) {
        bool overrun = n % 20 == 19;
        overruns += overrun;
        last = pace(&p, last + (overrun ? 2500 : 400), slot);
        // An overrun is not a break in playback: no restart, no
        // discontinuity for the display-sync core to act on.
        assert_false(p.jumped);
        // And every present that is not itself late lands on the original
        // grid, however many overruns came before it.
        if (!overrun)
            assert_int_equal(last % slot, 0);
    }
    // So the run costs the slots the overruns actually consumed, and no
    // more: one extra slot each, not a permanent shift of the timeline.
    int64_t elapsed_slots = (last - first) / slot;
    assert_true(elapsed_slots <= 2000 + overruns + overruns / 10);
}

// A late present must not be followed by a very short interval.
static void test_pacer_recovery(void)
{
    const int64_t restart = 12000;
    assert_int_equal(mp_d3d12_vrr_pacer_min_gap(1000, 500), 800);
    assert_int_equal(mp_d3d12_vrr_pacer_min_gap(1000, 833), 833);
    assert_int_equal(mp_d3d12_vrr_pacer_min_gap(1000, 2000), 1000);

    struct mp_d3d12_vrr_pacer p = {0};
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 0, 1000, restart, 800), 0);
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 10, 1000, restart, 800), 1000);
    // Half a slot late. All following ones keep their slots.
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 2500, 1000, restart, 800), 2500);
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 2510, 1000, restart, 800), 3300);
    assert_int_equal(p.index, 3);
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 3310, 1000, restart, 800), 4100);
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 4110, 1000, restart, 800), 5000);
    assert_int_equal(p.index, 5);
    // Slots that were left out on purpose
    mp_d3d12_vrr_pacer_skip(&p, 2, 1000);
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 5010, 1000, restart, 800), 8000);
    // A new grid does not depend on the old one.
    assert_int_equal(mp_d3d12_vrr_pacer_slot(&p, 50000, 1000, restart, 800), 50000);
    assert_int_equal(p.index, 0);

    // Whatever happens, it never loses a slot by itself, and does not stay behind.
    uint32_t seed = 1;
    for (int gap = 800; gap <= 980; gap += 60) {
        p = (struct mp_d3d12_vrr_pacer){0};
        int64_t last = mp_d3d12_vrr_pacer_slot(&p, 0, 1000, restart, gap);
        int64_t index = 0;
        for (int n = 0; n < 20000; n++) {
            seed = seed * 1664525u + 1013904223u;
            bool busy = n % 1000 < 900 && (seed >> 16) % 4 == 0;
            int64_t now = last + (busy ? (seed >> 8) % 3000 : 100);
            int64_t slot = mp_d3d12_vrr_pacer_slot(&p, now, 1000, restart, gap);
            assert_true(slot >= now && slot - last >= gap);
            assert_true(slot >= p.index * 1000 && slot < (p.index + 1) * 1000);
            assert_true(p.index == index + 1 || now >= (index + 2) * 1000);
            if (n % 1000 == 999)
                assert_int_equal(slot % 1000, 0);
            last = slot;
            index = p.index;
        }
    }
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
    assert_int_equal(pace(&p, t, slot), t);
    int64_t prev = t;
    double total = 0;
    for (int n = 0; n < 100000; n++) {
        // Always arrive one QPC tick after the previous slot: pure grid
        // spacing, no waiting and no lateness.
        int64_t got = pace(&p, prev + 1, slot);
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
    assert_int_equal(pace(&p, 0, 10000000.0 / 48), 0);
    assert_int_equal(pace(&p, 1, 10000000.0 / 48), 208333);
    assert_int_equal(pace(&p, 1, 10000000.0 / 48), 416667);
}

// Present on slot `index` of a 120 Hz grid (1000 ticks) on a 144 Hz panel.
static bool may_tear(struct mp_d3d12_vrr_scanout *st, int64_t index,
                     int64_t late, bool finished)
{
    return mp_d3d12_vrr_may_tear(st, &(struct mp_d3d12_vrr_present) {
        .now_qpc = index * 1000 + late,
        .slot_qpc = index * 1000,
        .index = index,
        .finished = finished,
        .slot_dur = 1000,
        .scan_dur = 1000 * 120.0 / 144.0,
    });
}

static void test_may_tear(void)
{
    // Nothing is known about the panel before the first present on the grid.
    struct mp_d3d12_vrr_scanout st = {0};
    assert_false(may_tear(&st, 0, 0, true));
    for (int i = 1; i < 5; i++)
        assert_true(may_tear(&st, i, i, true));

    // Late by more than the pacer's own jitter: the panel may be repeating the
    // previous frame by now. The next one is on its slot, but this one is still
    // being scanned out.
    assert_false(may_tear(&st, 5, 300, true));
    assert_false(may_tear(&st, 6, 0, true));
    assert_true(may_tear(&st, 7, 0, true));

    // A slot went unfilled.
    assert_false(may_tear(&st, 9, 0, true));
    assert_true(may_tear(&st, 10, 0, true));

    // The GPU is behind. All that is known afterwards is that the frames have
    // been finished by the time of the next present, so the panel may need up to
    // three more scanouts (834 ticks each) from there. Every slot wins back 166
    // ticks of the 1668 which that is more than one slot's worth.
    assert_false(may_tear(&st, 11, 0, false));
    assert_false(may_tear(&st, 12, 0, false));
    int n = 13;
    while (!may_tear(&st, n, 0, true))
        n++;
    assert_int_equal(n, 24);

    // A restarted grid begins at index 0 again.
    assert_false(may_tear(&st, 0, 0, true));
}

// Run the pacer and the guard against a model of the GPU and the panel, at loads
// from idle to hopeless. No matter how late the frames are, a present which is
// allowed to tear must find the panel idle, and not so long after the previous
// flip that it could be refreshing on its own.
static void test_no_torn_frames(void)
{
    const double slot = 1000, scan = 1000 * 120.0 / 144.0;
    uint32_t seed = 1;
    for (int load = 20; load <= 400; load += 20) {
        struct mp_d3d12_vrr_pacer pacer = {0};
        struct mp_d3d12_vrr_scanout st = {0};
        double cpu = 5000, gpu = 0, flip = -1e9, queue[6] = {0};
        int allowed = 0, denied = 0;
        for (int i = 0; i < 5000; i++) {
            seed = seed * 1664525u + 1013904223u;
            // The swapchain only accepts a new frame after an old one was shown
            cpu = MPMAX(cpu, queue[i % 6]) + 100;
            double cost = slot * load / 100 * (0.5 + (seed >> 16) / 65536.0);
            if (i % 2)
                cost *= 0.05; // repeated frame
            gpu = MPMAX(cpu, gpu) + cost;

            int64_t now = (int64_t) cpu;
            int64_t target = pace(&pacer, now, slot);
            now = MPMAX(now, target);
            cpu = now;
            bool tear = mp_d3d12_vrr_may_tear(&st, &(struct mp_d3d12_vrr_present) {
                .now_qpc = now,
                .slot_qpc = pacer.base + (int64_t) (pacer.index * slot),
                .index = pacer.index,
                .finished = gpu <= now,
                .slot_dur = slot,
                .scan_dur = scan,
            });
            double ready = MPMAX(gpu, now);
            if (tear) {
                allowed++;
                assert_true(ready == now);
                assert_true(ready >= flip + scan);
                assert_true(ready <= flip + slot * (1 + MP_D3D12_VRR_ON_TIME_RATIO) + 1);
                flip = ready;
            } else {
                flip = MPMAX(ready, flip + scan);
                // The first frame is presented before it is rendered.
                denied += i >= 20;
            }
            queue[i % 6] = flip;
        }
        // The guard must not get in the way as long as everything is on time...
        if (load <= 40)
            assert_int_equal(denied, 0);
        // ...and has nothing to allow if every other frame takes a whole slot.
        if (load >= 200)
            assert_int_equal(allowed, 0);
    }

    // A sustained GPU overload must cap `st.unfinished` at
    // MP_D3D12_VRR_MAX_UNFINISHED so recovery does not keep tearing disabled
    // for seconds after the GPU catches up.
    struct mp_d3d12_vrr_scanout capped = {0};
    const int64_t cap_slot = 10000;
    const int64_t cap_scan = 4000;
    for (int i = 0; i < 200; i++) {
        assert_false(mp_d3d12_vrr_may_tear(&capped, &(struct mp_d3d12_vrr_present) {
            .now_qpc = i * cap_slot,
            .slot_qpc = i * cap_slot,
            .index = i,
            .finished = false,
            .slot_dur = cap_slot,
            .scan_dur = cap_scan,
        }));
    }
    assert_int_equal(capped.unfinished, MP_D3D12_VRR_MAX_UNFINISHED);
}

static void test_pacer_skip(void)
{
    struct mp_d3d12_vrr_pacer p = {0};
    mp_d3d12_vrr_pacer_skip(&p, 3, 100);
    assert_false(p.valid);

    assert_int_equal(pace(&p, 1000, 100), 1000);
    assert_int_equal(pace(&p, 1050, 100), 1100);
    // The grid keeps its phase, and the present waits for its slot.
    mp_d3d12_vrr_pacer_skip(&p, 2, 100);
    assert_int_equal(pace(&p, 1150, 100), 1400);
    assert_int_equal(p.index, 4);
    assert_int_equal(pace(&p, 1450, 100), 1500);
    // Late for the slot that was chosen: this one counts as missed.
    mp_d3d12_vrr_pacer_skip(&p, 1, 100);
    assert_int_equal(pace(&p, 1820, 100), 1820);
    assert_int_equal(p.index, 8);
    mp_d3d12_vrr_pacer_skip(&p, 0, 100);
    assert_int_equal(pace(&p, 1830, 100), 1900);
    assert_int_equal(p.index, 9);
    assert_true(p.jumped); // from the first present only
}

// Dynamic refresh rate of Windows, see struct mp_d3d12_dynamic_input
static void test_dynamic_rate(void)
{
    const struct mp_d3d12_dynamic_input base = {
        .reported_hz = 60,
        .max_hz = 143.963,
        .sync_interval = 1,
        .display_synced = true,
    };
    struct mp_d3d12_dynamic_input in = base;
    assert_float_equal(mp_d3d12_dynamic_rate(&in), 60, 1e-9);
    // The core counts refreshes at the rate that the user has set.
    in.fps_override = 72;
    assert_float_equal(mp_d3d12_dynamic_rate(&in), 72, 1e-9);
    in.fps_override = 1000;
    assert_true(mp_d3d12_dynamic_rate(&in) == 0);
    in = base;
    in.vrr_active = true;
    assert_true(mp_d3d12_dynamic_rate(&in) == 0);
    // Would limit the frame rate for no reason
    in = base;
    in.display_synced = false;
    assert_true(mp_d3d12_dynamic_rate(&in) == 0);
    for (int n = 0; n < 4; n += 2) {
        in = base;
        in.sync_interval = n;
        assert_true(mp_d3d12_dynamic_rate(&in) == 0);
    }
    // Ordinary display, or nonsense
    in = base;
    in.reported_hz = in.max_hz = 0;
    assert_true(mp_d3d12_dynamic_rate(&in) == 0);
    in = base;
    in.max_hz = 60;
    assert_true(mp_d3d12_dynamic_rate(&in) == 0);
    in.max_hz = NAN;
    assert_true(mp_d3d12_dynamic_rate(&in) == 0);
}

static enum mp_d3d12_vrr_verdict dynamic_verdict(double target, double measured)
{
    struct mp_d3d12_vrr_evidence ev = {0};
    for (int n = 0; n < 3; n++)
        mp_d3d12_vrr_evidence_dynamic(&ev, measured, target, 60, 144);
    return mp_d3d12_vrr_evidence_verdict(&ev);
}

static void test_dynamic_evidence(void)
{
    // The display follows. Programs only see each second refresh sometimes.
    const double targets[] = {72, 96, 100, 119.88, 120, 141};
    for (int n = 0; n < MP_ARRAY_SIZE(targets); n++) {
        assert_int_equal(dynamic_verdict(targets[n], targets[n]), VRR_VERDICT_FOLLOWS);
        assert_int_equal(dynamic_verdict(targets[n], targets[n] / 2),
                         VRR_VERDICT_FOLLOWS);
    }
    // The compositor shows the frames at 60 Hz.
    assert_int_equal(dynamic_verdict(72, 60), VRR_VERDICT_IGNORES);
    assert_int_equal(dynamic_verdict(96, 60), VRR_VERDICT_IGNORES);
    assert_int_equal(dynamic_verdict(120, 144), VRR_VERDICT_IGNORES);
}

int main(void)
{
    test_dynamic_rate();
    test_dynamic_evidence();
    test_multiple_selection();
    test_auto_all_eligible_cadences();
    test_auto_requires_adaptive_sync_source();
    test_gates();
    test_stated_vrr_floor();
    test_pause_gate();
    test_pause_refresh_gate();
    test_spin_margin();
    test_confirmation();
    test_evidence();
    test_vblank_intervals();
    test_blocked_set();
    test_timed_retry();
    test_retry_clear_allowed();
    test_display_changed();
    test_fixed_fallback_divisor();
    test_min_rate_overflow();
    test_rate_filter();
    test_all_standard_rates_and_properties();
    test_fps_override_gate();
    test_display_sync_gate();
    test_sync_debounce();
    test_pacer_grid();
    test_pacer_slot_index();
    test_pacer_restart_horizon();
    test_pacer_no_delay_accumulation();
    test_pacer_recovery();
    test_pacer_rate();
    test_pacer_skip();
    test_may_tear();
    test_no_torn_frames();
    return 0;
}
