/*
 * Frame generation: unavailable ONNX Runtime DirectML backend.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "ort_dml.h"
#include "ops.h"

struct fg_ort *fg_ort_create(struct fg_ops *ops,
                             const char *runtime_dir,
                             const char *model_path,
                             int width, int height,
                             struct fg_tensor_buf *input0,
                             struct fg_tensor_buf *input1,
                             struct fg_tensor_buf *timestep,
                             struct fg_tensor_buf *base_grid,
                             struct fg_tensor_buf *output)
{
    MP_ERR(ops, "frame generation: this build has no ONNX Runtime DirectML "
                "SDK headers; configure -Dort-dml-sdk=<unpacked NuGet>\n");
    return NULL;
}

bool fg_ort_run(struct fg_ort *ort,
                const struct fg_tensor_buf *img0,
                const struct fg_tensor_buf *img1,
                uint64_t *gpu_ns, unsigned *gpu_samples)
{
    return false;
}

void fg_ort_destroy(struct fg_ort **ort)
{
    *ort = NULL;
}
