/*
 * Frame generation: tensor ops on libplacebo's compute dispatch.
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

// Interface for the network's tensor ops. The op set and the tensor layout are
// settled; how the storage buffers get declared is not.
//
// BLOCKER, verified in libplacebo `dispatch.c` `add_var()`: a storage buffer
// variable is emitted as `type name[dim_a];`, with the array length baked into
// the shader source, and there is no unsized-array form. Since each layer and
// each resolution implies a different tensor length, that would mean a shader
// recompile per tensor size - unusable for a ~60 layer network whose sizes
// change on every resize. Padding to a fixed maximum is not an option either:
// the largest intermediate at 4K is around 900 MB.
//
// The two ways out, in preference order:
//   1. Teach libplacebo to emit `type name[];` when `dim_a == 0`. Unsized
//      trailing arrays are standard std430 and map to a D3D `RWStructuredBuffer`,
//      so this is a small, contained change - but it still has to survive the
//      GLSL -> SPIR-V -> HLSL -> DXBC path on shader model 5.1.
//   2. Drop to a dedicated D3D12 compute module with raw UAV buffers, which is
//      what llm-wiki/frame-generation.md originally specified. No shader-side
//      array sizing at all, and it unlocks fp16 and wave ops, at the cost of
//      writing the D3D12 object management by hand.
//
// Do not start implementing against this header until that is decided.

#pragma once

#include <stdbool.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include "model.h"

// A tensor living in a storage buffer, NHWC, fp32.
// Element (y, x, c) is at index (y * w + x) * c_stride + c.
//
// Channels are the fastest-varying axis because that is the order a
// convolution accumulates in, so consecutive lanes read consecutive memory.
struct fg_tensor_buf {
    pl_buf buf;
    int w, h, c;
    // Allocated capacity in elements, so a buffer can be reused for a smaller
    // shape without reallocating.
    size_t capacity;
};

enum fg_act {
    FG_ACT_NONE = 0,
    FG_ACT_LRELU,       // LeakyReLU(0.2)
};

struct fg_ops {
    pl_gpu gpu;
    pl_log log;
    pl_dispatch dp;
    // All model weights in one storage buffer, uploaded once at init.
    pl_buf weights;
    const struct fg_model *model;
    bool failed;
};

struct fg_ops *fg_ops_create(void *ta_parent, pl_gpu gpu, pl_log log,
                             const struct fg_model *model);
void fg_ops_destroy(struct fg_ops **ops);

// Allocate/resize a tensor buffer to hold w*h*c floats. Returns false on OOM.
bool fg_tensor_alloc(struct fg_ops *ops, struct fg_tensor_buf *t,
                     int w, int h, int c);
void fg_tensor_free(struct fg_ops *ops, struct fg_tensor_buf *t);

// dst = act(conv2d(src, weight, bias) [* beta + src])
//
// `weight` must be a conv tensor from the model; `beta` may be NULL. When
// `beta` is set the op is a ResConv: the convolution result is scaled per
// channel and added to the input before the activation, which requires
// src and dst to have identical shapes.
bool fg_conv2d(struct fg_ops *ops, struct fg_tensor_buf *dst,
               const struct fg_tensor_buf *src, const char *weight_name,
               int stride, int pad, enum fg_act act, const char *beta_name);

// dst = conv_transpose2d(src, weight, bias), stride 2, pad 1, 4x4 kernel,
// optionally followed by a pixel shuffle of factor 2 folded into the write.
bool fg_conv_transpose2d(struct fg_ops *ops, struct fg_tensor_buf *dst,
                         const struct fg_tensor_buf *src,
                         const char *weight_name, bool pixel_shuffle);

// Bilinear resize of the spatial axes (align_corners=false), matching
// F.interpolate. `scale_mul` multiplies every value, which the pyramid needs
// when it rescales a flow field.
bool fg_resize(struct fg_ops *ops, struct fg_tensor_buf *dst,
               const struct fg_tensor_buf *src, float scale_mul);

// Backward warp with align_corners=true and border padding, matching
// grid_sample. `flow` supplies 2 channels starting at `flow_offset`.
bool fg_warp(struct fg_ops *ops, struct fg_tensor_buf *dst,
             const struct fg_tensor_buf *src,
             const struct fg_tensor_buf *flow, int flow_offset);

// dst[..., dst_offset + i] = src[..., src_offset + i] for i < count.
bool fg_copy_channels(struct fg_ops *ops, struct fg_tensor_buf *dst,
                      int dst_offset, const struct fg_tensor_buf *src,
                      int src_offset, int count);

// Fill `count` channels starting at `dst_offset` with a constant.
bool fg_fill_channels(struct fg_ops *ops, struct fg_tensor_buf *dst,
                      int dst_offset, int count, float value);

// dst = a + b (elementwise, same shape).
bool fg_add(struct fg_ops *ops, struct fg_tensor_buf *dst,
            const struct fg_tensor_buf *a, const struct fg_tensor_buf *b);
