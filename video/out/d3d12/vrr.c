/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * Pure decision logic for variable-refresh-rate presentation on the D3D12
 * path. See vrr.h for the contract; the state machine around it (engage /
 * confirm / revert, logging, present-mode switching) lives in context.c.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "common/common.h"

#include "vrr.h"

// Number of times each video frame is presented, i.e. how many declared slots
// it occupies, or 0 when no multiple is usable at all.
//
// There is one hard constraint at each end. The declared rate cannot exceed
// MP_D3D12_VRR_MAX_DISPLAY_RATIO x the refresh rate - the panel cannot scan
// faster, and the leftover frames would tear mid-scanout. And when the panel
// states its VRR floor it cannot go below that either: under the floor the
// panel is not in variable-refresh mode at all, so a declared grid there is
// not the refresh grid, which is the whole point of declaring one.
//
// Inside that window the multiple is the smallest one that satisfies every
// *preference*, so the panel does as little redundant scanning as the
// constraints allow:
//
//  - the stated floor plus MP_D3D12_VRR_FLOOR_MARGIN, to sit clear of the
//    panel's LFC hysteresis rather than on it - or, when the panel states no
//    range, MP_D3D12_VRR_FLOOR_RATIO x the refresh rate as an upper bound for
//    the floor it did not state. Plain doubling does not achieve this: 24 fps
//    doubled is 48 Hz, sitting exactly *on* the typical 48 Hz floor, the worst
//    place to be (LFC hysteresis, and the low-rate region where VRR brightness
//    flicker is most visible).
//  - MP_D3D12_VRR_MIN_MULTIPLE, the driver-LFC-style doubling floor.
//  - --d3d12-vrr-min-rate, when the user asked for more than either.
//
// Preferences are given up when the cap does not leave room for them (120 fps
// content on a 144 Hz panel is presented once per frame, not twice); the two
// hard constraints are not, and when they leave no multiple at all - a
// 50-75 Hz panel showing 40 fps has nothing between 40 and 73.5 - the answer
// is that VRR is not usable here, not a rate outside the panel's range.
static int vrr_multiple(const struct mp_d3d12_vrr_input *in)
{
    double cap = MP_D3D12_VRR_MAX_DISPLAY_RATIO * in->display_rate;
    double want = MPMAX(MP_D3D12_VRR_MIN_MULTIPLE * in->video_rate,
                        in->min_rate);
    want = MPMAX(want, in->vrr_floor > 0
                     ? in->vrr_floor * MP_D3D12_VRR_FLOOR_MARGIN
                     : MP_D3D12_VRR_FLOOR_RATIO * in->display_rate);

    // The cap bounds the multiple from above, so clamp the preference to it
    // before the integer conversion: an absurd --d3d12-vrr-min-rate (or a
    // broken display report) must not overflow the cast - a wrapped negative
    // would silently engage at the bare video rate instead of taking the
    // largest multiple that fits. The epsilon keeps a preference that is an
    // exact multiple of the video rate (the doubling floor always is) from
    // rounding up to the next one.
    want = MPMIN(want, cap);
    int m = MPMAX((int) MPMIN(ceil(want / in->video_rate - 1e-6), 1e9), 1);
    // The largest multiple that fits the cap, in O(1); the loop below only
    // guards the float rounding at that boundary.
    int fit = (int) MPMIN(floor(cap / in->video_rate + 1e-6), 1e9);
    if (m > fit)
        m = fit;
    while (m > 1 && m * in->video_rate > cap)
        m--;
    if (in->vrr_floor > 0 && m * in->video_rate < in->vrr_floor)
        return 0;
    return m;
}

bool mp_d3d12_pause_refresh(const struct mp_d3d12_pause_refresh_input *in)
{
    if (in->mode == PAUSE_REFRESH_NO || in->sync_interval < 1 ||
        in->minimized)
        return false;
    if (in->mode == PAUSE_REFRESH_YES)
        return true;
    // Require an explicit adaptive-sync EDID declaration: base-block range
    // limits (MP_EDID_VRR_SOURCE_RANGE_LIMITS) are present on fixed-refresh
    // panels too and must not keep waking a paused GPU every vsync. DisplayID
    // 2.0 Adaptive-Sync proves the panel supports VRR even though its numeric
    // floor is not parsed.
    bool vrr_range = isfinite(in->vrr_min_hz) && isfinite(in->vrr_max_hz) &&
                     in->vrr_min_hz > 0 && in->vrr_max_hz > in->vrr_min_hz;
    bool adaptive_sync =
        (in->vrr_source == MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC && vrr_range) ||
        in->vrr_source == MP_EDID_VRR_SOURCE_DISPLAYID;
    return in->mode == PAUSE_REFRESH_AUTO && in->window && in->focused &&
           adaptive_sync;
}

double mp_d3d12_vrr_target(const struct mp_d3d12_vrr_input *in)
{
    if (in->mode == VRR_MODE_NO || !in->capable || in->frame_gen)
        return 0;
    if (in->focus_only && !in->focused)
        return 0;
    // auto only tear-presents where the display states an adaptive-sync range
    // in its EDID (a CTA adaptive-sync vendor block, with its numeric range).
    // Before the first present there is no other signal that the panel can
    // follow a declared rate, and sync interval 0 plus ALLOW_TEARING tears
    // visibly if it cannot - the confirmation window
    // (MP_D3D12_VRR_CONFIRM_TIME_NS) only notices afterwards, so a fixed-rate
    // display would show up to that long a tearing burst on every attempt,
    // once per display/focus signature. An adaptive-sync statement is the
    // display's own claim that a variable rate is a supported mode, which is
    // exactly the claim auto needs. The base block's range-limits descriptor
    // does not count: it states the *mode* range, which fixed-refresh panels
    // carry too, so a numeric floor alone (vrr_floor > 0 with any other
    // source) is not evidence. A DisplayID 2.0 Adaptive-Sync block is
    // detected but unparsed (MP_EDID_VRR_SOURCE_DISPLAYID) and refused the
    // same way - the refusal log directs those users to --d3d12-vrr=yes.
    // `yes` stays the explicit override for panels that follow a variable
    // rate but state no parseable range (some drivers and adapters forward
    // no EDID range even for VRR-capable displays).
    if (in->mode == VRR_MODE_AUTO &&
        (in->vrr_source != MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC ||
         !(in->vrr_floor > 0)))
        return 0;
    // Corrupt timestamps, unknown/VFR metadata during a transition, or a bad
    // display report must fail closed to ordinary synchronized presentation.
    // In particular, casting NaN to the integer cadence below is undefined.
    if (!isfinite(in->video_rate) || !isfinite(in->display_rate) ||
        !isfinite(in->min_rate) || !isfinite(in->vrr_floor) ||
        in->video_rate <= 0 || in->display_rate <= 0 ||
        in->min_rate < 0 || in->vrr_floor < 0)
        return 0;

    // A paused frame has no cadence to declare, so suspend and re-engage on
    // resume. Suspending alone does not keep the panel off its VRR floor:
    // driver windowed VRR follows Present(1) too, and only presents arriving
    // at the refresh rate hold it up - see mp_d3d12_pause_refresh().
    if (in->paused || in->minimized)
        return 0;

    // Managed VRR is a display-sync mechanism: the declared rate only becomes
    // real because the scheduler places m whole vsync slots per video frame on
    // it. With --video-sync=audio nothing consumes it - the pacer degenerates
    // to a no-op because presents already arrive m slots apart, the core
    // ignores the reported slot timing entirely, and the declared rate is left
    // standing as a display-rate report that is m times the truth.
    if (!in->display_synced)
        return 0;

    // --display-fps-override replaces the reported rate inside the core
    // (vo.c: update_display_fps()), so the declared rate would never reach
    // the display-sync scheduler: it would place its vsync slots on the
    // overridden grid while the pacer presents on the declared one, and the
    // video would run at declared/override of its real speed. A forced
    // display rate and a managed declared rate are mutually exclusive.
    if (in->fps_override)
        return 0;

    // VRR can only lower the refresh rate below the panel maximum. Content at
    // (or above) the refresh rate gains nothing: it would present frames the
    // panel cannot show, dropping them mid-scanout with tearing.
    if (in->video_rate >=
        MP_D3D12_VRR_MAX_DISPLAY_RATIO * in->display_rate)
        return 0;

    int m = vrr_multiple(in);
    return m * in->video_rate;
}

bool mp_d3d12_vrr_confirmed(double measured_rate, double target_rate,
                            double nominal_rate)
{
    if (!isfinite(measured_rate) || !isfinite(target_rate) ||
        !isfinite(nominal_rate) || measured_rate <= 0 || target_rate <= 0)
        return false;
    // A measured rate that still sits on the panel's fixed-mode rate is what
    // a display that ignores us looks like. Only n == 1 escapes this: the
    // target is always strictly below the nominal rate, so measuring the
    // target itself cannot be the untouched panel. The highest targets are
    // within the tolerance of the nominal rate, though.
    bool at_nominal = nominal_rate > 0 &&
        fabs(measured_rate - nominal_rate) <=
            MP_D3D12_VRR_CONFIRM_TOLERANCE * nominal_rate;
    for (int n = 1; n <= MP_D3D12_VRR_CONFIRM_MULTIPLES; n++) {
        if (fabs(measured_rate - n * target_rate) >
            MP_D3D12_VRR_CONFIRM_TOLERANCE * n * target_rate)
            continue;
        return n == 1 ? nominal_rate <= 0 || fabs(measured_rate - target_rate) <
                                             fabs(measured_rate - nominal_rate)
                      : !at_nominal;
    }
    return false;
}

void mp_d3d12_vrr_evidence_break(struct mp_d3d12_vrr_evidence *ev)
{
    ev->started = false;
}

void mp_d3d12_vrr_evidence_window(struct mp_d3d12_vrr_evidence *ev, double rate,
                                  double target_rate, double nominal_rate)
{
    ev->rate = rate;
    bool nominal_known = isfinite(nominal_rate) && nominal_rate > 0;
    double tolerance = MP_D3D12_VRR_NOMINAL_TOLERANCE * nominal_rate;
    if (mp_d3d12_vrr_confirmed(rate, target_rate, nominal_rate) ||
        (nominal_known && rate < nominal_rate - tolerance))
    {
        ev->follows++;
        ev->ignores = 0;
    } else if (nominal_known && rate <= nominal_rate + tolerance) {
        ev->ignores++;
        ev->follows = 0;
    } else {
        // Faster than possible, or nothing to compare it with.
        ev->follows = ev->ignores = 0;
    }
}

static int compare_doubles(const void *a, const void *b)
{
    double x = *(const double *) a, y = *(const double *) b;
    return (x > y) - (x < y);
}

double mp_d3d12_vrr_intervals_add(struct mp_d3d12_vrr_intervals *iv, double interval)
{
    if (!isfinite(interval) || interval <= 0)
        return 0;
    if (iv->num < MP_D3D12_VRR_MAX_INTERVALS)
        iv->samples[iv->num++] = interval;
    iv->elapsed += interval;
    if (iv->num < MP_D3D12_VRR_EVIDENCE_MIN_REFRESHES ||
        iv->elapsed < MP_D3D12_VRR_EVIDENCE_WINDOW_NS * 1e-9)
        return 0;
    qsort(iv->samples, iv->num, sizeof(iv->samples[0]), compare_doubles);
    double median = iv->samples[iv->num / 2];
    iv->num = 0;
    iv->elapsed = 0;
    return 1 / median;
}

bool mp_d3d12_vrr_evidence_update(struct mp_d3d12_vrr_evidence *ev,
                                  uint32_t refresh_count, int64_t qpc_time,
                                  int64_t perf_freq, double target_rate,
                                  double nominal_rate)
{
    if (!refresh_count || qpc_time <= 0 || perf_freq <= 0)
        return false; // no statistics yet

    // The count wraps around.
    if (!ev->started || (int32_t) (refresh_count - ev->last_count) < 0 ||
        qpc_time < ev->last_qpc)
    {
        ev->started = true;
        ev->start_count = ev->last_count = refresh_count;
        ev->start_qpc = ev->last_qpc = qpc_time;
        return false;
    }
    // Only one of them has changed, so they don't belong together.
    if (refresh_count == ev->last_count || qpc_time == ev->last_qpc)
        return false;
    ev->last_count = refresh_count;
    ev->last_qpc = qpc_time;

    uint32_t refreshes = refresh_count - ev->start_count;
    double elapsed = (double) (qpc_time - ev->start_qpc) / perf_freq;
    if (refreshes < MP_D3D12_VRR_EVIDENCE_MIN_REFRESHES ||
        elapsed < MP_D3D12_VRR_EVIDENCE_WINDOW_NS * 1e-9)
        return false;
    ev->start_count = refresh_count;
    ev->start_qpc = qpc_time;
    mp_d3d12_vrr_evidence_window(ev, refreshes / elapsed, target_rate, nominal_rate);
    return true;
}

enum mp_d3d12_vrr_verdict
mp_d3d12_vrr_evidence_verdict(const struct mp_d3d12_vrr_evidence *ev)
{
    if (ev->follows >= MP_D3D12_VRR_EVIDENCE_FOLLOWS)
        return VRR_VERDICT_FOLLOWS;
    if (ev->ignores >= MP_D3D12_VRR_EVIDENCE_IGNORES)
        return VRR_VERDICT_IGNORES;
    return VRR_VERDICT_NONE;
}

double mp_d3d12_dynamic_rate(const struct mp_d3d12_dynamic_input *in)
{
    if (in->vrr_active || !in->display_synced || in->sync_interval != 1 ||
        !isfinite(in->reported_hz) || !isfinite(in->max_hz) ||
        in->reported_hz <= 0 || in->max_hz <= in->reported_hz)
        return 0;
    // The core uses this rate then. Faster than the display is not possible.
    if (in->fps_override > 0)
        return in->fps_override <= in->max_hz ? in->fps_override : 0;
    return in->reported_hz;
}

static bool near_rate(double rate, double other)
{
    return fabs(rate - other) <= MP_D3D12_VRR_NOMINAL_TOLERANCE * other;
}

void mp_d3d12_vrr_evidence_dynamic(struct mp_d3d12_vrr_evidence *ev, double rate,
                                   double target_rate, double reported_hz,
                                   double max_hz)
{
    if (near_rate(rate, reported_hz) && !near_rate(rate, target_rate) &&
        !near_rate(rate, target_rate / 2))
    {
        ev->rate = rate;
        ev->ignores++;
        ev->follows = 0;
        return;
    }
    mp_d3d12_vrr_evidence_window(ev, rate, target_rate, max_hz);
}

int mp_d3d12_vrr_fixed_divisor(double target_rate, double display_rate)
{
    if (!isfinite(target_rate) || !isfinite(display_rate) ||
        target_rate <= 0 || display_rate <= 0 || target_rate >= display_rate)
        return 1;

    // floor(), rather than nearest, guarantees that display/divisor remains
    // at least as fast as the attempted target. This preserves the scheduler
    // budget while reducing a 240 Hz fallback to 120 Hz (or 144 Hz to 48 Hz)
    // instead of immediately returning to a needlessly expensive max-rate
    // render loop.
    int divisor = (int) floor(display_rate / target_rate + 1e-6);
    return MPCLAMP(divisor, 1, 4);
}

double mp_d3d12_vrr_fixed_rate(double target_rate, double display_rate)
{
    if (!isfinite(target_rate) || !isfinite(display_rate) ||
        target_rate <= 0 || display_rate <= 0 || target_rate >= display_rate)
        return 0;

    int divisor = mp_d3d12_vrr_fixed_divisor(target_rate, display_rate);
    return divisor > 1 ? display_rate / divisor : 0;
}

static bool blocked_signature_equal(const struct mp_d3d12_vrr_blocked_monitor *e,
                                    double display_rate, bool focused)
{
    if (focused != e->focused)
        return false;
    // A corrupt stored rate blocks regardless of the current rate
    // (fail-closed); a non-finite current rate was rejected by the caller.
    if (!isfinite(e->display_rate))
        return true;
    return fabs(display_rate - e->display_rate) < 0.5;
}

static bool monitor_known(unsigned monitor_id)
{
    return monitor_id >= 1 && monitor_id <= MP_D3D12_VRR_MAX_MONITORS;
}

static struct mp_d3d12_vrr_blocked_monitor *blocked_entry(
    struct mp_d3d12_vrr_blocked_set *set, unsigned monitor_id)
{
    return monitor_known(monitor_id) ? &set->monitors[monitor_id - 1]
                                     : &set->unknown;
}

// The next entry after `prev` (NULL to start) that blocks this signature, or NULL.
static const struct mp_d3d12_vrr_blocked_monitor *next_blocking(
    const struct mp_d3d12_vrr_blocked_set *set,
    const struct mp_d3d12_vrr_blocked_monitor *prev,
    unsigned monitor_id, double display_rate, bool focused)
{
    // A non-finite current rate cannot match anything; the engagement gate
    // fails closed on it anyway (mp_d3d12_vrr_target rejects it).
    if (!isfinite(display_rate) || prev == &set->unknown)
        return NULL;
    // Known identity: its own slot plus the unknown-identity slot (the
    // unknown failure may have happened on this monitor).
    // Unknown identity: any matching entry blocks (conservative).
    bool known = monitor_known(monitor_id);
    int first = known ? monitor_id - 1 : 0;
    int end = known ? monitor_id : MP_D3D12_VRR_MAX_MONITORS;
    for (int i = prev ? prev - set->monitors + 1 : first; i < end; i++) {
        const struct mp_d3d12_vrr_blocked_monitor *e = &set->monitors[i];
        if (e->blocked && blocked_signature_equal(e, display_rate, focused))
            return e;
    }
    const struct mp_d3d12_vrr_blocked_monitor *e = &set->unknown;
    return e->blocked && blocked_signature_equal(e, display_rate, focused) ? e : NULL;
}

void mp_d3d12_vrr_blocked_clear(struct mp_d3d12_vrr_blocked_set *set)
{
    memset(set, 0, sizeof(*set));
}

int64_t mp_d3d12_vrr_block(struct mp_d3d12_vrr_blocked_set *set,
                           unsigned monitor_id, double display_rate,
                           bool focused, int64_t now)
{
    struct mp_d3d12_vrr_blocked_monitor *e = blocked_entry(set, monitor_id);
    if (!blocked_signature_equal(e, display_rate, focused))
        e->failures = 0;
    int64_t delay = MP_D3D12_VRR_RETRY_MIN_NS;
    for (int i = 0; i < e->failures && delay < MP_D3D12_VRR_RETRY_MAX_NS; i++)
        delay *= 2;
    delay = MPMIN(delay, MP_D3D12_VRR_RETRY_MAX_NS);
    e->blocked = true;
    e->display_rate = display_rate;
    e->focused = focused;
    e->failures++;
    e->retry_time = now + delay;
    return delay;
}

bool mp_d3d12_vrr_retry_blocked(const struct mp_d3d12_vrr_blocked_set *set,
                                unsigned monitor_id, double display_rate,
                                bool focused)
{
    return next_blocking(set, NULL, monitor_id, display_rate, focused);
}

bool mp_d3d12_vrr_retry_due(const struct mp_d3d12_vrr_blocked_set *set,
                            unsigned monitor_id, double display_rate,
                            bool focused, int64_t now)
{
    const struct mp_d3d12_vrr_blocked_monitor *e = NULL;
    bool blocked = false;
    while ((e = next_blocking(set, e, monitor_id, display_rate, focused))) {
        if (now < e->retry_time)
            return false;
        blocked = true;
    }
    return blocked;
}

void mp_d3d12_vrr_blocked_reopen(struct mp_d3d12_vrr_blocked_set *set,
                                 unsigned monitor_id, double display_rate,
                                 bool focused)
{
    const struct mp_d3d12_vrr_blocked_monitor *e = NULL;
    while ((e = next_blocking(set, e, monitor_id, display_rate, focused)))
        ((struct mp_d3d12_vrr_blocked_monitor *) e)->blocked = false;
}

bool mp_d3d12_vrr_retry_clear_allowed(double display_rate)
{
    return isfinite(display_rate) && display_rate > 0;
}

void mp_d3d12_vrr_blocked_transition(struct mp_d3d12_vrr_blocked_set *set,
                                     unsigned monitor_id, double display_rate,
                                     bool focused)
{
    if (!blocked_signature_equal(blocked_entry(set, monitor_id), display_rate, focused))
        mp_d3d12_vrr_blocked_clear_monitor(set, monitor_id);
}

void mp_d3d12_vrr_blocked_clear_monitor(struct mp_d3d12_vrr_blocked_set *set,
                                        unsigned monitor_id)
{
    *blocked_entry(set, monitor_id) = (struct mp_d3d12_vrr_blocked_monitor){0};
}

bool mp_d3d12_vrr_display_changed(double engage_rate, double real_rate,
                                  unsigned engage_monitor,
                                  unsigned current_monitor)
{
    // A different monitor identity invalidates everything: the new panel was
    // never verified, so engagement must not carry over between same-rate
    // monitors. 0 vs 0 (both unknown) is not a change.
    if (engage_monitor != current_monitor)
        return true;
    // The physical rate moving invalidates the engage-time multiple. Unknown
    // (0) or corrupt rates are not a change, as before.
    return isfinite(engage_rate) && isfinite(real_rate) &&
           engage_rate > 0 && real_rate > 0 &&
           fabs(real_rate - engage_rate) >= 0.5;
}

double mp_d3d12_vrr_rate_update(struct mp_d3d12_vrr_rate_filter *st,
                                uint64_t frame_id, double duration)
{
    if (!frame_id || (st->have_frame && frame_id == st->frame_id))
        return st->rate;

    // Frame IDs are strictly increasing in normal playback. Treat a lower ID
    // as a new timeline instead of mixing unrelated cadence histories.
    if (st->have_frame && frame_id < st->frame_id)
        *st = (struct mp_d3d12_vrr_rate_filter){0};
    st->have_frame = true;
    st->frame_id = frame_id;

    if (!isfinite(duration) || duration <= 1e-3 || duration >= 1.0)
        return st->rate;
    st->samples[st->next_sample] = duration;
    st->next_sample = (st->next_sample + 1) % MP_D3D12_VRR_RATE_WINDOW;
    st->num_samples = MPMIN(st->num_samples + 1,
                            MP_D3D12_VRR_RATE_WINDOW);
    if (st->num_samples < MP_D3D12_VRR_RATE_WINDOW)
        return st->rate;

    // Insertion sort is simpler and faster than a general allocator-backed
    // sort for this fixed nine-element hot-path window.
    double sorted[MP_D3D12_VRR_RATE_WINDOW];
    for (int n = 0; n < st->num_samples; n++) {
        double value = st->samples[n];
        int pos = n;
        while (pos > 0 && sorted[pos - 1] > value) {
            sorted[pos] = sorted[pos - 1];
            pos--;
        }
        sorted[pos] = value;
    }

    // Average durations, not rates: alternating 41/42 ms Matroska timestamps
    // describe 24 fps, and averaging their reciprocals would bias the result.
    // Drop one sample at each end so a single PTS gap cannot move the target.
    double total = 0;
    for (int n = 1; n < st->num_samples - 1; n++)
        total += sorted[n];
    double estimate = (st->num_samples - 2) / total;
    if (!isfinite(estimate) || estimate <= 0)
        return st->rate;

    if (st->rate <= 0 ||
        fabs(estimate - st->rate) <=
            MP_D3D12_VRR_RATE_TRACK_RATIO * st->rate)
    {
        st->rate = estimate;
        st->candidate_rate = 0;
        st->candidate_samples = 0;
        return st->rate;
    }

    if (st->candidate_rate > 0 &&
        fabs(estimate - st->candidate_rate) <=
            MP_D3D12_VRR_RATE_STABLE_RATIO * st->candidate_rate)
    {
        st->candidate_samples++;
    } else {
        st->candidate_rate = estimate;
        st->candidate_samples = 1;
    }
    if (st->candidate_samples >= MP_D3D12_VRR_RATE_STABLE_FRAMES) {
        st->rate = estimate;
        st->candidate_rate = 0;
        st->candidate_samples = 0;
    }
    return st->rate;
}

bool mp_d3d12_vrr_sync_update(struct mp_d3d12_vrr_sync_state *st, int sample)
{
    if (sample > 0) {
        st->unsynced = 0;
        st->synced = true;
    } else if (sample == 0) {
        if (++st->unsynced >= MP_D3D12_VRR_UNSYNCED_FRAMES)
            st->synced = false;
    }
    return st->synced;
}

int64_t mp_d3d12_vrr_spin_update(struct mp_d3d12_vrr_spin *st,
                                 int64_t overshoot, int64_t lo, int64_t hi)
{
    hi = MPMAX(hi, lo);
    int64_t m = st->margin - st->margin / MP_D3D12_VRR_SPIN_DECAY;
    st->margin = MPCLAMP(MPMAX(m, overshoot), lo, hi);
    return st->margin;
}

bool mp_d3d12_vrr_may_tear(struct mp_d3d12_vrr_scanout *st,
                           const struct mp_d3d12_vrr_present *pr)
{
    int64_t scan = (int64_t) ceil(pr->scan_dur);
    if (pr->finished && st->unfinished) {
        // Those have been finished at some unknown time until now. Each of them
        // is scanned out in full, because none was allowed to tear.
        st->busy_until = MPMAX(st->busy_until, pr->now_qpc) +
                         st->unfinished * scan;
        st->unfinished = 0;
    }

    int64_t late = pr->now_qpc - pr->slot_qpc;
    bool on_time = st->valid && pr->index == st->last_index + 1 &&
                   late <= MP_D3D12_VRR_ON_TIME_RATIO * pr->slot_dur;
    bool tear = pr->finished && on_time && pr->now_qpc >= st->busy_until;

    if (pr->finished) {
        st->busy_until = MPMAX(st->busy_until, pr->now_qpc) + scan;
    } else if (st->unfinished < MP_D3D12_VRR_MAX_UNFINISHED) {
        st->unfinished++;
    }
    st->last_index = pr->index;
    st->valid = true;
    return tear;
}

int64_t mp_d3d12_vrr_pacer_restart_qpc(double slot_qpc, int64_t perf_freq)
{
    double wall = (double) MP_D3D12_VRR_PACER_RESTART_NS * 1e-9 *
                  (double) perf_freq;
    double slots = MP_D3D12_VRR_PACER_RESTART_MIN_SLOTS * MPMAX(slot_qpc, 0.0);
    return (int64_t) MPMAX(wall, slots);
}

int64_t mp_d3d12_vrr_pacer_min_gap(double slot_qpc, double scan_qpc)
{
    double gap = MPMAX(slot_qpc * (1 - MP_D3D12_VRR_PACER_RECOVER_RATIO), scan_qpc);
    return (int64_t) MPCLAMP(gap, 0, slot_qpc);
}

static void pacer_update_next(struct mp_d3d12_vrr_pacer *pacer, double slot_qpc)
{
    // Recompute from the origin instead of accumulating slot durations, so
    // the long-term rate is exactly the declared target with no per-slot
    // rounding drift.
    pacer->next = pacer->base +
        (int64_t) ((double) pacer->count * slot_qpc + 0.5);
}

void mp_d3d12_vrr_pacer_skip(struct mp_d3d12_vrr_pacer *pacer, int slots,
                             double slot_qpc)
{
    if (!pacer->valid || slots < 1 || slot_qpc <= 0)
        return;
    pacer->count += slots;
    pacer_update_next(pacer, slot_qpc);
}

int64_t mp_d3d12_vrr_pacer_slot(struct mp_d3d12_vrr_pacer *pacer,
                                int64_t now_qpc, double slot_qpc,
                                int64_t restart_qpc, int64_t min_gap_qpc)
{
    if (slot_qpc <= 0)
        return now_qpc;
    bool have_last = true;
    if (!pacer->valid || now_qpc - pacer->next >= restart_qpc) {
        // Anchor (engage/retarget), or a gap long enough that the panel has
        // certainly left the presented cadence. The declared timeline changes
        // here, so the caller must surface a timing discontinuity.
        pacer->valid = true;
        pacer->jumped = true;
        pacer->base = now_qpc;
        pacer->count = 0;
        pacer->next = now_qpc;
        have_last = false;
    }

    int64_t slot_time = pacer->next;
    if (now_qpc > slot_time) {
        // Late, but not a break in playback: present now (the missed slot is
        // gone and delaying further only adds latency) and resume on the
        // grid's original phase. Skipping the elapsed slots - instead of
        // moving the origin, or bursting one present per elapsed slot - is
        // what lets a transient overrun stay transient.
        int64_t idx = (int64_t) ((now_qpc - pacer->base) / slot_qpc) + 1;
        // The grid must advance on every call, whatever the rounding.
        pacer->count = MPMAX(idx, pacer->count + 1);
        slot_time = now_qpc;
    } else {
        pacer->count += 1;
    }
    // `count` is now the number of slots the grid has handed out, so the one
    // this present consumed is the last of them. Exact in both branches, and
    // unlike the present's timestamp it is unaffected by how late the caller
    // was inside its slot.
    pacer->index = pacer->count - 1;
    pacer_update_next(pacer, slot_qpc);
    // This never reaches the next slot: the last present was less than one slot
    // late, and the gap is not longer than a slot.
    if (have_last && min_gap_qpc > 0)
        slot_time = MPMAX(slot_time, pacer->last + min_gap_qpc);
    pacer->last = slot_time;
    return slot_time;
}
