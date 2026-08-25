/*
 * Frame generation: texture-backed playback synthesis.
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

#include <libplacebo/renderer.h>

#include "ops.h"

struct fg_synth;

// Run RIFE for one libplacebo synthesis callback. The state is created lazily
// and rebuilt when the source size or quality knobs change. Returning false is
// deliberately non-fatal: libplacebo will present the nearest real frame.
bool fg_synth_run(struct fg_synth **state, void *ta_parent,
                  struct fg_ops *ops, const struct pl_synth_params *params,
                  float scale, int div,
                  uint64_t *gpu_ns, unsigned *gpu_samples);

// Validate the complete texture bridge and inference path against the same
// fixture used by fg_net_validate(). This intentionally includes hardware
// sampling, the flow/mask texture seam and the final full-resolution tail.
bool fg_synth_validate(struct fg_ops *ops, const char *path, float tol);

// Drop source/input and Head-feature cache keys while retaining allocations.
// Used for seeks, renderer cache flushes, and live rendering-option changes.
void fg_synth_invalidate(struct fg_synth *state);

void fg_synth_destroy(struct fg_synth **state);
