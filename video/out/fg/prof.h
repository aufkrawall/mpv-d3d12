/*
 * Frame generation: per-dispatch GPU profiling.
 *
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

// Where the time in a forward pass actually goes, per dispatch.
//
// A pl_timer keeps only 16 result slots and silently drops the oldest, so one
// shared timer cannot measure a pass that issues a hundred dispatches. Each
// profiled dispatch therefore gets its own timer, and they are all drained
// once at the end. Timers are pooled across passes, so repeated profiling does
// not churn query heaps.
//
// This is a developer path: it is off unless fg_prof_begin() was called, and
// when it is off fg_prof_timer() returns NULL and nothing is recorded.

#pragma once

#include <libplacebo/gpu.h>

#include "osdep/compiler.h"

struct fg_ops;

// Begin collecting. Drains any stale results first, so a report that was never
// collected cannot leak into this one.
void fg_prof_begin(struct fg_ops *ops);

// Query every timer issued since fg_prof_begin(), aggregate by label and log a
// table sorted by total GPU time. Must be called once the work has actually
// completed - after a blocking readback - or unfinished timers read as zero.
// Stops collecting.
void fg_prof_report(struct fg_ops *ops, const char *what);

void fg_prof_free(struct fg_ops *ops);

// A timer to attach to the next dispatch. During developer profiling this is
// a labelled one-shot timer; during playback it feeds the aggregate runtime
// tracker. Returns NULL when neither mode is collecting.
// Identical labels are summed in the report, so callers should put the shape
// in the label - the same op at two resolutions costs very different amounts.
pl_timer fg_prof_timer(struct fg_ops *ops, const char *fmt, ...)
    MP_PRINTF_ATTRIBUTE(2, 3);
