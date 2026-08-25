/*
 * Frame generation: the RIFE IFNet graph.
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

#pragma once

#include <stdint.h>

#include "ops.h"

#define FG_NUM_BLOCKS 5

struct fg_net;

// Create the graph for a fixed working resolution. `scale` is RIFE's --scale:
// it divides the pyramid, so values below 1.0 downsample more and cost less.
//
// `w`/`h` are the real frame size; the graph pads internally to a multiple of
// max(scale_list) * 4, because each block downsamples by its scale, runs a /4
// encoder and upsamples by the scale again, which only returns to the original
// size when the size divides evenly. 1080 is not a multiple of 64, so this is
// not a corner case. With `div` above 1 it is the *inference* size that is
// padded to that multiple, and the output size follows as inference * div, so
// the final upsample is exactly `div` in both axes.
//
// `div` (>= 1) downsamples everything the pyramid sees, including the head
// encoder, leaving only the final backward warp and merge at full resolution.
// At 4K the full-resolution work is most of the cost and all of it scales with
// the square of the divisor, while the flow field is smooth enough to survive
// being computed coarsely - this is the knob that makes 4K affordable.
struct fg_net *fg_net_create(void *ta_parent, struct fg_ops *ops,
                             int w, int h, float scale, int div);

// Variant for the playback bridge. It allocates only the inference pyramid;
// the full-resolution warp and merge are performed directly on textures by
// the caller, so the very large buffer tail is unnecessary.
struct fg_net *fg_net_create_inference(void *ta_parent, struct fg_ops *ops,
                                       int w, int h, float scale, int div);
void fg_net_destroy(struct fg_net **net);

// Forget source-dependent Head features without destroying GPU allocations.
// Call this when queued/rendered source content is invalidated (seek, renderer
// cache flush, format/model change). A zero source token remains cacheable;
// validity is tracked separately.
void fg_net_invalidate(struct fg_net *net);

// Padded full-resolution size, for callers staging buffer input.
void fg_net_padded_size(const struct fg_net *net, int *w, int *h);

// Padded inference size. Texture-backed callers downsample directly to this
// shape, avoiding a full-resolution input tensor when div > 1.
void fg_net_inference_size(const struct fg_net *net, int *w, int *h);

// Run the forward pass. `img0`/`img1` are RGB in [0, 1] at the padded size;
// the interpolated frame is written to `out` (same shape). `timestep` is the
// phase in (0, 1).
bool fg_net_run(struct fg_net *net, struct fg_tensor_buf *out,
                const struct fg_tensor_buf *img0,
                const struct fg_tensor_buf *img1, float timestep);

// Run only the learned pyramid on inference-resolution RGB inputs. The
// returned tensors remain owned by `net` and are valid until its next run.
// Flow is measured in inference pixels; a full-resolution texture tail must
// multiply it by the network divisor while warping the source textures.
bool fg_net_infer(struct fg_net *net,
                  const struct fg_tensor_buf *img0,
                  const struct fg_tensor_buf *img1, float timestep,
                  const struct fg_tensor_buf **out_flow,
                  const struct fg_tensor_buf **out_mask);

// Playback variant with reusable Head features. `token0`/`token1` identify the
// exact converted source tensors, not the interpolation phase. Tokens may be
// zero. The caller must invalidate the net when their meaning can change.
bool fg_net_infer_cached(struct fg_net *net,
                         const struct fg_tensor_buf *img0, uint64_t token0,
                         const struct fg_tensor_buf *img1, uint64_t token1,
                         float timestep,
                         const struct fg_tensor_buf **out_flow,
                         const struct fg_tensor_buf **out_mask);

// Run a fixture written by `TOOLS/fg-reference.py --dump-fixture` and compare
// the result against the reference output element by element.
//
// This is the only check that can catch a forward pass which is wrong but
// plausible-looking, which is precisely what an eyeball check misses. Logs the
// max and mean absolute difference and returns false if the max exceeds `tol`.
bool fg_net_validate(struct fg_ops *ops, const char *path, float tol);

// Time the forward pass at an arbitrary size on synthetic input, and log the
// per-dispatch profile.
//
// The validation fixtures are square and small, because the numpy reference
// has to produce them; the resolution that decides whether this feature is
// viable is the one the user actually plays. Optimising against an
// extrapolation from 512x512 gets the priorities wrong - the cost is not
// uniform in resolution, since the head encoder runs at full resolution
// whatever the pyramid scale is.
bool fg_net_benchmark(struct fg_ops *ops, int w, int h, float scale, int div,
                      int warmup, int iterations, int repetitions);
