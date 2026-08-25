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

// Interface for the network's tensor ops.
//
// Storage is texel buffers, not SSBOs, and that choice is load-bearing.
// libplacebo emits an SSBO variable as `type name[dim_a];` with the array
// length baked into the shader source (`dispatch.c` `add_var()`) and has no
// unsized-array form, so an SSBO would mean a shader recompile for every
// distinct tensor length - unusable for a ~60 layer network whose sizes change
// on every resize. Padding to a fixed maximum is not an option either: the
// largest intermediate at 4K is around 900 MB.
//
// A texel buffer is declared as `uniform imageBuffer name;`, carrying no length
// at all, so one shader serves every tensor size. Both reads and writes bind
// PL_DESC_BUF_TEXEL_STORAGE, differing only in access flags: libplacebo caps a
// texel *uniform* at max_ubo_size, 64 KiB on D3D12, which neither the 22 MB
// weight buffer nor any real-resolution tensor fits under. That does mean
// relying on typed UAV *load*, which D3D12 only guarantees for the 32-bit
// single-component formats - hence r32f throughout.
//
// The cap is `pl_gpu_limits.max_buffer_texels`, 2^27 on D3D12 - 134M texels.
// That covers every tensor provided the full-resolution concatenated block
// input is never materialised; it is instead gathered and resized on the fly by
// the first convolution of each block, which is exact, since bilinear resizing
// is per channel and therefore commutes with concatenation.

#pragma once

#include <stdbool.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include "common/msg.h"
#include "model.h"

// A tensor living in an r32f texel buffer, NHWC, fp32.
// Element (y, x, c) is at texel index (y * w + x) * c + c_index.
//
// Channels are the fastest-varying axis because that is the order a
// convolution accumulates in, so consecutive lanes read consecutive memory.
struct fg_tensor_buf {
    pl_buf buf;
    int w, h, c;
    // Allocated capacity in texels, so a buffer can be reused for a smaller
    // shape without reallocating.
    size_t capacity;
};

enum fg_act {
    FG_ACT_NONE = 0,
    FG_ACT_LRELU,       // LeakyReLU(0.2)
};

struct fg_prof;
struct fg_timing;
struct fg_dml;

enum fg_backend {
    FG_BACKEND_AUTO = 0,
    FG_BACKEND_SHADER,
    FG_BACKEND_DIRECTML,
    FG_BACKEND_ORT_DML,
    FG_BACKEND_FFX,
    FG_BACKEND_NVIDIA_FP4,
};

struct fg_ops {
    pl_gpu gpu;
    pl_log pllog;
    struct mp_log *log;
    pl_dispatch dp;
    // All model weights in one texel buffer, uploaded once at init.
    pl_buf weights;
    const struct fg_model *model;
    bool failed;
    // Per-dispatch GPU timing, allocated on first use. See prof.h.
    struct fg_prof *prof;
    // Continuous non-blocking whole-frame timing. See timing.h.
    struct fg_timing *timing;
    enum fg_backend backend;
    struct fg_dml *dml;
    // Used only by the fixed-shape ORT research backend. Both strings are
    // owned by this talloc context.
    char *model_path;
    char *ort_runtime_dir;
};

struct fg_ops *fg_ops_create(void *ta_parent, pl_gpu gpu, pl_log pllog,
                             struct mp_log *log,
                             const struct fg_model *model,
                             enum fg_backend backend,
                             const char *model_path,
                             const char *ort_runtime_dir);
void fg_ops_destroy(struct fg_ops **ops);

// Verify the texel-buffer compute path actually works on this backend. Called
// by fg_ops_create; exposed so a test can drive it directly.
bool fg_ops_selftest(struct fg_ops *ops);

// Allocate/resize a tensor buffer to hold w*h*c floats. Returns false on OOM.
bool fg_tensor_alloc(struct fg_ops *ops, struct fg_tensor_buf *t,
                     int w, int h, int c);
void fg_tensor_free(struct fg_ops *ops, struct fg_tensor_buf *t);

// Fully resolved convolution. Weights, bias and beta are texel offsets into
// one buffer, which lets a test drive the op without a model.
struct fg_conv_desc {
    pl_buf weights;
    int w_off;          // [out, kH, kW, in]
    int b_off;          // [out]
    int beta_off;       // [out], or -1 for no residual
    int kh, kw, cin, cout;
    int stride, pad;
    enum fg_act act;
};

// dst = act(conv2d(src, w, b) [* beta + src])
//
// With `beta_off` set the op is a ResConv: the convolution result is scaled
// per channel and added to the input before the activation, which requires src
// and dst to have identical shapes.
bool fg_conv2d_raw(struct fg_ops *ops, struct fg_tensor_buf *dst,
                   const struct fg_tensor_buf *src,
                   const struct fg_conv_desc *desc);

// DirectML-only logical channel join followed by a convolution. This exists so
// a full-resolution IFBlock input need not become one enormous typed buffer.
bool fg_conv2d_join(struct fg_ops *ops, struct fg_tensor_buf *dst,
                    const struct fg_tensor_buf *const *srcs, int num_srcs,
                    const char *weight_name, int stride, int pad,
                    enum fg_act act);

// Same, resolving the tensors from the loaded model by name. `beta_name` may
// be NULL. Returns false if a name is missing or the shapes disagree.
bool fg_conv2d(struct fg_ops *ops, struct fg_tensor_buf *dst,
               const struct fg_tensor_buf *src, const char *weight_name,
               int stride, int pad, enum fg_act act, const char *beta_name);

// dst = conv_transpose2d(src, weight, bias), stride 2, pad 1, 4x4 kernel,
// optionally followed by a pixel shuffle of factor 2 folded into the write.
//
// `desc->weights` must point at weights already run through
// fg_convt_rearrange(): the op is implemented as four 2x2 convolutions, one
// per output parity, which needs the kernel taps regrouped by parity.
bool fg_conv_transpose2d(struct fg_ops *ops, struct fg_tensor_buf *dst,
                         const struct fg_tensor_buf *src,
                         const struct fg_conv_desc *desc, bool pixel_shuffle);

// Regroup a [out][4][4][in] transposed-conv kernel by output parity, into
// `fg_convt_weight_elems(cout, cin)` floats. Same total size as the input.
void fg_convt_rearrange(const float *w, int cout, int cin, float *out);
size_t fg_convt_weight_elems(int cout, int cin);

// Bilinear resize of the spatial axes (align_corners=false), matching
// F.interpolate. `scale_mul` multiplies every value, which the pyramid needs
// when it rescales a flow field.
bool fg_resize(struct fg_ops *ops, struct fg_tensor_buf *dst,
               const struct fg_tensor_buf *src, float scale_mul);

// Resize `count` channels of `src` into a channel range of `dst`.
//
// This is how a block's concatenated input gets built: each part is resized
// straight into its slice, so the full-resolution concatenation is never
// materialised. That is exact rather than an approximation, because bilinear
// resizing acts per channel and therefore commutes with concatenation - and it
// is what keeps the largest 4K intermediate under the texel-buffer cap.
bool fg_resize_into(struct fg_ops *ops, struct fg_tensor_buf *dst,
                    int dst_offset, const struct fg_tensor_buf *src,
                    int src_offset, int count, float scale_mul);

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

// dst = a + b (elementwise, same shape). `dst` must not alias `a` or `b`: they
// are bound as separate descriptors, read-only and write-only.
bool fg_add(struct fg_ops *ops, struct fg_tensor_buf *dst,
            const struct fg_tensor_buf *a, const struct fg_tensor_buf *b);

// dst = a * sigmoid(mask) + b * (1 - sigmoid(mask)), the final IFNet merge.
// `mask` is single-channel and broadcast across dst's channels.
bool fg_merge(struct fg_ops *ops, struct fg_tensor_buf *dst,
              const struct fg_tensor_buf *a, const struct fg_tensor_buf *b,
              const struct fg_tensor_buf *mask);
