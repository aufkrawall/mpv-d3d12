/*
 * Frame generation: non-blocking aggregate GPU timing.
 *
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <string.h>

#include "common/common.h"
#include "mpv_talloc.h"

#include "ops.h"
#include "timing.h"

// Backends keep a limited number of results per timer (16 on D3D12). Stay below
// that, so that no result of a tracked frame is ever dropped.
#define MAX_PENDING_FRAMES 8

struct fg_timing {
    pl_timer *timers;
    int num_timers;
    int issued;
    // Dispatch counts of the frames that have not been measured yet, oldest
    // first. The count varies: the first synthesis of a source pair also has to
    // convert and encode it, the following ones reuse that.
    int pending[MAX_PENDING_FRAMES];
    int num_pending;
    bool issuing;
    bool failed;
};

void fg_timing_free(struct fg_ops *ops)
{
    struct fg_timing *t = ops->timing;
    if (!t)
        return;
    for (int i = 0; i < t->num_timers; i++)
        pl_timer_destroy(ops->gpu, &t->timers[i]);
    talloc_free(t);
    ops->timing = NULL;
}

void fg_timing_reset(struct fg_ops *ops)
{
    fg_timing_free(ops);
}

void fg_timing_begin(struct fg_ops *ops)
{
    struct fg_timing *t = ops->timing;
    if (!t) {
        t = talloc_zero(ops, struct fg_timing);
        ops->timing = t;
    }
    t->issued = 0;
    // Skip frames instead of overflowing the timers if the GPU is far behind.
    t->issuing = !t->failed && t->num_pending < MAX_PENDING_FRAMES;
}

pl_timer fg_timing_timer(struct fg_ops *ops)
{
    struct fg_timing *t = ops->timing;
    if (!t || !t->issuing || t->failed)
        return NULL;

    if (t->issued == t->num_timers) {
        MP_TARRAY_GROW(t, t->timers, t->num_timers);
        pl_timer timer = pl_timer_create(ops->gpu);
        if (!timer) {
            t->failed = true;
            t->issuing = false;
            return NULL;
        }
        t->timers[t->num_timers++] = timer;
    }
    return t->timers[t->issued++];
}

void fg_timing_abort(struct fg_ops *ops)
{
    // A partial frame leaves the per-position FIFO queues out of alignment.
    // Recreate the small query objects rather than risk attributing a plausible
    // but wrong duration to a later frame.
    fg_timing_reset(ops);
}

void fg_timing_end(struct fg_ops *ops, uint64_t *total_ns, unsigned *samples)
{
    if (total_ns)
        *total_ns = 0;
    if (samples)
        *samples = 0;

    struct fg_timing *t = ops->timing;
    if (!t || t->failed)
        return;
    // Older frames have to be drained even if this one was not timed.
    if (t->issuing && t->issued)
        t->pending[t->num_pending++] = t->issued;
    t->issuing = false;

    // Frames are measured strictly in order, and each timer returns its results
    // in order. All results of earlier frames are gone by the time a frame is
    // at the head of the queue, so the oldest result of each timer it used is
    // its own. Its last dispatch is a completion marker for the earlier ones,
    // since they were all submitted to the same ordered queue.
    uint64_t sum = 0;
    int complete = 0;
    while (complete < t->num_pending) {
        const int n = t->pending[complete];
        uint64_t last = pl_timer_query(ops->gpu, t->timers[n - 1]);
        if (!last)
            break;
        uint64_t frame = last;
        bool aligned = true;
        for (int i = 0; i < n - 1; i++) {
            uint64_t ns = pl_timer_query(ops->gpu, t->timers[i]);
            if (!ns) {
                aligned = false;
                break;
            }
            frame += ns;
        }
        if (!aligned) {
            MP_WARN(ops, "frame generation: incomplete aggregate GPU timer; "
                         "resetting timing\n");
            fg_timing_reset(ops);
            return;
        }
        sum += frame;
        complete++;
    }
    t->num_pending -= complete;
    memmove(t->pending, t->pending + complete,
            t->num_pending * sizeof(t->pending[0]));
    if (total_ns)
        *total_ns = sum;
    if (samples)
        *samples = complete;
}
