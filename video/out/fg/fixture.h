/*
 * Frame generation: shared numerical-validation fixture reader.
 *
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "ops.h"

// Fixture layout, matching dump_fixture() in TOOLS/fg-reference.py:
//   char[8] "FGFIX002", u32 w, u32 h, f32 timestep, f32 scale, u32 flow_div,
//   f32 img0[h*w*3], f32 img1[h*w*3], f32 expected[h*w*3]  (NHWC, LE)
struct fg_fixture {
    void *blob;
    size_t size;
    uint32_t w, h, flow_div;
    float timestep, scale;
    size_t plane;
    const float *img0;
    const float *img1;
    const float *expected;
};

bool fg_fixture_load(struct fg_ops *ops, const char *path,
                     struct fg_fixture *fixture);
void fg_fixture_unload(struct fg_fixture *fixture);
