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

// Pacing of the re-presents that keep a variable refresh rate display at its
// full rate while playback is paused, see VOCTRL_GET_PAUSED_REFRESH.
//
// All times are in mp_time_ns() units, the callers supply the current one.

// Report the rate once after this many presents, without waiting for the end.
#define MP_PAUSED_REFRESH_REPORT 120

struct mp_paused_refresh {
    bool active;
    int64_t presents;
    int64_t first, last;    // when the first and the last draw have started
};

// Returns 0 to draw now, or the time to wait for before asking again. `last_draw`
// is the start of the last draw of any kind, `vsync` the time between two
// refreshes (0 if unknown).
//
// The present blocks until the swapchain has a free buffer, and this is what
// paces it to one per refresh. The limit here only matters if it does not block,
// as with a swapchain that is failing or still filling up. It has to stay well
// below one refresh, or it would slow down the display.
int64_t mp_paused_refresh_wait(int64_t now, int64_t last_draw, int64_t vsync);

// Call for each draw with the time it started. Returns whether to report the rate.
bool mp_paused_refresh_drawn(struct mp_paused_refresh *pr, int64_t start);

// Presents per second so far, or 0 if there were not enough yet.
double mp_paused_refresh_rate(const struct mp_paused_refresh *pr);
