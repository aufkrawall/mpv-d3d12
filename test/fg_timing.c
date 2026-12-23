/* Copyright (C) 2026 the mpv developers
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 */

#include <string.h>

#include "common/common.h"
#include "mpv_talloc.h"
#include "test_utils.h"
#include "video/out/fg/ops.h"
#include "video/out/fg/timing.h"

// Fake timers, so that the test controls when the results become available.
// Like the real ones, each is a queue of results in the order of submission.
#define MAX_RESULTS 16

struct fake_result {
    uint64_t ns;
    int frame;
};

struct pl_timer_t {
    struct fake_result results[MAX_RESULTS];
    int num;
};

static int num_live_timers;
static int gpu_completed; // results of frames up to this one are available

pl_timer pl_timer_create(pl_gpu gpu)
{
    num_live_timers++;
    return talloc_zero(NULL, struct pl_timer_t);
}

void pl_timer_destroy(pl_gpu gpu, pl_timer *timer)
{
    if (*timer)
        num_live_timers--;
    talloc_free(*timer);
    *timer = NULL;
}

uint64_t pl_timer_query(pl_gpu gpu, pl_timer timer)
{
    if (!timer->num || timer->results[0].frame > gpu_completed)
        return 0;
    uint64_t ns = timer->results[0].ns;
    timer->num--;
    memmove(timer->results, timer->results + 1,
            timer->num * sizeof(timer->results[0]));
    return ns;
}

// Every dispatch of frame N takes N * 1000 + its position + 1 nanoseconds.
static uint64_t frame_cost(int frame, int dispatches)
{
    uint64_t sum = 0;
    for (int i = 0; i < dispatches; i++)
        sum += frame * 1000 + i + 1;
    return sum;
}

static void run_frame(struct fg_ops *ops, int frame, int dispatches,
                      uint64_t *ns, unsigned *samples)
{
    fg_timing_begin(ops);
    for (int i = 0; i < dispatches; i++) {
        pl_timer timer = fg_timing_timer(ops);
        if (!timer)
            continue;
        assert_true(timer->num < MAX_RESULTS);
        timer->results[timer->num++] = (struct fake_result) {
            .ns = frame * 1000 + i + 1,
            .frame = frame,
        };
    }
    fg_timing_end(ops, ns, samples);
}

// 24 -> 60 fps alternates between two and three presented images per source
// frame, and only the first synthesis of each pair runs the encoder.
static void test_varying_dispatch_count(struct fg_ops *ops)
{
    static const int counts[] = {50, 30, 50, 30, 30};
    const int latency = 2;
    int measured = 0;
    gpu_completed = 0;

    for (int frame = 1; frame <= 100; frame++) {
        uint64_t ns = 0;
        unsigned samples = 0;
        gpu_completed = frame - latency;
        run_frame(ops, frame, counts[frame % MP_ARRAY_SIZE(counts)], &ns, &samples);
        if (frame <= latency) {
            assert_int_equal(samples, 0);
            continue;
        }
        // Exactly the frame that just completed, and only its own dispatches.
        measured++;
        assert_int_equal(samples, 1);
        assert_int_equal(measured, frame - latency);
        assert_int_equal(ns, frame_cost(measured,
                                counts[measured % MP_ARRAY_SIZE(counts)]));
    }
    // One timer per dispatch position of the longest frame. A reset would have
    // recreated them, but never leaks any.
    assert_int_equal(num_live_timers, 50);
    fg_timing_free(ops);
    assert_int_equal(num_live_timers, 0);
}

// Results of several frames that become available at once are all counted.
static void test_burst(struct fg_ops *ops)
{
    uint64_t ns = 0;
    unsigned samples = 0;
    gpu_completed = 0;
    for (int frame = 1; frame <= 4; frame++) {
        run_frame(ops, frame, 10 * frame, &ns, &samples);
        assert_int_equal(samples, 0);
    }
    gpu_completed = 4;
    run_frame(ops, 5, 10, &ns, &samples);
    assert_int_equal(samples, 4);
    assert_int_equal(ns, frame_cost(1, 10) + frame_cost(2, 20) +
                         frame_cost(3, 30) + frame_cost(4, 40));
    fg_timing_free(ops);
}

// A stalled GPU must neither overflow the timers nor misattribute results once
// it catches up.
static void test_stalled_gpu(struct fg_ops *ops)
{
    uint64_t ns = 0, total = 0;
    unsigned samples = 0, num = 0;
    gpu_completed = 0;
    for (int frame = 1; frame <= 40; frame++) {
        run_frame(ops, frame, frame & 1 ? 3 : 5, &ns, &samples);
        assert_int_equal(samples, 0);
    }
    gpu_completed = 1000;
    // The first of these is still skipped, but has to drain the queue.
    for (int frame = 1001; frame <= 1003; frame++) {
        run_frame(ops, frame, 4, &ns, &samples);
        total += ns;
        num += samples;
    }
    uint64_t expected = 0;
    for (int frame = 1; frame <= (int) num; frame++)
        expected += frame_cost(frame, frame & 1 ? 3 : 5);
    assert_true(num > 0);
    assert_int_equal(total, expected);
    fg_timing_free(ops);
}

int main(void)
{
    struct fg_ops *ops = talloc_zero(NULL, struct fg_ops);
    test_varying_dispatch_count(ops);
    test_burst(ops);
    test_stalled_gpu(ops);
    talloc_free(ops);
    return 0;
}
