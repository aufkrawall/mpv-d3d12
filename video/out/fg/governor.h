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

#pragma once

#include <stdbool.h>
#include <stdint.h>

enum fg_governor_action {
    FG_GOV_NONE = 0,
    FG_GOV_REPEAT_UP,
    FG_GOV_DIV_UP,
    FG_GOV_DISABLED,
    FG_GOV_PROBE,
    FG_GOV_DIV_DOWN,
    FG_GOV_REPEAT_DOWN,
    FG_GOV_RESET,
};

struct fg_governor {
    bool configured;
    bool enabled;
    bool disabled;
    float budget;
    float user_ratio_cap;
    float ratio_cap;
    float source_ratio;
    int user_div;
    int div;

    double ema_ns;
    unsigned ema_samples;
    uint64_t signature;
    unsigned over_boundaries;
    unsigned under_boundaries;
    unsigned cooldown;
    unsigned disabled_boundaries;
};

// Reconfigures only when a user-facing input changed; ordinary render option
// updates leave the learned state intact.
void fg_governor_configure(struct fg_governor *g, bool enabled, float budget,
                           float ratio_cap, int div);

void fg_governor_measure(struct fg_governor *g, uint64_t total_ns,
                         unsigned samples);

// Called for every synthesis callback. Decisions are made only when the source
// signature changes, so quality never changes part-way through a source frame.
enum fg_governor_action fg_governor_boundary(struct fg_governor *g,
                                              uint64_t signature,
                                              float source_ratio,
                                              unsigned repeat,
                                              double display_period_ns);
