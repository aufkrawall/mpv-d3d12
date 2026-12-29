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

#include <math.h>

#include "common/common.h"
#include "display_sim.h"

void mp_display_sim_init(struct mp_display_sim *s, double ticks_per_second,
                         double min_hz, double max_hz, bool follows, int64_t now)
{
    *s = (struct mp_display_sim) {
        .period = ticks_per_second / max_hz,
        .max_period = ticks_per_second / min_hz,
        .follows = follows,
        .base_time = now,
        // A present count of 0 means unknown.
        .base_count = 1,
        .shown = 1,
    };
}

struct mp_display_refresh mp_display_sim_refresh(const struct mp_display_sim *s,
                                                 int64_t now)
{
    double period = s->variable ? s->max_period : s->period;
    int64_t num = MPMAX((int64_t) floor((now - s->base_time) / period), 0);
    // The other way round can be off by one because of rounding.
    if (s->base_time + llrint((num + 1) * period) <= now)
        num++;
    if (num && s->base_time + llrint(num * period) > now)
        num--;
    return (struct mp_display_refresh) {
        .time = s->base_time + llrint(num * period),
        .count = s->base_count + (uint32_t) num,
    };
}

struct mp_display_flip mp_display_sim_plan(const struct mp_display_sim *s,
                                           int64_t now, int interval)
{
    struct mp_display_refresh last = mp_display_sim_refresh(s, now);
    struct mp_display_flip flip = {0};
    bool dynamic = interval > 0 && s->dynamic;
    // Every third of the presents that are queued does not get a refresh of its own.
    if (dynamic && s->variable && s->flips % 3 == 2 && now < last.time + s->period) {
        flip.at = last;
        flip.time = now;
        flip.variable = true;
        return flip;
    }
    if (interval <= 0 && !s->follows) {
        flip.at = last;
        flip.time = now;
        return flip;
    }
    if (interval <= 0 || dynamic) {
        // The display is waiting for this, but can't exceed its maximum rate.
        flip.at.time = MPMAX(now, last.time + llrint(s->period));
        flip.at.count = last.count + 1;
        flip.variable = true;
    } else if (s->variable) {
        // Back to the fixed rate, starting at the last refresh.
        double num = MPMAX(ceil((now - last.time) / s->period), 1);
        flip.at.time = last.time + llrint(num * s->period);
        flip.at.count = last.count + 1;
    } else {
        flip.at.count = MPMAX(last.count + 1, s->shown + interval);
        flip.at.time = s->base_time +
                       llrint((flip.at.count - s->base_count) * s->period);
    }
    flip.time = flip.at.time;
    return flip;
}

bool mp_display_sim_flip(struct mp_display_sim *s, const struct mp_display_flip *flip,
                         int64_t now)
{
    if (flip->variable || s->variable) {
        struct mp_display_refresh last = mp_display_sim_refresh(s, now);
        if (last.count > flip->at.count ||
            (last.count == flip->at.count && last.time != flip->at.time))
            return false;
        s->base_time = flip->at.time;
        s->base_count = flip->at.count;
        s->variable = flip->variable;
    }
    s->shown = flip->at.count;
    s->flips++;
    return true;
}
