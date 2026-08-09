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

#pragma once

#include <stdint.h>

#include <libplacebo/gpu.h>

struct fg_ops;

// A pass contains more dispatches than one pl_timer's 16-result queue can
// hold. Assigning one reusable timer to each dispatch position keeps complete
// frames measurable without blocking or overflowing a shared timer.
void fg_timing_begin(struct fg_ops *ops);
pl_timer fg_timing_timer(struct fg_ops *ops);
void fg_timing_abort(struct fg_ops *ops);

// Finish issuing one frame and drain any older frames that have retired. The
// returned total is the sum of GPU dispatch durations, and `samples` is the
// number of complete synthesized frames represented by it.
void fg_timing_end(struct fg_ops *ops, uint64_t *total_ns, unsigned *samples);

// Reconfiguration changes the dispatch sequence, so it must start a fresh
// timing epoch. Free is used when the ops context itself is destroyed.
void fg_timing_reset(struct fg_ops *ops);
void fg_timing_free(struct fg_ops *ops);
