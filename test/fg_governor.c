/* Copyright (C) 2026 the mpv developers
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 */

#include <math.h>

#include "test_utils.h"
#include "video/out/fg/governor.h"

static unsigned repeat_for(const struct fg_governor *g, float ratio)
{
    if (ratio <= g->ratio_cap)
        return 1;
    return (unsigned) ceilf(ratio / g->ratio_cap);
}

static enum fg_governor_action drive_over(struct fg_governor *g,
                                           uint64_t *signature)
{
    for (int i = 0; i < 1000; i++) {
        fg_governor_measure(g, 7000000, 1);
        enum fg_governor_action action = fg_governor_boundary(
            g, ++*signature, 10.0f, repeat_for(g, 10.0f), 4000000.0);
        if (action != FG_GOV_NONE)
            return action;
    }
    assert_true(false);
    return FG_GOV_NONE;
}

static enum fg_governor_action drive_under(struct fg_governor *g,
                                            uint64_t *signature)
{
    for (int i = 0; i < 2000; i++) {
        fg_governor_measure(g, 1000, 1);
        enum fg_governor_action action = fg_governor_boundary(
            g, ++*signature, 10.0f, repeat_for(g, 10.0f), 4000000.0);
        if (action != FG_GOV_NONE)
            return action;
    }
    assert_true(false);
    return FG_GOV_NONE;
}

int main(void)
{
    struct fg_governor g = {0};
    fg_governor_configure(&g, true, 0.1f, 8.0f, 1);
    assert_true(g.enabled);
    assert_float_equal(g.ratio_cap, 8.0, 1e-6);
    assert_int_equal(g.div, 1);

    uint64_t signature = 1;
    assert_int_equal(fg_governor_boundary(&g, signature, 10.0f, 2,
                                          4000000.0), FG_GOV_NONE);

    assert_int_equal(drive_over(&g, &signature), FG_GOV_REPEAT_UP);
    assert_int_equal(repeat_for(&g, 10.0f), 3);
    assert_int_equal(drive_over(&g, &signature), FG_GOV_REPEAT_UP);
    assert_int_equal(repeat_for(&g, 10.0f), 4);
    assert_int_equal(drive_over(&g, &signature), FG_GOV_DIV_UP);
    assert_int_equal(g.div, 2);
    assert_int_equal(drive_over(&g, &signature), FG_GOV_DIV_UP);
    assert_int_equal(g.div, 4);
    assert_int_equal(drive_over(&g, &signature), FG_GOV_DISABLED);
    assert_true(g.disabled);

    enum fg_governor_action action = FG_GOV_NONE;
    for (int i = 0; i < 200 && action == FG_GOV_NONE; i++) {
        action = fg_governor_boundary(&g, ++signature, 10.0f,
                                      repeat_for(&g, 10.0f), 4000000.0);
    }
    assert_int_equal(action, FG_GOV_PROBE);
    assert_false(g.disabled);

    // Recovery restores working resolution before unique-image cadence.
    assert_int_equal(drive_under(&g, &signature), FG_GOV_DIV_DOWN);
    assert_int_equal(g.div, 2);
    assert_int_equal(drive_under(&g, &signature), FG_GOV_DIV_DOWN);
    assert_int_equal(g.div, 1);
    assert_int_equal(drive_under(&g, &signature), FG_GOV_REPEAT_DOWN);
    assert_int_equal(repeat_for(&g, 10.0f), 3);
    assert_int_equal(drive_under(&g, &signature), FG_GOV_REPEAT_DOWN);
    assert_int_equal(repeat_for(&g, 10.0f), 2);

    // A material source/display ratio change starts from the user's quality
    // settings; carrying an emergency divisor from a previous display mode
    // would silently leave quality degraded forever.
    g.div = 4;
    g.ratio_cap = 2.0f;
    assert_int_equal(fg_governor_boundary(&g, ++signature, 2.0f, 1,
                                          4000000.0), FG_GOV_RESET);
    assert_int_equal(g.div, 1);
    assert_float_equal(g.ratio_cap, 8.0, 1e-6);
    assert_false(g.disabled);

    // A user option change resets all learned degradation immediately.
    fg_governor_configure(&g, true, 0.5f, 3.0f, 1);
    assert_int_equal(g.div, 1);
    assert_float_equal(g.ratio_cap, 3.0, 1e-6);
    assert_false(g.disabled);

    // Disabling the governor leaves the user's static quality choices intact.
    fg_governor_configure(&g, false, 0.5f, 3.0f, 2);
    assert_false(g.enabled);
    assert_int_equal(g.div, 2);
    assert_float_equal(g.ratio_cap, 3.0, 1e-6);
    return 0;
}
