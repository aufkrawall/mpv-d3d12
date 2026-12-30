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

#include <limits.h>
#include <math.h>

#include "common/common.h"
#include "video/out/late_frames.h"
#include "video/out/vo.h"

// The display refreshed `slots` times more than planned while it kept showing
// what was drawn last. For the viewer these were repeats of that frame, so take
// them off the repeats which are still to come. Drawing all of those as well
// would push the video behind the audio, until the player gives up on another
// frame altogether to make up for it.
//
// Returns the number of repeats that were taken off. Whatever is left of `slots`
// is a real delay, for the A/V controller to deal with.
static inline int vo_frame_absorb_slots(struct vo_frame *frame, int64_t slots)
{
    if (!frame->display_synced || slots < 1 || frame->num_vsyncs < 1)
        return 0;
    int taken = MPMIN(slots, frame->num_vsyncs);
    // These describe the next draw. If there is none left they stay at the last
    // planned one, which is what redraws of the frame use (see render_frame()).
    int advance = MPMIN(taken, frame->num_vsyncs - 1);
    frame->vsync_offset += advance * frame->vsync_interval;
    frame->ideal_frame_vsync += advance * frame->ideal_frame_vsync_duration;
    frame->num_vsyncs -= taken;
    return taken;
}

// Preserve the wall-clock lifetime and per-vsync interpolation step of a frame
// that was scheduled on the old display grid (`old_interval`, in ns) when the
// backend changes that grid to `new_interval` (in ns). Without this, e.g. nine
// remaining 240 Hz repeats become nine 100 Hz repeats and hold one picture for
// 90 ms instead of about 38 ms.
//
// `frame->vsync_interval` is stored in seconds (matching player/video.c,
// render_frame(), and vo_frame_absorb_slots()), while `old_interval` and
// `new_interval` are in vo_internal.vsync_interval units (nanoseconds).
static inline void vo_frame_retime_display_grid(struct vo_frame *frame,
                                                double old_interval,
                                                double new_interval)
{
    if (!frame || !frame->display_synced ||
        !isfinite(old_interval) || !isfinite(new_interval) ||
        old_interval <= 1 || new_interval <= 1)
        return;

    if (frame->num_vsyncs > 0) {
        double slots = frame->num_vsyncs * old_interval / new_interval;
        slots = MPCLAMP(slots, 1.0, (double)INT_MAX);
        frame->num_vsyncs = (int) llrint(slots);
    }

    double new_vsync_s = new_interval / 1e9;
    if (isfinite(frame->ideal_frame_vsync_duration)) {
        double scale = (frame->vsync_interval > 0 && isfinite(frame->vsync_interval))
            ? new_vsync_s / frame->vsync_interval
            : new_interval / old_interval;
        frame->ideal_frame_vsync_duration *= scale;
    }
    frame->vsync_interval = new_vsync_s;
}

// Convert a `vo_frame` (whose vsync_interval and ideal_frame_duration are in
// seconds) into the nanosecond-based `mp_late_frames_draw` input expected by
// mp_late_frames_plan().
static inline struct mp_late_frames_draw vo_frame_to_late_draw(
    const struct vo_frame *frame, int64_t display_time,
    bool interpolated, bool paced)
{
    return (struct mp_late_frames_draw) {
        .display_time = display_time,
        .vsync = frame->vsync_interval * 1e9,
        .duration = frame->ideal_frame_duration * 1e9,
        .num_vsyncs = frame->num_vsyncs,
        .first = !frame->repeat,
        .can_drop = frame->can_drop,
        .interpolated = interpolated,
        .paced = paced,
    };
}

// If nothing could be presented, then nothing has waited for the display either,
// and with display-sync there is no other limit to how often the frames are drawn.
// Returns the time until which to wait (not at all if it is over). `last_flip` is
// when the last flip was done.
static inline int64_t vo_frame_no_present_until(bool display_synced,
                                                double vsync_interval,
                                                int64_t last_flip)
{
    if (!display_synced || !isfinite(vsync_interval) || vsync_interval <= 0)
        return 0;
    return last_flip + llrint(MPMIN(vsync_interval, 0.1) * 1e9);
}

// Whether ahead-of-time frame preparation should split PRE and POST across
// consecutive flips (at most one phase per flip) instead of running both in one
// flip. Any cadence with at least ~2 refreshes per source frame (e.g. 24/30/60
// fps on 72/120/144/240 Hz, including all m >= 2 managed-VRR grids) sustains
// full 1-frame-per-source-frame prepare throughput with 1 phase/flip while
// halving peak per-flip GPU work. Cadences near 1 refresh per source frame
// (e.g. 60@60, 120@120, 100@144) need both phases per flip to keep up.
static inline bool vo_frame_split_prepare(const struct vo_frame *frame)
{
    return frame && frame->display_synced &&
           isfinite(frame->vsync_interval) &&
           isfinite(frame->ideal_frame_duration) &&
           frame->vsync_interval > 0 &&
           frame->ideal_frame_duration >= 1.95 * frame->vsync_interval;
}

// Whether the next flip should run at most one phase. With 2 refreshes per frame
// the phases of one frame take every flip, so after a lost flip a single phase
// each time would never catch up again. `phases` is the number of those that are
// still pending: more than the 2 of a new frame means that there is a backlog.
static inline bool vo_prepare_one_phase(bool split, int phases)
{
    return split && phases <= 2;
}
