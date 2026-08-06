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

#include <math.h>
#include <string.h>

#include <libplacebo/shaders/custom.h>

#include "common/common.h"
#include "mpv_talloc.h"

#include "ops.h"

// One workgroup covers this many texels of a flat 1D dispatch. 64 keeps a
// full wave busy on every vendor without over-subscribing shared memory.
#define GROUP_SIZE 64

static pl_fmt find_texel_fmt(pl_gpu gpu, enum pl_fmt_caps caps)
{
    // r32f: the one format D3D12 guarantees for both typed UAV load and store,
    // which is what makes a single-component texel buffer safe everywhere.
    return pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, caps);
}

struct fg_ops *fg_ops_create(void *ta_parent, pl_gpu gpu, pl_log pllog,
                             struct mp_log *log,
                             const struct fg_model *model)
{
    struct fg_ops *ops = talloc_zero(ta_parent, struct fg_ops);
    ops->gpu = gpu;
    ops->pllog = pllog;
    ops->log = log;
    ops->model = model;

    pl_fmt store = find_texel_fmt(gpu, PL_FMT_CAP_TEXEL_STORAGE);
    pl_fmt load = find_texel_fmt(gpu, PL_FMT_CAP_TEXEL_UNIFORM);
    if (!store || !load) {
        MP_ERR(ops, "no r32f texel buffer format; frame generation needs "
                    "typed buffer load and store\n");
        goto fail;
    }
    if (!gpu->limits.compute_queues) {
        MP_ERR(ops, "no compute shader support\n");
        goto fail;
    }

    ops->dp = pl_dispatch_create(pllog, gpu);
    if (!ops->dp)
        goto fail;

    // Prove the texel-buffer compute path before anything depends on it. It
    // goes GLSL -> SPIR-V -> HLSL -> DXBC on this backend, and a silently
    // mistranslated buffer access would surface as a subtly wrong picture
    // rather than an error. Refusing to start is much easier to diagnose.
    if (!fg_ops_selftest(ops))
        goto fail;

    if (model) {
        // Weights are uploaded once and never touched again.
        size_t elems = model->data_size / 4;
        ops->weights = pl_buf_create(gpu, pl_buf_params(
            .size = model->data_size,
            .format = load,
            .uniform = true,
            .initial_data = model->data,
        ));
        if (!ops->weights) {
            MP_ERR(ops, "failed uploading %zu weight elements\n", elems);
            goto fail;
        }
    }
    return ops;

fail:
    fg_ops_destroy(&ops);
    return NULL;
}

void fg_ops_destroy(struct fg_ops **p_ops)
{
    struct fg_ops *ops = *p_ops;
    if (!ops)
        return;
    if (ops->weights)
        pl_buf_destroy(ops->gpu, &ops->weights);
    pl_dispatch_destroy(&ops->dp);
    talloc_free(ops);
    *p_ops = NULL;
}

bool fg_tensor_alloc(struct fg_ops *ops, struct fg_tensor_buf *t,
                     int w, int h, int c)
{
    size_t texels = (size_t) w * h * c;
    if (!texels || texels > ops->gpu->limits.max_buffer_texels) {
        MP_ERR(ops, "tensor %dx%dx%d needs %zu texels, limit is %zu\n",
               w, h, c, texels,
               (size_t) ops->gpu->limits.max_buffer_texels);
        return false;
    }

    if (t->buf && t->capacity >= texels) {
        t->w = w; t->h = h; t->c = c;
        return true;
    }

    fg_tensor_free(ops, t);
    pl_fmt fmt = find_texel_fmt(ops->gpu, PL_FMT_CAP_TEXEL_STORAGE |
                                          PL_FMT_CAP_TEXEL_UNIFORM);
    if (!fmt)
        return false;
    // Both flags: a tensor is read through a texel-uniform binding
    // (samplerBuffer) and written through a texel-storage one (imageBuffer),
    // and libplacebo validates each binding against the matching flag.
    t->buf = pl_buf_create(ops->gpu, pl_buf_params(
        .size = texels * sizeof(float),
        .format = fmt,
        .uniform = true,
        .storable = true,
        .host_readable = true,
    ));
    if (!t->buf) {
        MP_ERR(ops, "failed allocating a %zu texel tensor\n", texels);
        return false;
    }
    t->capacity = texels;
    t->w = w; t->h = h; t->c = c;
    return true;
}

void fg_tensor_free(struct fg_ops *ops, struct fg_tensor_buf *t)
{
    if (t->buf)
        pl_buf_destroy(ops->gpu, &t->buf);
    *t = (struct fg_tensor_buf) {0};
}

// Bind a tensor for writing. Texel storage carries no length in the shader,
// which is the whole reason this is a texel buffer and not an SSBO.
static struct pl_shader_desc desc_store(const char *name,
                                        const struct fg_tensor_buf *t)
{
    return (struct pl_shader_desc) {
        .desc = {
            .name = name,
            .type = PL_DESC_BUF_TEXEL_STORAGE,
            .access = PL_DESC_ACCESS_WRITEONLY,
        },
        .binding.object = t->buf,
    };
}

static struct pl_shader_desc desc_load(const char *name, pl_buf buf)
{
    return (struct pl_shader_desc) {
        .desc = {
            .name = name,
            .type = PL_DESC_BUF_TEXEL_UNIFORM,
            .access = PL_DESC_ACCESS_READONLY,
        },
        .binding.object = buf,
    };
}

// Dispatch a flat 1D compute shader over `count` texels.
static bool dispatch_1d(struct fg_ops *ops, pl_shader sh, size_t count)
{
    int groups = (int) ((count + GROUP_SIZE - 1) / GROUP_SIZE);
    return pl_dispatch_compute(ops->dp, pl_dispatch_compute_params(
        .shader = &sh,
        .dispatch_size = { groups, 1, 1 },
    ));
}

bool fg_fill_channels(struct fg_ops *ops, struct fg_tensor_buf *dst,
                      int dst_offset, int count, float value)
{
    if (dst_offset < 0 || count <= 0 || dst_offset + count > dst->c)
        return false;

    size_t pixels = (size_t) dst->w * dst->h;
    pl_shader sh = pl_dispatch_begin(ops->dp);

    struct pl_shader_desc descs[] = { desc_store("fg_dst", dst) };
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_pixels"), .data = &(int) { (int) pixels } },
        { .var = pl_var_int("fg_stride"), .data = &dst->c },
        { .var = pl_var_int("fg_offset"), .data = &dst_offset },
        { .var = pl_var_int("fg_count"),  .data = &count },
        { .var = pl_var_float("fg_value"), .data = &value },
    };

    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg fill",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { GROUP_SIZE, 1 },
        .body =
            "int fg_i = int(gl_GlobalInvocationID.x);                  \n"
            "if (fg_i < fg_pixels * fg_count) {                        \n"
            "    int fg_p = fg_i / fg_count;                           \n"
            "    int fg_c = fg_i - fg_p * fg_count;                    \n"
            "    imageStore(fg_dst, fg_p * fg_stride + fg_offset +     \n"
            "               fg_c, vec4(fg_value));                     \n"
            "}                                                         \n",
        .descriptors = descs,
        .num_descriptors = MP_ARRAY_SIZE(descs),
        .variables = vars,
        .num_variables = MP_ARRAY_SIZE(vars),
    });

    if (!ok) {
        pl_dispatch_abort(ops->dp, &sh);
        ops->failed = true;
        return false;
    }
    return dispatch_1d(ops, sh, pixels * (size_t) count);
}

bool fg_copy_channels(struct fg_ops *ops, struct fg_tensor_buf *dst,
                      int dst_offset, const struct fg_tensor_buf *src,
                      int src_offset, int count)
{
    if (count <= 0 || dst_offset + count > dst->c || src_offset + count > src->c)
        return false;
    if (dst->w != src->w || dst->h != src->h)
        return false;

    size_t pixels = (size_t) dst->w * dst->h;
    pl_shader sh = pl_dispatch_begin(ops->dp);

    struct pl_shader_desc descs[] = {
        desc_store("fg_dst", dst),
        desc_load("fg_src", src->buf),
    };
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_pixels"),     .data = &(int) { (int) pixels } },
        { .var = pl_var_int("fg_dst_stride"), .data = &dst->c },
        { .var = pl_var_int("fg_src_stride"), .data = &src->c },
        { .var = pl_var_int("fg_dst_offset"), .data = &dst_offset },
        { .var = pl_var_int("fg_src_offset"), .data = &src_offset },
        { .var = pl_var_int("fg_count"),      .data = &count },
    };

    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg copy channels",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { GROUP_SIZE, 1 },
        .body =
            "int fg_i = int(gl_GlobalInvocationID.x);                  \n"
            "if (fg_i < fg_pixels * fg_count) {                        \n"
            "    int fg_p = fg_i / fg_count;                           \n"
            "    int fg_c = fg_i - fg_p * fg_count;                    \n"
            "    float fg_v = texelFetch(fg_src, fg_p * fg_src_stride  \n"
            "                            + fg_src_offset + fg_c).r;    \n"
            "    imageStore(fg_dst, fg_p * fg_dst_stride +             \n"
            "               fg_dst_offset + fg_c, vec4(fg_v));         \n"
            "}                                                         \n",
        .descriptors = descs,
        .num_descriptors = MP_ARRAY_SIZE(descs),
        .variables = vars,
        .num_variables = MP_ARRAY_SIZE(vars),
    });

    if (!ok) {
        pl_dispatch_abort(ops->dp, &sh);
        ops->failed = true;
        return false;
    }
    return dispatch_1d(ops, sh, pixels * (size_t) count);
}

bool fg_ops_selftest(struct fg_ops *ops)
{
    // Small enough to be free, large enough to cross workgroup boundaries so
    // the flat 1D index arithmetic is actually exercised.
    const int w = 19, h = 7, c = 5;
    struct fg_tensor_buf a = {0}, b = {0};
    bool ok = false;

    if (!fg_tensor_alloc(ops, &a, w, h, c) ||
        !fg_tensor_alloc(ops, &b, w, h, c))
        goto done;

    // Give every channel a distinct value, then copy a sub-range across at a
    // different offset: that catches a stride or offset mistake, which a
    // uniform fill would not.
    for (int i = 0; i < c; i++) {
        if (!fg_fill_channels(ops, &a, i, 1, 1.0f + i))
            goto done;
    }
    if (!fg_fill_channels(ops, &b, 0, c, -1.0f))
        goto done;
    if (!fg_copy_channels(ops, &b, 1, &a, 2, 3))
        goto done;

    size_t texels = (size_t) w * h * c;
    float *got = talloc_array(NULL, float, texels);
    ok = pl_buf_read(ops->gpu, b.buf, 0, got, texels * sizeof(float));
    if (ok) {
        for (size_t p = 0; p < (size_t) w * h && ok; p++) {
            for (int i = 0; i < c; i++) {
                // b[1..3] came from a[2..4]; everything else is still -1.
                float want = (i >= 1 && i <= 3) ? (1.0f + (i - 1) + 2) : -1.0f;
                float have = got[p * c + i];
                if (fabsf(have - want) > 1e-6f) {
                    MP_ERR(ops, "compute self-test failed at pixel %zu "
                           "channel %d: got %f, want %f\n", p, i, have, want);
                    ok = false;
                    break;
                }
            }
        }
    } else {
        MP_ERR(ops, "compute self-test could not read back its result\n");
    }
    talloc_free(got);

done:
    fg_tensor_free(ops, &a);
    fg_tensor_free(ops, &b);
    if (ok) {
        MP_VERBOSE(ops, "frame generation: compute self-test passed\n");
    } else {
        MP_ERR(ops, "frame generation: compute self-test failed; the texel "
                    "buffer path does not work on this backend\n");
    }
    return ok;
}
