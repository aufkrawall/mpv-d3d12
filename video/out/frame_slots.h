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

#include "common/common.h"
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
