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

#include "common/common.h"
#include "mpv_talloc.h"

#include "ops.h"
#include "timing.h"

struct fg_timing {
    pl_timer *timers;
    int num_timers;
    int issued;
    int frame_dispatches;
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
    t->issuing = !t->failed;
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
    if (!t || !t->issuing || t->failed || !t->issued) {
        if (t)
            t->issuing = false;
        return;
    }
    t->issuing = false;

    if (!t->frame_dispatches) {
        t->frame_dispatches = t->issued;
    } else if (t->issued != t->frame_dispatches) {
        MP_WARN(ops, "frame generation: dispatch count changed from %d to %d; "
                     "resetting GPU timing\n",
                t->frame_dispatches, t->issued);
        fg_timing_reset(ops);
        return;
    }

    // The last dispatch is a completion marker for every earlier timer on the
    // same ordered queue. Once its oldest result is visible, one result from
    // every preceding timer belongs to the same synthesized frame.
    const int n = t->frame_dispatches;
    uint64_t sum = 0;
    unsigned complete = 0;
    for (;;) {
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
    if (total_ns)
        *total_ns = sum;
    if (samples)
        *samples = complete;
}
