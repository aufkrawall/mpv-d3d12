/*
 * Frame generation: non-blocking GPU budget governor.
 *
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <math.h>

#include "common/common.h"

#include "governor.h"

#define FG_GOV_OVER_BOUNDARIES 3
#define FG_GOV_UNDER_BOUNDARIES 120
#define FG_GOV_COOLDOWN_BOUNDARIES 12
#define FG_GOV_PROBE_BOUNDARIES 120
#define FG_GOV_MIN_SAMPLES 4

static void reset_measurement(struct fg_governor *g)
{
    g->ema_ns = 0.0;
    g->ema_samples = 0;
    g->over_boundaries = 0;
    g->under_boundaries = 0;
}

void fg_governor_configure(struct fg_governor *g, bool enabled, float budget,
                           float ratio_cap, int div)
{
    if (g->configured && g->enabled == enabled && g->budget == budget &&
        g->user_ratio_cap == ratio_cap && g->user_div == div)
        return;

    *g = (struct fg_governor) {
        .configured = true,
        .enabled = enabled,
        .budget = budget,
        .user_ratio_cap = ratio_cap,
        .ratio_cap = ratio_cap,
        .user_div = div,
        .div = div,
    };
}

void fg_governor_measure(struct fg_governor *g, uint64_t total_ns,
                         unsigned samples)
{
    if (!g->enabled || !samples)
        return;
    double sample = total_ns / (double) samples;
    if (!g->ema_samples) {
        g->ema_ns = sample;
    } else {
        // A short EMA reacts within a few source frames, while the boundary
        // streaks and cooldown below prevent one spike from changing quality.
        g->ema_ns += (sample - g->ema_ns) * 0.125;
    }
    g->ema_samples += samples;
}

static unsigned base_repeat(const struct fg_governor *g, float ratio)
{
    if (!(ratio > 0) || !(g->user_ratio_cap > 0) ||
        ratio <= g->user_ratio_cap)
        return 1;
    return MPMAX(1, (unsigned) ceilf(ratio / g->user_ratio_cap));
}

static float cap_for_repeat(float ratio, unsigned repeat)
{
    // Stay just inside the ceil() bucket. Using ratio/repeat exactly is prone
    // to rounding one ULP above the integer and accidentally adding a repeat.
    return ratio / MPMAX(1.0f, repeat - 0.01f);
}

enum fg_governor_action fg_governor_boundary(struct fg_governor *g,
                                              uint64_t signature,
                                              float source_ratio,
                                              unsigned repeat,
                                              double display_period_ns)
{
    if (!g->enabled || !signature)
        return FG_GOV_NONE;

    bool ratio_changed = g->source_ratio > 0 && source_ratio > 0 &&
        fabsf(source_ratio / g->source_ratio - 1.0f) > 0.05f;
    if (!g->source_ratio || ratio_changed) {
        bool degraded = g->disabled || g->div != g->user_div ||
                        g->ratio_cap != g->user_ratio_cap;
        g->source_ratio = source_ratio;
        g->ratio_cap = g->user_ratio_cap;
        g->div = g->user_div;
        g->disabled = false;
        g->disabled_boundaries = 0;
        g->signature = signature;
        g->cooldown = FG_GOV_COOLDOWN_BOUNDARIES;
        reset_measurement(g);
        return degraded ? FG_GOV_RESET : FG_GOV_NONE;
    }

    if (signature == g->signature)
        return FG_GOV_NONE;
    g->signature = signature;

    if (g->disabled) {
        if (++g->disabled_boundaries < FG_GOV_PROBE_BOUNDARIES)
            return FG_GOV_NONE;
        g->disabled_boundaries = 0;
        g->disabled = false;
        g->cooldown = FG_GOV_COOLDOWN_BOUNDARIES;
        reset_measurement(g);
        return FG_GOV_PROBE;
    }

    if (g->cooldown)
        g->cooldown--;
    if (g->ema_samples < FG_GOV_MIN_SAMPLES || !(display_period_ns > 0))
        return FG_GOV_NONE;

    repeat = MPMAX(repeat, 1);
    double allowance = display_period_ns * g->budget * repeat;
    bool over = g->ema_ns > allowance * 1.10;
    bool under = g->ema_ns < allowance * 0.55;
    g->over_boundaries = over ? g->over_boundaries + 1 : 0;
    g->under_boundaries = under ? g->under_boundaries + 1 : 0;
    if (over)
        g->under_boundaries = 0;
    if (under)
        g->over_boundaries = 0;
    if (g->cooldown)
        return FG_GOV_NONE;

    if (g->over_boundaries >= FG_GOV_OVER_BOUNDARIES) {
        unsigned base = base_repeat(g, source_ratio);
        unsigned max_repeat = MPMIN((unsigned) ceilf(source_ratio), base + 2);
        g->over_boundaries = 0;
        g->under_boundaries = 0;
        g->cooldown = FG_GOV_COOLDOWN_BOUNDARIES;

        if (repeat < max_repeat) {
            g->ratio_cap = MPMIN(g->ratio_cap,
                                 cap_for_repeat(source_ratio, repeat + 1));
            return FG_GOV_REPEAT_UP;
        }
        if (g->div < 4) {
            g->div *= 2;
            reset_measurement(g);
            return FG_GOV_DIV_UP;
        }
        g->disabled = true;
        g->disabled_boundaries = 0;
        return FG_GOV_DISABLED;
    }

    if (g->under_boundaries >= FG_GOV_UNDER_BOUNDARIES) {
        unsigned base = base_repeat(g, source_ratio);
        g->over_boundaries = 0;
        g->under_boundaries = 0;
        g->cooldown = FG_GOV_COOLDOWN_BOUNDARIES;

        if (g->div > g->user_div) {
            g->div /= 2;
            if (g->div < g->user_div)
                g->div = g->user_div;
            reset_measurement(g);
            return FG_GOV_DIV_DOWN;
        }
        if (repeat > base) {
            unsigned target = repeat - 1;
            g->ratio_cap = target <= base
                ? g->user_ratio_cap
                : MPMIN(g->user_ratio_cap,
                        cap_for_repeat(source_ratio, target));
            return FG_GOV_REPEAT_DOWN;
        }
    }

    return FG_GOV_NONE;
}
