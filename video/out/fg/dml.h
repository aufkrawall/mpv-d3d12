/*
 * Frame generation: low-level DirectML convolution backend.
 *
 * This file is part of mpv.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

struct fg_conv_desc;
struct fg_dml;
struct fg_ops;
struct fg_tensor_buf;

#ifdef __cplusplus
extern "C" {
#endif

struct fg_dml *fg_dml_create(struct fg_ops *ops);
void fg_dml_destroy(struct fg_dml **dml);
uint64_t fg_dml_memory_bytes(const struct fg_dml *dml);

// Execute one dense FP32 NHWC convolution. Residual ConvBlocks are compiled
// as a DirectML graph: conv -> channel beta multiply -> input add -> LReLU.
bool fg_dml_conv2d(struct fg_dml *dml, struct fg_tensor_buf *dst,
                   const struct fg_tensor_buf *src,
                   const struct fg_conv_desc *desc);

// Concatenate NHWC tensors logically and feed the result straight into a
// convolution graph. DirectML may keep the join virtual, avoiding the D3D12
// typed-buffer texel limit for the full-resolution 28-channel IFBlock input.
bool fg_dml_conv2d_join(struct fg_dml *dml, struct fg_tensor_buf *dst,
                        const struct fg_tensor_buf *const *srcs, int num_srcs,
                        const struct fg_conv_desc *desc);

#ifdef __cplusplus
}
#endif
