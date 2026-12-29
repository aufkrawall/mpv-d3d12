/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

// When a simulated display refreshes, and which refresh shows a present. Used by the
// test swapchain (test_swapchain.h). Times are ticks of any clock, which the callers
// supply, so that this can be tested without waiting.

struct mp_display_sim {
    double period;      // between two refreshes at the maximum rate
    double max_period;  // a variable refresh rate display repeats the image after this
    bool follows;       // tearing presents trigger a refresh (VRR)
    bool dynamic;       // the others as well, see struct mp_d3d12_dynamic_input

    // The refresh that the following ones are counted from
    int64_t base_time;
    uint32_t base_count;
    bool variable;      // refreshes are triggered by presents
    uint32_t shown;     // refresh that has shown the last present
    uint32_t flips;
};

struct mp_display_refresh {
    int64_t time;
    uint32_t count;
};

struct mp_display_flip {
    struct mp_display_refresh at;   // refresh that shows the present
    int64_t time;                   // when to flip. Only differs if this tears
    bool variable;
};

// `max_hz` is the fixed rate as well. `min_hz` only matters if `follows` is set.
void mp_display_sim_init(struct mp_display_sim *s, double ticks_per_second,
                         double min_hz, double max_hz, bool follows, int64_t now);

// The last refresh until `now`.
struct mp_display_refresh mp_display_sim_refresh(const struct mp_display_sim *s,
                                                 int64_t now);

// When a present that is ready at `now` is shown. `interval` is the sync interval of
// Present(), and 0 means that it is allowed to tear.
struct mp_display_flip mp_display_sim_plan(const struct mp_display_sim *s,
                                           int64_t now, int interval);

// Do what was planned, not before that time. Returns false if it is too late, because
// the display has repeated the old image meanwhile. Then plan it again.
bool mp_display_sim_flip(struct mp_display_sim *s, const struct mp_display_flip *flip,
                         int64_t now);
