/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

// Playback on a simulated GPU and display. The player and the VO are reduced to
// what decides which picture is drawn when: handle_display_sync_frame() in
// player/video.c, render_frame() in vo.c, prepare_frames_ahead() in vo_gpu_next.c
// and the D3D12 context. The test looks at what a viewer would see: which moment
// of the video is visible at which time. Nothing here depends on real time.

#include <math.h>

#include "test_utils.h"
#include "video/out/frame_slots.h"
#include "video/out/late_frames.h"

#define MS(x) ((x) * 1e6)
#define MAX_PRESENTS 8192
#define LOOKAHEAD 6

struct sim {
    // Setup
    double duration;        // of a video frame
    double refresh;         // shortest time between two refreshes
    double vsync;           // of the grid that the player uses
    bool paced;             // managed VRR, otherwise a fixed refresh rate
    double cost_render, cost_show;
    double spike;           // extra time once per second
    bool enable;
    bool no_prepare;        // software decoding: nothing is rendered ahead
    int depth;

    struct mp_late_frames lf;
    int64_t t;              // CPU time
    double gpu;             // when the GPU has nothing left to do
    double done[MAX_PRESENTS], shown[MAX_PRESENTS], media[MAX_PRESENTS];
    int frame_no[MAX_PRESENTS];
    double planned[MAX_PRESENTS], shift[MAX_PRESENTS], total_shift;
    int num;
    double next_spike;
    unsigned seed;

    // Player
    int next_frame;
    double sync_error, av_diff, start_time;
    bool started;
    int num_dropped;

    // VO
    struct vo_frame frame;
    double base;
    int64_t slot;           // refresh of the last present, with a paced grid
    int planned_skip;

    // Renderer
    int last_pushed;
    bool rendered[MAX_PRESENTS + 64], half[MAX_PRESENTS + 64];
    int queue[4], num_queue;
    int num_rendered, num_active;
    int rendered_until[MAX_PRESENTS];
};

static double noise(struct sim *s, double cost)
{
    s->seed = s->seed * 1103515245 + 12345;
    return cost * (1 + 0.08 * (((s->seed >> 16) & 1023) / 511.5 - 1));
}

static int64_t sim_now(void *priv)
{
    return ((struct sim *) priv)->t;
}

static bool sim_done(void *priv, int age, int64_t timeout)
{
    struct sim *s = priv;
    double done = s->done[s->num - 1 - age];
    if (done > s->t)
        s->t = MPMIN(s->t + timeout, (int64_t) done + 1);
    return done <= s->t;
}

// Same before the present, when the last frame has not been counted yet
static bool sim_submitted(void *priv, int age, int64_t timeout)
{
    return sim_done(priv, age - 1, timeout);
}

static bool sim_idle(void *priv)
{
    struct sim *s = priv;
    return s->gpu <= s->t;
}

// handle_display_sync_frame()
static void queue_frame(struct sim *s, int extra)
{
    int n = s->next_frame++;
    double vsync = s->vsync;
    int num = MPMAX(lrint((s->duration + s->sync_error) / vsync), 0);
    double prev_error = s->sync_error;
    s->sync_error += s->duration - num * vsync;
    int repeat = 0;
    if (fabs(s->av_diff) >= MS(20) && fabs(s->av_diff) >= vsync)
        repeat = -s->av_diff / vsync;
    repeat = MPCLAMP(repeat, -num, num * 10);
    num += repeat;
    if (!n)
        num = MPMAX(num, 1);
    double end = s->base ? s->base + (s->frame.num_vsyncs + extra) * vsync : s->t;
    double left = end - s->t + prev_error + repeat * vsync;
    if (!s->started)
        s->start_time = s->t + left - n * s->duration;
    s->started = true;
    s->av_diff = s->t + left - (n * s->duration + s->start_time);
    s->num_dropped += !num;
    s->frame = (struct vo_frame) {
        .display_synced = true,
        .can_drop = true,
        .frame_id = n,
        .num_vsyncs = num,
        .vsync_interval = vsync,
        .vsync_offset = -prev_error,
    };
}

static void render(struct sim *s, double cost)
{
    s->gpu = MPMAX(s->gpu, s->t) + noise(s, cost);
}

// prepare_frames_ahead() in vo_gpu_next.c
static void prepare(struct sim *s)
{
    if (s->lf.active) {
        s->num_queue = 0;
        return;
    }

    // Two phases per frame, spread over two presents.
    int kept = 0;
    bool started = false;
    for (int i = 0; i < s->num_queue; i++) {
        int n = s->queue[i];
        if (s->rendered[n])
            continue;
        if (s->half[n]) {
            render(s, s->cost_render / 2);
            s->rendered[n] = true;
            s->num_rendered++;
            continue;
        }
        if (!started) {
            started = true;
            render(s, s->cost_render / 2);
            s->half[n] = true;
        }
        s->queue[kept++] = n;
    }
    s->num_queue = kept;
}

static void draw(struct sim *s)
{
    struct vo_frame *f = &s->frame;
    int n = f->frame_id;
    double offset = f->vsync_offset;
    if (f->num_vsyncs > 1)
        f->vsync_offset += s->vsync;
    f->num_vsyncs--;
    f->repeat = true;

    // The player prepares the next frame during the last draw.
    bool queued = !f->num_vsyncs;
    if (queued)
        queue_frame(s, 1);

    // Draw
    if (s->num >= s->depth)
        s->t = MPMAX(s->t, s->shown[s->num - s->depth]);
    if (s->enable)
        mp_late_frames_acquired(&s->lf, &(struct mp_late_frames_fns)
                                {s, sim_now, sim_done, sim_idle});
    s->t += MS(0.6);
    for (int i = MPMAX(s->last_pushed + 1, n); i < n + LOOKAHEAD; i++) {
        s->last_pushed = i;
        if (s->num_queue < 4 && !s->lf.active && !s->no_prepare)
            s->queue[s->num_queue++] = i;
    }
    bool interpolate = !s->paced && !s->lf.active;
    int need[2] = {n, n};
    double media = n * s->duration;
    if (interpolate) {
        media += offset;
        need[0] = MPMAX(floor(media / s->duration), 0);
        need[1] = need[0] + 1;
    }
    double cost = s->cost_show;
    for (int i = 0; i < 2; i++) {
        if (s->rendered[need[i]])
            continue;
        cost += s->cost_render / (s->half[need[i]] ? 2 : 1);
        s->rendered[need[i]] = true;
        s->num_rendered++;
    }
    if (s->spike && s->t > s->next_spike) {
        s->next_spike = s->t + MS(1000);
        cost += s->spike;
    }
    render(s, cost);
    double done = s->gpu;
    s->done[s->num] = done;
    if (s->enable) {
        const struct mp_late_frames_fns fns = {s, sim_now, sim_submitted, sim_idle};
        mp_late_frames_submitted(&s->lf, s->t);
        mp_late_frames_finish(&s->lf, &fns);
    }

    // Present
    double prev = s->num ? s->shown[s->num - 1] : -s->refresh;
    double shown;
    int skipped;
    if (s->paced) {
        int64_t slot = s->num ? s->slot + 1 + s->planned_skip : 0;
        if (s->t > slot * s->vsync) {
            slot = MPMAX(slot, (int64_t) (s->t / s->vsync));
        } else {
            s->t = slot * s->vsync;
        }
        skipped = s->num ? slot - s->slot - 1 : 0;
        s->slot = slot;
        s->base = MPMAX(s->t, slot * s->vsync);
        shown = MPMAX(MPMAX(s->t, done), prev + s->refresh);
    } else {
        double plan = s->num ? s->base + s->vsync : s->t + s->depth * s->vsync;
        plan = ceil(plan / s->refresh - 0.01) * s->refresh;
        if (s->planned_skip)
            s->t = MPMAX(s->t, plan - 0.85 * s->vsync);
        skipped = s->planned_skip;
        while (plan < s->t) {
            plan += s->vsync;
            skipped++;
        }
        shown = MPMAX(MPMAX(s->t, done), prev + s->refresh / 2);
        shown = ceil(shown / s->refresh) * s->refresh;
        s->base = plan;
        // An unexpected delay is only known once it was visible. In late mode the
        // D3D12 context does not look for them.
        s->planned[s->num] = plan;
        s->shift[s->num] = s->total_shift;
        s->shown[s->num] = shown;
        int last = s->num;
        while (last >= 0 && s->shown[last] > s->t)
            last--;
        if (last >= 0 && !s->lf.active) {
            double late = s->shown[last] - s->planned[last] -
                          (s->total_shift - s->shift[last]);
            if (late > s->vsync / 2) {
                s->total_shift += late;
                s->base += late;
                skipped += lrint(late / s->vsync);
            }
        }
    }
    s->done[s->num] = done;
    s->shown[s->num] = shown;
    s->media[s->num] = media;
    s->frame_no[s->num] = n;
    s->rendered_until[s->num] = s->num_rendered;
    s->num++;
    s->num_active += s->lf.active;
    if (s->enable)
        mp_late_frames_presented(&s->lf);
    prepare(s);

    int residual = skipped - s->planned_skip;
    if (residual > 0 && s->enable)
        mp_late_frames_missed(&s->lf);
    s->planned_skip = 0;
    if (!queued)
        vo_frame_absorb_slots(f, residual);
}

static void run(struct sim *s, double seconds)
{
    const struct mp_late_frames_fns fns = {s, sim_now, sim_done, sim_idle};
    s->refresh = MS(1000 / 143.96);
    if (!s->paced) {
        s->vsync = s->refresh;
    } else if (!s->vsync) {
        int m = MS(1000) * s->duration / (MS(1000) * s->refresh * 1.02);
        s->vsync = s->duration / MPMAX(m, 1);
    }
    double end = s->t + MS(1000) * seconds;
    if (!s->started) {
        s->last_pushed = -1;
        s->next_spike = MS(1000);
        queue_frame(s, 0);
    }
    while (s->t < end && s->num < MAX_PRESENTS) {
        struct vo_frame *f = &s->frame;
        if (f->num_vsyncs < 1) {
            s->t += MS(0.05);
            queue_frame(s, 0);
            continue;
        }
        if (s->enable && s->base) {
            int skip = mp_late_frames_plan(&s->lf, &fns,
                &(struct mp_late_frames_draw) {
                    .display_time = s->base + s->vsync,
                    .vsync = s->vsync,
                    .duration = s->duration,
                    .num_vsyncs = f->num_vsyncs,
                    .first = !f->repeat,
                    .can_drop = true,
                    .paced = s->paced,
                    .interpolated = !s->paced,
                });
            skip = vo_frame_absorb_slots(f, skip);
            s->base += skip * s->vsync;
            s->planned_skip += skip;
            if (f->num_vsyncs < 1) {
                s->num_dropped += !f->repeat;
                continue;
            }
        }
        draw(s);
    }
}

struct result {
    double fps;         // different pictures per second
    double mismatch;    // average |video time - real time| between two of them
    double position;    // RMS error of the video position
    double longest;     // longest time that a picture was visible
    double load;        // frames rendered per visible frame
};

static struct result evaluate(struct sim *s, double from)
{
    struct result r = {0};
    double t0 = 0, m0 = 0, sum = 0, sum2 = 0, first = 0;
    int num = 0, frames = 0, last_frame = -1, rendered = -1;
    for (int i = 0; i < s->num; i++) {
        if (s->shown[i] < from)
            continue;
        if (rendered < 0)
            rendered = s->rendered_until[i];
        if (s->frame_no[i] != last_frame)
            frames++;
        last_frame = s->frame_no[i];
        if (num && fabs(s->media[i] - m0) < 1)
            continue;
        double t = s->shown[i], m = s->media[i];
        if (num) {
            assert_true(m > m0);
            r.mismatch += fabs((m - m0) - (t - t0)) / 1e6;
            r.longest = MPMAX(r.longest, (t - t0) / 1e6);
        } else {
            first = t;
        }
        double e = (m - t) / 1e6;
        sum += e;
        sum2 += e * e;
        num++;
        t0 = t;
        m0 = m;
    }
    r.fps = (num - 1) / ((t0 - first) / 1e9);
    r.mismatch /= num - 1;
    r.position = sqrt(MPMAX(sum2 / num - (sum / num) * (sum / num), 0));
    r.load = (double) (s->num_rendered - rendered) / MPMAX(frames, 1);
    return r;
}

static struct sim s; // too large for the stack
static bool no_prepare;

static struct result play(double fps, double cost, double spike, bool paced,
                          int depth, bool enable)
{
    s = (struct sim) {
        .no_prepare = no_prepare,
        .duration = MS(1000 / fps),
        .paced = paced,
        .depth = depth,
        .cost_render = MS(cost),
        .cost_show = MS(0.8),
        .spike = MS(spike),
        .enable = enable,
        .seed = 1,
    };
    run(&s, 9);
    // Without anything rendered ahead it can take a while until this is noticed.
    struct result r = evaluate(&s, MS(no_prepare ? 6500 : 4000));
    printf("%s, depth %d, %3.0f fps, %2.0f ms%s, late mode %s %3.0f%%: %5.1f fps, "
           "position error %5.1f ms, longest %5.1f ms, %.2f renders per frame\n",
           paced ? "VRR  " : "fixed", depth, fps, cost, spike ? " + spikes" : "",
           enable ? "on " : "off", 100.0 * s.num_active / s.num, r.fps,
           r.position, r.longest, r.load);
    fflush(stdout); // an assertion would lose it
    return r;
}

// A GPU that is too slow for the video causes stutter, but nothing else.
static void test_overload(void)
{
    static const double cases[][2] = { // fps, ms per frame
        {24, 50}, {24, 70}, {60, 18}, {60, 24}, {60, 40}, {120, 10}, {120, 16},
    };
    for (int n = 0; n < 4 * MP_ARRAY_SIZE(cases); n++) {
        const double fps = cases[n / 4][0], cost = cases[n / 4][1];
        const bool paced = n & 1;
        const int depth = n & 2 ? 6 : 2;
        struct result old = play(fps, cost, 0, paced, depth, false);
        struct result new = play(fps, cost, 0, paced, depth, true);
        const double refresh = s.refresh / 1e6;

        // The picture belongs to the time at which it is visible. What is left is
        // that the video has no frame for exactly this time.
        assert_true(new.position <= 0.3 * 1000 / fps + 2);
        // No long gaps, and close to what the GPU can do
        assert_true(new.longest <= 1.1 * cost + 2 * refresh);
        assert_true(new.fps >= 0.85 * 1000 / (cost + 0.8));
        // What this is about. Nothing rendered ahead is nothing rendered in vain.
        if (!no_prepare) {
            assert_true(old.position >= 1.5 * new.position);
            assert_true(new.fps >= 0.95 * old.fps);
        }
        // Nothing is rendered in vain
        assert_true(new.load <= 1.01);
        // The audio is not affected
        assert_true(fabs(s.av_diff) < MS(30));
    }
}

static void test_normal_load(void)
{
    static const double cases[][3] = { // fps, ms per frame, ms per spike
        {24, 20, 0}, {24, 30, 0}, {60, 12, 0}, {120, 7, 0}, {24, 20, 30},
    };
    for (int n = 0; n < 4 * MP_ARRAY_SIZE(cases); n++) {
        const double *c = cases[n / 4];
        play(c[0], c[1], c[2], n & 1, n & 2 ? 6 : 2, true);
        assert_int_equal(s.num_active, 0);
    }

    // Rendering ahead is what hides these.
    struct result r = play(60, 12, 30, false, 6, true);
    assert_int_equal(s.num_active, 0);
    if (!no_prepare)
        assert_true(r.longest <= s.refresh / 1e6 + 0.1);
}

static void test_recovery(void)
{
    for (int paced = 0; paced < 2; paced++) {
        play(60, 24, 0, paced, 6, true);
        assert_true(s.lf.active);
        assert_int_equal(s.lf.exit_delay, MP_LATE_FRAMES_EXIT_NS);

        s.cost_render = MS(6);
        run(&s, 2);
        assert_false(s.lf.active);
        double from = s.t;
        run(&s, 3);
        struct result r = evaluate(&s, from + MS(500));
        assert_true(r.fps >= 59.5 && r.position < 1);

        // Do not go back and forth between both modes.
        s.cost_render = MS(24);
        run(&s, 2);
        assert_true(s.lf.active);
        assert_int_equal(s.lf.exit_delay, 2 * MP_LATE_FRAMES_EXIT_NS);

        // Costs almost all of the time, so this would only start over.
        s.cost_render = MS(15.5);
        run(&s, 6);
        assert_true(s.lf.active);
    }
}

// The decisions one by one, with a GPU that is done when the test says so
struct gpu {
    int64_t now, done;
};

static int64_t gpu_now(void *priv)
{
    return ((struct gpu *) priv)->now;
}

static bool gpu_done(void *priv, int age, int64_t timeout)
{
    struct gpu *g = priv;
    if (g->done > g->now)
        g->now = MPMIN(g->now + timeout, g->done);
    return g->done <= g->now;
}

static bool gpu_idle(void *priv)
{
    return gpu_done(priv, 0, 0);
}

static bool gpu_busy(void *priv)
{
    return false;
}

static void test_plan(void)
{
    struct gpu g = {.now = MS(1000)};
    const struct mp_late_frames_fns fns = {&g, gpu_now, gpu_done, gpu_idle};
    struct mp_late_frames lf = {.active = true};
    struct mp_late_frames_draw d = {
        .vsync = MS(10),
        .duration = MS(20),
        .num_vsyncs = 2,
        .first = true,
        .can_drop = true,
    };

    // The first one has nothing to go by, and takes 34 ms.
    d.display_time = MS(1010);
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 0);
    mp_late_frames_submitted(&lf, g.now);
    g.done = MS(1034);
    mp_late_frames_finish(&lf, &fns);
    mp_late_frames_presented(&lf);
    assert_true(g.now <= MS(1010));

    // A repeat is not needed, and nothing waits for the GPU because of it.
    int64_t now = g.now;
    d.display_time = MS(1020);
    d.num_vsyncs = 1;
    d.first = false;
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 1);
    assert_int_equal(g.now, now);

    // The next frame would be done at 1068, which is too late for both of its
    // refreshes at 1030 and 1040. The one after that is visible from 1050 to 1060.
    d.num_vsyncs = 2;
    d.first = true;
    d.display_time = MS(1030);
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 2);
    assert_int_equal(g.now, MS(1034));
    d.display_time = MS(1050);
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 2);
    // Then there is one that will make it to its first refresh.
    d.display_time = MS(1070);
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 0);
    // If it could be visible one refresh earlier, only that is skipped.
    d.display_time = MS(1060);
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 1);

    // Frames that must not be dropped are shown no matter what.
    d.display_time = MS(1040);
    d.can_drop = false;
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 1);
    d.can_drop = true;
    // Neither is anything dropped if the last picture is too old.
    g.now = MS(1200);
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 1);

    // After a seek there is nothing to wait for. The GPU is still as slow.
    mp_late_frames_reset(&lf);
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 0);
    assert_true(lf.active);

    // An unknown frame duration must not reset calm_since or block late-mode exit.
    lf = (struct mp_late_frames) {
        .active = true,
        .exit_delay = MP_LATE_FRAMES_EXIT_NS,
        .costs = { MS(5), MS(5), MS(5) },
        .num_costs = 3,
    };
    g.now = MS(2000);
    d.display_time = MS(2010);
    d.duration = MS(20);
    mp_late_frames_plan(&lf, &fns, &d);
    assert_int_equal(lf.calm_since, MS(2000));
    g.now = MS(2500);
    d.duration = 0;
    mp_late_frames_plan(&lf, &fns, &d);
    assert_int_equal(lf.calm_since, MS(2000));
    assert_true(lf.active);
    g.now = MS(3000);
    d.duration = MS(20);
    mp_late_frames_plan(&lf, &fns, &d);
    assert_false(lf.active);

    // Degenerate vsync values must not divide by zero or produce NaN.
    lf = (struct mp_late_frames) { .active = true };
    d.vsync = 0;
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 0);
    d.vsync = NAN;
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 0);
    d.vsync = MS(10);

    // Extreme display-time gaps (> LONG_MAX refreshes on 32-bit LLP64 long)
    // must clamp cleanly without overflowing.
    lf = (struct mp_late_frames) {
        .active = true,
        .num_presents = 1,
        .last_done = INT64_C(100000000000000000),
    };
    lf.presents[0] = (struct mp_late_frames_present) {
        .display_time = INT64_C(100000000000000000),
        .checked = true,
    };
    g.now = lf.last_done;
    g.done = lf.last_done;
    d.display_time = MS(1000);
    d.num_vsyncs = 3;
    d.first = true;
    d.can_drop = true;
    assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 3);

    // Window resize clears stale resolution-dependent costs and resets exit
    // backoff while staying in late mode until the new size proves fast.
    lf = (struct mp_late_frames) {
        .active = true,
        .exit_delay = MP_LATE_FRAMES_EXIT_MAX_NS,
        .exit_time = MS(1500),
        .costs = { MS(30), MS(30), MS(30) },
        .num_costs = 3,
    };
    mp_late_frames_resized(&lf);
    assert_true(lf.active);
    assert_int_equal(lf.num_costs, 0);
    assert_int_equal(lf.exit_delay, MP_LATE_FRAMES_EXIT_NS);
    assert_int_equal(lf.exit_time, 0);
}

// Regression: vo_frame stores vsync_interval and ideal_frame_duration in
// seconds, while mp_late_frames expects nanoseconds. Using vo_frame_to_late_draw()
// must keep max_block in real vsync units (not truncated to 0 ns) and allow
// late mode to exit once GPU cost falls below 85% of the frame duration.
static void test_vo_frame_units(void)
{
    struct gpu g = {.now = MS(1000), .done = MS(1000)};
    const struct mp_late_frames_fns fns = {&g, gpu_now, gpu_done, gpu_busy};
    struct mp_late_frames lf = {0};

    // Normal 60 fps on 144 Hz with continuous GPU pipeline activity (e.g.
    // prepare_frames_ahead keeping idle()==false) where every frame finishes
    // well before display_time, plus a 1 ms acquire wait, must never trip late
    // mode (passing raw seconds truncated max_block to 0 ns and marked every
    // acquired frame late).
    for (int n = 0; n < 200; n++) {
        struct vo_frame vf = {
            .display_synced = true,
            .vsync_interval = 1.0 / 144.0,
            .ideal_frame_duration = 1.0 / 60.0,
            .num_vsyncs = 2,
            .can_drop = true,
            .repeat = false,
        };
        struct mp_late_frames_draw d =
            vo_frame_to_late_draw(&vf, g.now + MS(14), true, false);
        assert_int_equal(mp_late_frames_plan(&lf, &fns, &d), 0);
        g.now += MS(1); // small acquire wait (< 2 vsyncs = 13.9 ms)
        mp_late_frames_acquired(&lf, &fns);
        mp_late_frames_submitted(&lf, g.now);
        g.done = g.now + MS(5);
        mp_late_frames_finish(&lf, &fns);
        mp_late_frames_presented(&lf);
        g.now += MS(16);
    }
    assert_false(lf.active);

    // When active with 5 ms GPU cost on 60 fps (16.67 ms budget), late mode
    // must exit after MP_LATE_FRAMES_EXIT_NS (passing raw seconds compared
    // 5e6 ns against 0.014 s and prevented exit forever).
    lf = (struct mp_late_frames) {
        .active = true,
        .exit_delay = MP_LATE_FRAMES_EXIT_NS,
        .costs = { MS(5), MS(5), MS(5) },
        .num_costs = 3,
    };
    struct vo_frame vf = {
        .display_synced = true,
        .vsync_interval = 1.0 / 144.0,
        .ideal_frame_duration = 1.0 / 60.0,
        .num_vsyncs = 2,
        .can_drop = true,
        .repeat = false,
    };
    g.now = MS(5000);
    g.done = g.now;
    struct mp_late_frames_draw d =
        vo_frame_to_late_draw(&vf, g.now + MS(14), true, false);
    mp_late_frames_plan(&lf, &fns, &d);
    assert_int_equal(lf.calm_since, MS(5000));
    g.now = MS(6000);
    g.done = g.now;
    d = vo_frame_to_late_draw(&vf, g.now + MS(14), true, false);
    mp_late_frames_plan(&lf, &fns, &d);
    assert_false(lf.active);
}

// If the queue holds all repeats of a frame and nothing else, then the GPU always
// runs out of work right when the next frame can be drawn, no matter how slow it is.
static void test_blocked(void)
{
    struct gpu g = {.now = MS(1000)};
    const struct mp_late_frames_fns fns = {&g, gpu_now, gpu_done, gpu_idle};
    struct mp_late_frames lf = {0};
    for (int blocked = 0; blocked < 2; blocked++) {
        for (int n = 0; n < 60; n++) {
            struct mp_late_frames_draw d = {
                .display_time = g.now + MS(20),
                .vsync = MS(10),
                .duration = MS(40),
                .num_vsyncs = 1,
                .first = true,
                .can_drop = true,
            };
            assert_false(lf.active);
            mp_late_frames_plan(&lf, &fns, &d);
            if (lf.active)
                break;
            // Either wait until the GPU is done and the queue has room again, or
            // for the next frame from a slow decoder.
            if (blocked)
                g.now = MPMAX(g.now, g.done);
            mp_late_frames_acquired(&lf, &fns);
            mp_late_frames_submitted(&lf, g.now);
            g.done = g.now + MS(50);
            mp_late_frames_finish(&lf, &fns);
            mp_late_frames_presented(&lf);
            g.now += blocked ? MS(1) : MS(60);
        }
        assert_int_equal(lf.active, blocked);
    }
}

int main(void)
{
    test_plan();
    test_vo_frame_units();
    test_blocked();
    for (int n = 0; n < 2; n++) {
        no_prepare = n;
        test_overload();
        test_normal_load();
        test_recovery();
    }
    return 0;
}
