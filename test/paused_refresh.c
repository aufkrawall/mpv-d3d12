/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

// Runs the pacing against a simulated swapchain and clock. Nothing in here
// depends on how fast the machine is.

#include "test_utils.h"
#include "video/out/paused_refresh.h"

#define VSYNC INT64_C(6944444) // 144 Hz

struct sim {
    int depth;          // presents that can be queued, 0 = never block
    int64_t cost;       // time for drawing and presenting
    uint32_t stall_seed; // now and then lose the CPU for a few refreshes
    bool no_limit;      // draw without asking
};

struct result {
    int64_t draws;
    int64_t empty;      // refreshes that had nothing new to show, after the first
    int64_t waited;     // time spent waiting although a buffer was free
    double rate;
    bool reported;
};

// 0 to 0xffff
static int64_t next_random(uint32_t *seed)
{
    *seed = *seed * 1664525 + 1013904223;
    return *seed >> 16;
}

static struct result run(struct sim s, int refreshes)
{
    struct result r = {0};
    struct mp_paused_refresh pr = {.active = true};
    int64_t now = 1000 * VSYNC, last_draw = 0;
    int64_t next_refresh = now + VSYNC / 3;
    int64_t end = now + refreshes * VSYNC;
    int queued = 0;

    #define ADVANCE(t) do {                         \
        now = (t);                                  \
        while (next_refresh <= now) {               \
            if (queued) {                           \
                queued--;                           \
            } else if (r.draws) {                   \
                r.empty++;                          \
            }                                       \
            next_refresh += VSYNC;                  \
        }                                           \
    } while (0)

    while (now < end) {
        int64_t wait = mp_paused_refresh_wait(now, last_draw, VSYNC);
        if (wait && !s.no_limit) {
            assert_true(wait > now);
            r.waited += wait - now;
            ADVANCE(wait);
            continue;
        }
        // Time would stand still without any limit.
        assert_true(r.draws < 100 * (int64_t) refreshes);
        last_draw = now;
        int64_t cost = s.cost;
        if (s.stall_seed) {
            if (next_random(&s.stall_seed) < 0x1000)
                cost += next_random(&s.stall_seed) * 10 * VSYNC / 0x10000;
        }
        ADVANCE(now + cost);
        while (s.depth && queued >= s.depth)
            ADVANCE(next_refresh);
        queued += !!s.depth;
        r.draws++;
        r.reported |= mp_paused_refresh_drawn(&pr, last_draw);
    }
    r.rate = mp_paused_refresh_rate(&pr);
    return r;
}

int main(void)
{
    const double display = 1e9 / VSYNC;

    for (int depth = 1; depth <= 6; depth++) {
        // One present for each refresh, however long the draw takes as long as
        // it fits. Until the queue is full, there can be a few more.
        for (int64_t cost = 0; cost < VSYNC * 9 / 10; cost += VSYNC / 10) {
            struct result r = run((struct sim) {.depth = depth, .cost = cost}, 1440);
            assert_int_equal(r.empty, 0);
            assert_true(r.draws >= 1439 && r.draws <= 1441 + depth);
            assert_float_equal(r.rate, display, 0.01 * display);
            // It drains while it is being filled.
            assert_true(r.waited <= (depth + 1) * VSYNC);
            assert_true(r.reported);
        }

        // Too slow for the display: never wait on top of that.
        for (int64_t cost = VSYNC; cost < VSYNC * 5; cost += VSYNC / 3) {
            struct result r = run((struct sim) {.depth = depth, .cost = cost}, 1440);
            assert_int_equal(r.waited, 0);
            assert_float_equal(r.rate, 1e9 / cost, 0.01 * display);
        }

        // On a busy machine, the limit must not cost any refresh that would have
        // been in time without it.
        int64_t total = 0;
        for (uint32_t seed = 1; seed <= 200; seed++) {
            struct sim s = {
                .depth = depth,
                .cost = VSYNC * (seed % 9) / 10,
                .stall_seed = seed,
            };
            struct result r = run(s, 720);
            s.no_limit = true;
            struct result best = run(s, 720);
            total += best.empty;
            // The stalls hit other draws, so this can only compare the amount.
            assert_true(r.empty <= best.empty + best.empty / 4 + 8);
            assert_true(r.rate <= 1.02 * display);
        }
        assert_true(total > 0);
    }

    // A present that does not block can not spin, but is not slowed down to less
    // than the refresh rate either.
    struct result r = run((struct sim) {.depth = 0}, 1440);
    assert_float_equal(r.rate, 2 * display, 0.01 * display);

    // Nothing to divide by, and an unknown refresh rate.
    struct mp_paused_refresh pr = {0};
    assert_float_equal(mp_paused_refresh_rate(&pr), 0, 0);
    assert_false(mp_paused_refresh_drawn(&pr, 5));
    assert_float_equal(mp_paused_refresh_rate(&pr), 0, 0);
    // Two presents are one interval.
    assert_false(mp_paused_refresh_drawn(&pr, 5 + 10000000));
    assert_float_equal(mp_paused_refresh_rate(&pr), 100, 1e-9);
    assert_int_equal(mp_paused_refresh_wait(100, 100, 0), 0);
    assert_int_equal(mp_paused_refresh_wait(100, 100, 1), 0);
    assert_int_equal(mp_paused_refresh_wait(100, 90, 40), 110);
    assert_int_equal(mp_paused_refresh_wait(110, 90, 40), 0);
    return 0;
}
