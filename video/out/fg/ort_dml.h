/*
 * Frame generation: ONNX Runtime DirectML research backend.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

struct fg_ops;
struct fg_tensor_buf;
struct fg_ort;

#ifdef __cplusplus
extern "C" {
#endif

// Create a fixed-shape RIFE session. All tensors remain caller-owned D3D12
// buffers; ORT receives borrowed external-allocation wrappers for them.
struct fg_ort *fg_ort_create(struct fg_ops *ops,
                             const char *runtime_dir,
                             const char *model_path,
                             int width, int height,
                             struct fg_tensor_buf *input0,
                             struct fg_tensor_buf *input1,
                             struct fg_tensor_buf *timestep,
                             struct fg_tensor_buf *base_grid,
                             struct fg_tensor_buf *output);

// Enqueue inference on libplacebo's exact DIRECT queue. The input pointers
// select which of the two cached endpoint tensors is bound as img0/img1.
// Completed timestamp samples are returned without waiting on the CPU.
bool fg_ort_run(struct fg_ort *ort,
                const struct fg_tensor_buf *img0,
                const struct fg_tensor_buf *img1,
                uint64_t *gpu_ns, unsigned *gpu_samples);

void fg_ort_destroy(struct fg_ort **ort);

#ifdef __cplusplus
}
#endif
