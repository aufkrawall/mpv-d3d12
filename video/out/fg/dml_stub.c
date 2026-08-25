/*
 * Frame generation: DirectML stub for non-D3D12 builds.
 *
 * This file is part of mpv.
 */

#include "dml.h"

struct fg_dml *fg_dml_create(struct fg_ops *ops)
{
    return NULL;
}

void fg_dml_destroy(struct fg_dml **dml)
{
    *dml = NULL;
}

uint64_t fg_dml_memory_bytes(const struct fg_dml *dml)
{
    return 0;
}

bool fg_dml_conv2d(struct fg_dml *dml, struct fg_tensor_buf *dst,
                   const struct fg_tensor_buf *src,
                   const struct fg_conv_desc *desc)
{
    return false;
}

bool fg_dml_conv2d_join(struct fg_dml *dml, struct fg_tensor_buf *dst,
                        const struct fg_tensor_buf *const *srcs, int num_srcs,
                        const struct fg_conv_desc *desc)
{
    return false;
}
