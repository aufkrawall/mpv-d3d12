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

// Playback on a GPU that cannot finish the frames in time.
//
// Normally every frame is drawn for the refresh right after the previous one,
// some refreshes ahead, along with work for the frames that follow. This does
// not work out if the GPU is too slow: each picture becomes visible at some
// later time than the one it was made for, the player notices only after that
// and drops several frames in a row to catch up, and the GPU has already spent
// time on those. The motion then alternates between tiny steps and long jumps.
//
// In late mode, a frame is drawn for the time at which the GPU will be done
// with it. Refreshes that would be missed are skipped beforehand, and a frame
// that would only become visible after its time is up is not rendered at all.
// Frames are drawn only once. The display keeps showing them by itself, and the
// GPU can start with the next one right away instead. What remains is the stutter
// caused by the missing frames.
//
// All times are in mp_time_ns() units.

#define MP_LATE_FRAMES_PRESENTS 16
#define MP_LATE_FRAMES_COSTS 3

// Late mode starts once this many of the last 8 frames were late, and the GPU was
// busy all the time. Single slow frames are none of its business, rendering ahead
// exists to hide them. Neither is a GPU that is just late at the wrong moments.
#define MP_LATE_FRAMES_ENTER 5
// It ends if rendering every frame would take the GPU less than this part of the
// time (which has to leave some room for drawing them repeatedly), ...
#define MP_LATE_FRAMES_EXIT_LOAD 0.85
// ... for this long. Doubled (up to the maximum) each time that late mode had to
// start again soon after.
#define MP_LATE_FRAMES_EXIT_NS INT64_C(1000000000)
#define MP_LATE_FRAMES_EXIT_MAX_NS INT64_C(32000000000)
#define MP_LATE_FRAMES_RELAPSE_NS INT64_C(10000000000)
// There are always some stalls after starting and seeking.
#define MP_LATE_FRAMES_GRACE_NS INT64_C(1000000000)
// A queued present has to arrive this much later than the refresh before it (in
// refreshes), or it might become visible with that one.
#define MP_LATE_FRAMES_REFRESH_MARGIN 0.15
// Show something at least this often, no matter how late it is.
#define MP_LATE_FRAMES_MAX_GAP_NS INT64_C(100000000)

struct mp_late_frames_fns {
    void *priv;
    int64_t (*now)(void *priv);
    // Whether the GPU has finished what was presented `age` presents ago (0 is
    // the last one). Waits for it up to `timeout_ns`.
    bool (*frame_done)(void *priv, int age, int64_t timeout_ns);
    // Whether the GPU has nothing left to do at all.
    bool (*idle)(void *priv);
};

// The draw that is about to start
struct mp_late_frames_draw {
    int64_t display_time;   // the refresh it is meant for
    double vsync;           // time between two refreshes
    double duration;        // time between two video frames
    int num_vsyncs;         // refreshes left for this frame, with this one
    bool first;             // the frame has not been drawn yet
    bool can_drop;          // the frame may be left out completely
    bool interpolated;      // every draw shows something new, not just the first
    bool paced;             // presents are held back until their time, and may
                            // become visible between two refreshes if late
};

struct mp_late_frames_present {
    int64_t display_time;   // 0 if unknown
    int64_t start;          // when the GPU could start with it, or 0
    bool first;             // first one of its video frame
    bool changed;           // does not show the same as the one before
    bool checked;
};

struct mp_late_frames {
    bool active;

    // Ring of the last presents, `num_presents` is the total number.
    struct mp_late_frames_present presents[MP_LATE_FRAMES_PRESENTS];
    uint64_t num_presents;
    struct mp_late_frames_present next;
    int64_t planned_at;     // when `next` was set
    int64_t max_block;      // longest normal wait for a buffer after that
    int64_t present_at;     // when it should be presented
    int64_t record_time;    // CPU time needed for a draw
    uint8_t history;        // bit mask of the last 8 frames, 1 = was late
    int64_t history_start;  // first call after a reset
    bool late, idle;        // same for the current frame

    int64_t costs[MP_LATE_FRAMES_COSTS]; // last GPU times for a frame
    int num_costs;          // total number of those
    int64_t last_done;      // when the GPU was done with the last present, or 0

    int64_t calm_since;
    int64_t exit_delay;
    int64_t exit_time;
};

// Forget about the presents so far (seeks, new swapchain). What was learned about
// the speed of the GPU is kept.
void mp_late_frames_reset(struct mp_late_frames *lf);

// Forget about the presents so far AND clear resolution-dependent GPU cost
// history and exit backoff (output resize). Keeps late mode active if it was
// already active so a resize to a still-slow size does not flap, while a resize
// to a faster size can exit after MP_LATE_FRAMES_EXIT_NS instead of waiting up
// to MP_LATE_FRAMES_EXIT_MAX_NS with stale costs.
void mp_late_frames_resized(struct mp_late_frames *lf);

// Call before each draw. Returns the number of refreshes that have to be skipped
// before it, at most `num_vsyncs`: in this case do not draw, and call this again
// for what comes next. Waits for the GPU in late mode, otherwise always returns 0
// immediately.
int mp_late_frames_plan(struct mp_late_frames *lf,
                        const struct mp_late_frames_fns *fns,
                        const struct mp_late_frames_draw *draw);

// Call when the draw has got its buffer, before any commands are submitted.
void mp_late_frames_acquired(struct mp_late_frames *lf,
                             const struct mp_late_frames_fns *fns);

// Call when the commands of the draw were submitted to the GPU.
void mp_late_frames_submitted(struct mp_late_frames *lf, int64_t now);

// Call after that, right before the present. Waits for the GPU as long as this
// does not delay the present.
void mp_late_frames_finish(struct mp_late_frames *lf,
                           const struct mp_late_frames_fns *fns);

// Call for each present.
void mp_late_frames_presented(struct mp_late_frames *lf);

// The GPU time that a frame takes in late mode, or 0 if unknown.
int64_t mp_late_frames_cost(const struct mp_late_frames *lf);

// Call if refreshes were missed without having been skipped on purpose.
void mp_late_frames_missed(struct mp_late_frames *lf);
