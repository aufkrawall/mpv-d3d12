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

#include <string.h>

#include "mpv_talloc.h"

#include "model.h"

// Layout written by TOOLS/fg/blob.py. Every offset in the blob is validated
// against the actual size before use: this data is linked into the binary
// today, but the format is also what a user-supplied model would arrive in,
// and a malformed blob must fail cleanly rather than read out of bounds.
#define HEADER_SIZE 40
#define ENTRY_SIZE  40

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) |
           ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static uint64_t rd_u64(const uint8_t *p)
{
    return (uint64_t) rd_u32(p) | ((uint64_t) rd_u32(p + 4) << 32);
}

size_t fg_tensor_elems(const struct fg_tensor *t)
{
    if (t->kind == FG_TENSOR_CONV) {
        return (size_t) t->dims[0] * t->dims[1] * t->dims[2] * t->dims[3];
    }
    return t->dims[0];
}

// Whether the dimensions are well-formed, and describe at most `max` elements.
// Once this passed, fg_tensor_elems() can't overflow.
static bool check_dims(const struct fg_tensor *t, uint64_t max)
{
    uint64_t elems = 1;
    for (int d = 0; d < 4; d++) {
        if (!t->dims[d] || t->dims[d] > max / elems)
            return false;
        if (d > 0 && t->kind != FG_TENSOR_CONV && t->dims[d] != 1)
            return false;
        elems *= t->dims[d];
    }
    return true;
}

struct fg_model *fg_model_parse(void *ta_parent, const uint8_t *blob,
                                size_t size, const char **error)
{
    const char *dummy;
    if (!error)
        error = &dummy;
    *error = NULL;

    if (size < HEADER_SIZE) {
        *error = "blob is too small to contain a header";
        return NULL;
    }
    if (memcmp(blob, FG_MODEL_MAGIC, 8) != 0) {
        *error = "not a frame generation model blob (bad magic)";
        return NULL;
    }

    uint32_t version    = rd_u32(blob + 8);
    uint32_t arch       = rd_u32(blob + 12);
    uint32_t dtype      = rd_u32(blob + 16);
    uint32_t count      = rd_u32(blob + 20);
    uint32_t table_off  = rd_u32(blob + 24);
    uint32_t names_off  = rd_u32(blob + 28);
    uint32_t data_off   = rd_u32(blob + 32);
    uint32_t data_size  = rd_u32(blob + 36);

    if (version != FG_MODEL_VERSION) {
        *error = "unsupported model blob version";
        return NULL;
    }
    if (arch != FG_ARCH_RIFE_IFNET_425) {
        *error = "unsupported model architecture";
        return NULL;
    }
    if (dtype != FG_DTYPE_F32 && dtype != FG_DTYPE_F16) {
        *error = "unsupported model weight dtype";
        return NULL;
    }
    if (!count || count > (1u << 20)) {
        *error = "implausible tensor count";
        return NULL;
    }
    // Every region must lie inside the blob, and the table must not overlap
    // the names or data that follow it.
    if ((uint64_t) table_off + (uint64_t) count * ENTRY_SIZE > names_off ||
        names_off > data_off ||
        (uint64_t) data_off + data_size > size)
    {
        *error = "model blob regions are out of range";
        return NULL;
    }

    struct fg_model *m = talloc_zero(ta_parent, struct fg_model);
    m->arch = arch;
    m->dtype = dtype;
    m->num_tensors = count;
    m->tensors = talloc_zero_array(m, struct fg_tensor, count);
    m->data = blob + data_off;
    m->data_size = data_size;

    size_t elem_size = dtype == FG_DTYPE_F16 ? 2 : 4;

    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = blob + table_off + (size_t) i * ENTRY_SIZE;
        uint32_t name_off = rd_u32(e);
        uint32_t kind     = rd_u32(e + 4);
        struct fg_tensor *t = &m->tensors[i];
        for (int d = 0; d < 4; d++)
            t->dims[d] = rd_u32(e + 8 + 4 * d);
        t->offset = rd_u64(e + 24);
        t->size   = rd_u64(e + 32);

        if (kind > FG_TENSOR_BETA) {
            *error = "unknown tensor kind";
            goto fail;
        }
        t->kind = kind;

        // Names live in a NUL-terminated string blob; make sure the terminator
        // is actually inside it before treating the offset as a C string.
        if (names_off + (size_t) name_off >= data_off) {
            *error = "tensor name offset out of range";
            goto fail;
        }
        const char *name = (const char *) blob + names_off + name_off;
        if (!memchr(name, '\0', data_off - names_off - name_off)) {
            *error = "unterminated tensor name";
            goto fail;
        }
        t->name = name;

        // The sum of both can wrap around, so don't compute it.
        if (t->size > data_size || t->offset > data_size - t->size) {
            *error = "tensor data out of range";
            goto fail;
        }
        if (!check_dims(t, data_size / elem_size) ||
            t->size != fg_tensor_elems(t) * elem_size)
        {
            *error = "tensor size does not match its dimensions";
            goto fail;
        }
    }

    return m;

fail:
    talloc_free(m);
    return NULL;
}

void fg_model_free(struct fg_model **model)
{
    if (*model) {
        talloc_free(*model);
        *model = NULL;
    }
}

const struct fg_tensor *fg_model_find(const struct fg_model *model,
                                      const char *name)
{
    for (int i = 0; i < model->num_tensors; i++) {
        if (strcmp(model->tensors[i].name, name) == 0)
            return &model->tensors[i];
    }
    return NULL;
}
