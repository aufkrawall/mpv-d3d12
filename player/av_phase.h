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

#include <math.h>
#include <stdbool.h>

// Phase of the display-sync A/V controller across presentation discontinuities.
// All values are in seconds.
struct av_phase {
    // Added to every measured difference. Only ever contains the step that a
    // change of the presentation clock put into the measurement.
    double offset;
    // The next measurement is defined to equal this value; the difference goes
    // into `offset`.
    bool rebase_pending;
    double rebase_target;
    // The next measurement is a transient and is reported as 0. Unlike a
    // rebase this leaves no trace: if the difference is real, the measurement
    // after that reports it and the controller corrects it.
    bool skip_pending;
    // There was a real measurement since the last restart.
    bool measured;
};

// The VO changed its presentation clock. Video keeps its phase relative to
// audio, only the way it is measured jumps.
static inline void av_phase_clock_changed(struct av_phase *ph, double last)
{
    if (!ph->measured) {
        // Without a real measurement on the old clock there is no phase to
        // preserve. Rebasing to a placeholder would hide an offset for good.
        ph->skip_pending = true;
    } else if (!ph->rebase_pending) {
        // Otherwise it changed again before anything was measured, and the
        // phase to preserve is still the one from before the first change.
        ph->rebase_pending = true;
        ph->rebase_target = last;
    }
}

// Playback restarted (new file or seek).
static inline void av_phase_restarted(struct av_phase *ph)
{
    *ph = (struct av_phase){ .skip_pending = true };
}

// Returns the difference the controller should act on.
static inline double av_phase_update(struct av_phase *ph, double measured)
{
    double diff = measured + ph->offset;
    if (!isfinite(diff))
        return diff;
    if (ph->skip_pending) {
        ph->skip_pending = false;
        return 0;
    }
    ph->measured = true;
    if (ph->rebase_pending) {
        ph->rebase_pending = false;
        ph->offset += ph->rebase_target - diff;
        diff = ph->rebase_target;
    }
    return diff;
}
