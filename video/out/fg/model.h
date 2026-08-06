/*
 * Frame generation: weight blob parsing.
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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Produced by TOOLS/fg-convert-model.py. Keep in sync with TOOLS/fg/blob.py.
#define FG_MODEL_MAGIC "MPVFGNET"
#define FG_MODEL_VERSION 1

enum fg_model_arch {
    FG_ARCH_RIFE_IFNET_425 = 1,
};

enum fg_model_dtype {
    FG_DTYPE_F32 = 0,
    FG_DTYPE_F16 = 1,
};

enum fg_tensor_kind {
    FG_TENSOR_CONV = 0, // [out, kH, kW, in]
    FG_TENSOR_BIAS = 1, // [out]
    FG_TENSOR_BETA = 2, // [channels]
};

struct fg_tensor {
    const char *name;
    enum fg_tensor_kind kind;
    // Conv weights: {out, kH, kW, in}. Bias/beta: {count, 1, 1, 1}.
    uint32_t dims[4];
    // Offset into the blob's tensor data region, and its size in bytes.
    uint64_t offset;
    uint64_t size;
};

struct fg_model {
    enum fg_model_arch arch;
    enum fg_model_dtype dtype;
    struct fg_tensor *tensors;
    int num_tensors;
    // The packed tensor data. Borrowed from the blob passed to fg_model_parse,
    // which must outlive the model.
    const uint8_t *data;
    size_t data_size;
};

// Parse a weight blob. `blob` must outlive the returned model. Returns NULL and
// fills `error` (a static string) on failure. Free with fg_model_free.
struct fg_model *fg_model_parse(void *ta_parent, const uint8_t *blob,
                                size_t size, const char **error);

void fg_model_free(struct fg_model **model);

// Look up a tensor by exact name, or NULL. Linear scan: this runs at init only.
const struct fg_tensor *fg_model_find(const struct fg_model *model,
                                      const char *name);

// Number of float elements in a tensor.
size_t fg_tensor_elems(const struct fg_tensor *t);
