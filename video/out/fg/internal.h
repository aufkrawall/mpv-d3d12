/*
 * Frame generation: shared plumbing between the op implementations.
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

// Not part of the op interface: the dispatch and binding helpers every op file
// shares. See ops.h for what the ops themselves do.

#pragma once

#include "ops.h"

// One workgroup covers this many texels of a flat 1D dispatch. 64 keeps a
// full wave busy on every vendor without over-subscribing shared memory.
#define GROUP_SIZE 64

#define FG_STR_(x) #x
#define FG_STR(x) FG_STR_(x)

// Every op addresses a flat 1D index space, but D3D12 caps a dispatch at 65535
// workgroups per dimension and a 4K tensor needs far more than that - a single
// full-resolution warp is already 391k groups. So the flat grid is folded into
// two dimensions and unfolded again in the shader. `fg_gridw` carries the fold
// width because HLSL has no gl_NumWorkGroups equivalent that survives the
// SPIR-V translation.
//
// One line on purpose: a GLSL #define does not continue across a newline.
#define FG_INDEX_PRELUDE                                                    \
    "#define FG_INDEX (int(gl_WorkGroupID.y) * fg_gridw * "                 \
    FG_STR(GROUP_SIZE) " + int(gl_GlobalInvocationID.x))\n"

struct fg_grid {
    int w, h;
};

// Fold `groups` workgroups into a 2D grid. The height is made as small as it
// can be, then the width is trimmed to match, so the grid overshoots by fewer
// than `h` groups. Every op guards its own index, so an overshooting group
// simply does nothing.
struct fg_grid fg_grid_for(struct fg_ops *ops, size_t groups);

// The grid a flat 1D shader over `count` texels needs. Computed before the
// shader is built, because its width is a shader variable.
struct fg_grid fg_grid_1d(struct fg_ops *ops, size_t count);

bool fg_dispatch_grid(struct fg_ops *ops, pl_shader sh, struct fg_grid g,
                      pl_timer timer);

// r32f: the one format D3D12 guarantees for both typed UAV load and store,
// which is what makes a single-component texel buffer safe everywhere.
pl_fmt fg_texel_fmt(pl_gpu gpu);

// Bind a tensor for writing. Texel storage carries no length in the shader,
// which is the whole reason this is a texel buffer and not an SSBO.
struct pl_shader_desc fg_desc_store(const char *name,
                                    const struct fg_tensor_buf *t);

// Bind a buffer for reading.
//
// Deliberately texel *storage* with readonly access, not texel uniform:
// libplacebo caps `uniform` buffers at max_ubo_size, which is 64 KiB on D3D12,
// and both the weights (22 MB) and any real-resolution tensor blow straight
// through that. Texel storage is bounded by max_ssbo_size instead. Reading an
// r32f imageBuffer needs typed UAV load, which D3D12 guarantees for exactly
// the 32-bit single-component formats - hence r32f throughout.
struct pl_shader_desc fg_desc_load(const char *name, pl_buf buf);

// Op self-tests, split by what they cover. Each is written against an
// independent implementation rather than a shared helper, so an indexing or
// layout mistake in one does not cancel in the other.
bool fg_selftest_channels(struct fg_ops *ops);
bool fg_selftest_conv(struct fg_ops *ops);
bool fg_selftest_convt(struct fg_ops *ops);
bool fg_selftest_warp_resize(struct fg_ops *ops);
