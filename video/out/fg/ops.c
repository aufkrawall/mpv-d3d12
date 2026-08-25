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

#include "internal.h"
#include "dml.h"
#include "prof.h"
#include "timing.h"

pl_fmt fg_texel_fmt(pl_gpu gpu)
{
    return pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_TEXEL_STORAGE);
}

struct fg_ops *fg_ops_create(void *ta_parent, pl_gpu gpu, pl_log pllog,
                             struct mp_log *log,
                             const struct fg_model *model,
                             enum fg_backend backend,
                             const char *model_path,
                             const char *ort_runtime_dir)
{
    struct fg_ops *ops = talloc_zero(ta_parent, struct fg_ops);
    ops->gpu = gpu;
    ops->pllog = pllog;
    ops->log = log;
    ops->model = model;
    ops->backend = backend;
    ops->model_path = talloc_strdup(ops, model_path ? model_path : "");
    ops->ort_runtime_dir = talloc_strdup(
        ops, ort_runtime_dir ? ort_runtime_dir : "");

    pl_fmt fmt = fg_texel_fmt(gpu);
    if (!fmt) {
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

    switch (backend) {
    case FG_BACKEND_AUTO:
        // DirectML is not promoted to auto until the 2x and full-acceptance
        // gates have passed on all required vendors.
        MP_VERBOSE(ops, "frame generation backend auto: shader reference "
                        "remains selected\n");
        break;
    case FG_BACKEND_SHADER:
        MP_INFO(ops, "frame generation backend: shader FP32\n");
        break;
    case FG_BACKEND_DIRECTML:
        ops->dml = fg_dml_create(ops);
        if (!ops->dml)
            goto fail;
        break;
    case FG_BACKEND_ORT_DML:
        // The session is fixed-shape, so synth.c creates it after the padded
        // video dimensions and persistent endpoint buffers are known.
        MP_VERBOSE(ops, "frame generation backend: preparing ORT DirectML "
                        "research path\n");
        break;
    case FG_BACKEND_FFX:
    case FG_BACKEND_NVIDIA_FP4:
        MP_ERR(ops, "requested frame generation backend is an isolated "
                    "research prototype and is not linked into this build\n");
        goto fail;
    }

    // Prove the texel-buffer compute path before anything depends on it. It
    // goes GLSL -> SPIR-V -> HLSL -> DXBC on this backend, and a silently
    // mistranslated buffer access would surface as a subtly wrong picture
    // rather than an error. Refusing to start is much easier to diagnose.
    if (!fg_ops_selftest(ops))
        goto fail;

    if (model) {
        // Every offset in the runtime is a texel index into an r32f buffer,
        // so a half-precision blob would be read at the wrong stride and
        // produce a plausible-looking but wrong picture rather than an error.
        if (model->dtype != FG_DTYPE_F32) {
            MP_ERR(ops, "frame generation: this build reads fp32 weight blobs "
                        "only; reconvert without --dtype fp16\n");
            goto fail;
        }
        // Weights are uploaded once and never touched again.
        size_t elems = model->data_size / 4;
        ops->weights = pl_buf_create(gpu, pl_buf_params(
            .size = model->data_size,
            .format = fmt,
            .storable = true,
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
    fg_prof_free(ops);
    fg_timing_free(ops);
    fg_dml_destroy(&ops->dml);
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
    pl_fmt fmt = fg_texel_fmt(ops->gpu);
    if (!fmt)
        return false;
    // Both flags: a tensor is read through a texel-uniform binding
    // (samplerBuffer) and written through a texel-storage one (imageBuffer),
    // and libplacebo validates each binding against the matching flag.
    t->buf = pl_buf_create(ops->gpu, pl_buf_params(
        .size = texels * sizeof(float),
        .format = fmt,
        .storable = true,
        // Host access is for the self-test and for staging the network's
        // input; D3D12 services it through a staging copy, so the buffer
        // itself stays in device-local memory.
        .host_readable = true,
        .host_writable = true,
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

struct pl_shader_desc fg_desc_store(const char *name,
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

struct pl_shader_desc fg_desc_load(const char *name, pl_buf buf)
{
    return (struct pl_shader_desc) {
        .desc = {
            .name = name,
            .type = PL_DESC_BUF_TEXEL_STORAGE,
            .access = PL_DESC_ACCESS_READONLY,
        },
        .binding.object = buf,
    };
}

struct fg_grid fg_grid_for(struct fg_ops *ops, size_t groups)
{
    uint32_t maxw = ops->gpu->limits.max_dispatch[0];
    if (groups <= maxw)
        return (struct fg_grid) { (int) groups, 1 };
    size_t h = (groups + maxw - 1) / maxw;
    return (struct fg_grid) { (int) ((groups + h - 1) / h), (int) h };
}

struct fg_grid fg_grid_1d(struct fg_ops *ops, size_t count)
{
    return fg_grid_for(ops, (count + GROUP_SIZE - 1) / GROUP_SIZE);
}

bool fg_dispatch_grid(struct fg_ops *ops, pl_shader sh, struct fg_grid g,
                      pl_timer timer)
{
    return pl_dispatch_compute(ops->dp, pl_dispatch_compute_params(
        .shader = &sh,
        .dispatch_size = { g.w, g.h, 1 },
        .timer = timer,
    ));
}

bool fg_fill_channels(struct fg_ops *ops, struct fg_tensor_buf *dst,
                      int dst_offset, int count, float value)
{
    if (dst_offset < 0 || count <= 0 || dst_offset + count > dst->c)
        return false;

    size_t pixels = (size_t) dst->w * dst->h;
    struct fg_grid grid = fg_grid_1d(ops, pixels * (size_t) count);
    pl_shader sh = pl_dispatch_begin(ops->dp);

    struct pl_shader_desc descs[] = { fg_desc_store("fg_dst", dst) };
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_pixels"), .data = &(int) { (int) pixels } },
        { .var = pl_var_int("fg_stride"), .data = &dst->c },
        { .var = pl_var_int("fg_offset"), .data = &dst_offset },
        { .var = pl_var_int("fg_count"),  .data = &count },
        { .var = pl_var_float("fg_value"), .data = &value },
        { .var = pl_var_int("fg_gridw"),  .data = &grid.w },
    };

    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg fill",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { GROUP_SIZE, 1 },
        .prelude = FG_INDEX_PRELUDE,
        .body =
            "int fg_i = FG_INDEX;                                      \n"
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
    return fg_dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "fill %dx%dx%d", dst->w, dst->h, count));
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
    struct fg_grid grid = fg_grid_1d(ops, pixels * (size_t) count);
    pl_shader sh = pl_dispatch_begin(ops->dp);

    struct pl_shader_desc descs[] = {
        fg_desc_store("fg_dst", dst),
        fg_desc_load("fg_src", src->buf),
    };
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_pixels"),     .data = &(int) { (int) pixels } },
        { .var = pl_var_int("fg_dst_stride"), .data = &dst->c },
        { .var = pl_var_int("fg_src_stride"), .data = &src->c },
        { .var = pl_var_int("fg_dst_offset"), .data = &dst_offset },
        { .var = pl_var_int("fg_src_offset"), .data = &src_offset },
        { .var = pl_var_int("fg_count"),      .data = &count },
        { .var = pl_var_int("fg_gridw"),      .data = &grid.w },
    };

    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg copy channels",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { GROUP_SIZE, 1 },
        .prelude = FG_INDEX_PRELUDE,
        .body =
            "int fg_i = FG_INDEX;                                      \n"
            "if (fg_i < fg_pixels * fg_count) {                        \n"
            "    int fg_p = fg_i / fg_count;                           \n"
            "    int fg_c = fg_i - fg_p * fg_count;                    \n"
            "    float fg_v = imageLoad(fg_src, fg_p * fg_src_stride  \n"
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
    return fg_dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "copy %dx%dx%d", dst->w, dst->h, count));
}

bool fg_resize(struct fg_ops *ops, struct fg_tensor_buf *dst,
               const struct fg_tensor_buf *src, float scale_mul)
{
    if (dst->c != src->c)
        return false;

    float sx = (float) src->w / dst->w;
    float sy = (float) src->h / dst->h;
    struct fg_grid grid = fg_grid_1d(ops, (size_t) dst->w * dst->h * dst->c);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        fg_desc_store("fg_dst", dst),
        fg_desc_load("fg_src", src->buf),
    };
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_iw"), .data = &src->w },
        { .var = pl_var_int("fg_ih"), .data = &src->h },
        { .var = pl_var_int("fg_ow"), .data = &dst->w },
        { .var = pl_var_int("fg_oh"), .data = &dst->h },
        { .var = pl_var_int("fg_c"),  .data = &dst->c },
        { .var = pl_var_float("fg_sx"), .data = &sx },
        { .var = pl_var_float("fg_sy"), .data = &sy },
        { .var = pl_var_float("fg_mul"), .data = &scale_mul },
        { .var = pl_var_int("fg_gridw"), .data = &grid.w },
    };

    // align_corners=false, i.e. F.interpolate's default. This differs from the
    // warp below, which uses align_corners=true; mixing them up shifts the
    // image by a fraction of a pixel and shows up as soft doubling.
    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg resize",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { GROUP_SIZE, 1 },
        .prelude = FG_INDEX_PRELUDE,
        .body =
            "int fg_i = FG_INDEX;                                            \n"
            "if (fg_i < fg_ow * fg_oh * fg_c) {                              \n"
            "    int fg_p = fg_i / fg_c;                                     \n"
            "    int fg_ch = fg_i - fg_p * fg_c;                             \n"
            "    int fg_y = fg_p / fg_ow;                                    \n"
            "    int fg_x = fg_p - fg_y * fg_ow;                             \n"
            "    float fx = (float(fg_x) + 0.5) * fg_sx - 0.5;               \n"
            "    float fy = (float(fg_y) + 0.5) * fg_sy - 0.5;               \n"
            "    float fx0 = floor(fx), fy0 = floor(fy);                     \n"
            "    float wx = fx - fx0, wy = fy - fy0;                         \n"
            "    int x0 = clamp(int(fx0), 0, fg_iw - 1);                     \n"
            "    int x1 = clamp(int(fx0) + 1, 0, fg_iw - 1);                 \n"
            "    int y0 = clamp(int(fy0), 0, fg_ih - 1);                     \n"
            "    int y1 = clamp(int(fy0) + 1, 0, fg_ih - 1);                 \n"
            "    float v00 = imageLoad(fg_src, (y0*fg_iw+x0)*fg_c+fg_ch).r; \n"
            "    float v01 = imageLoad(fg_src, (y0*fg_iw+x1)*fg_c+fg_ch).r; \n"
            "    float v10 = imageLoad(fg_src, (y1*fg_iw+x0)*fg_c+fg_ch).r; \n"
            "    float v11 = imageLoad(fg_src, (y1*fg_iw+x1)*fg_c+fg_ch).r; \n"
            "    float v = mix(mix(v00, v01, wx), mix(v10, v11, wx), wy);    \n"
            "    imageStore(fg_dst, fg_i, vec4(v * fg_mul));                 \n"
            "}                                                               \n",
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
    return fg_dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "resize %dx%dx%d", dst->w, dst->h, dst->c));
}

bool fg_resize_into(struct fg_ops *ops, struct fg_tensor_buf *dst,
                    int dst_offset, const struct fg_tensor_buf *src,
                    int src_offset, int count, float scale_mul)
{
    if (count <= 0 || dst_offset < 0 || src_offset < 0)
        return false;
    if (dst_offset + count > dst->c || src_offset + count > src->c)
        return false;

    float sx = (float) src->w / dst->w;
    float sy = (float) src->h / dst->h;
    struct fg_grid grid = fg_grid_1d(ops, (size_t) dst->w * dst->h * count);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        fg_desc_store("fg_dst", dst),
        fg_desc_load("fg_src", src->buf),
    };
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_iw"), .data = &src->w },
        { .var = pl_var_int("fg_ih"), .data = &src->h },
        { .var = pl_var_int("fg_ic"), .data = &src->c },
        { .var = pl_var_int("fg_ow"), .data = &dst->w },
        { .var = pl_var_int("fg_oh"), .data = &dst->h },
        { .var = pl_var_int("fg_oc"), .data = &dst->c },
        { .var = pl_var_int("fg_doff"), .data = &dst_offset },
        { .var = pl_var_int("fg_soff"), .data = &src_offset },
        { .var = pl_var_int("fg_count"), .data = &count },
        { .var = pl_var_float("fg_sx"), .data = &sx },
        { .var = pl_var_float("fg_sy"), .data = &sy },
        { .var = pl_var_float("fg_mul"), .data = &scale_mul },
        { .var = pl_var_int("fg_gridw"), .data = &grid.w },
    };

    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg resize into",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { GROUP_SIZE, 1 },
        .prelude = FG_INDEX_PRELUDE,
        .body =
            "int fg_i = FG_INDEX;                                            \n"
            "if (fg_i < fg_ow * fg_oh * fg_count) {                          \n"
            "    int fg_p = fg_i / fg_count;                                 \n"
            "    int fg_ch = fg_i - fg_p * fg_count;                         \n"
            "    int fg_y = fg_p / fg_ow;                                    \n"
            "    int fg_x = fg_p - fg_y * fg_ow;                             \n"
            "    float fx = (float(fg_x) + 0.5) * fg_sx - 0.5;               \n"
            "    float fy = (float(fg_y) + 0.5) * fg_sy - 0.5;               \n"
            "    float fx0 = floor(fx), fy0 = floor(fy);                     \n"
            "    float wx = fx - fx0, wy = fy - fy0;                         \n"
            "    int x0 = clamp(int(fx0), 0, fg_iw - 1);                     \n"
            "    int x1 = clamp(int(fx0) + 1, 0, fg_iw - 1);                 \n"
            "    int y0 = clamp(int(fy0), 0, fg_ih - 1);                     \n"
            "    int y1 = clamp(int(fy0) + 1, 0, fg_ih - 1);                 \n"
            "    int sc = fg_soff + fg_ch;                                   \n"
            "    float v00 = imageLoad(fg_src, (y0*fg_iw+x0)*fg_ic+sc).r;   \n"
            "    float v01 = imageLoad(fg_src, (y0*fg_iw+x1)*fg_ic+sc).r;   \n"
            "    float v10 = imageLoad(fg_src, (y1*fg_iw+x0)*fg_ic+sc).r;   \n"
            "    float v11 = imageLoad(fg_src, (y1*fg_iw+x1)*fg_ic+sc).r;   \n"
            "    float v = mix(mix(v00, v01, wx), mix(v10, v11, wx), wy);    \n"
            "    imageStore(fg_dst, fg_p * fg_oc + fg_doff + fg_ch,          \n"
            "               vec4(v * fg_mul));                               \n"
            "}                                                               \n",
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
    return fg_dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "resize into %dx%dx%d", dst->w, dst->h, count));
}

bool fg_warp(struct fg_ops *ops, struct fg_tensor_buf *dst,
             const struct fg_tensor_buf *src,
             const struct fg_tensor_buf *flow, int flow_offset)
{
    if (dst->c != src->c || dst->w != src->w || dst->h != src->h)
        return false;
    if (flow->w != dst->w || flow->h != dst->h || flow_offset + 2 > flow->c)
        return false;

    struct fg_grid grid = fg_grid_1d(ops, (size_t) dst->w * dst->h * dst->c);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        fg_desc_store("fg_dst", dst),
        fg_desc_load("fg_src", src->buf),
        fg_desc_load("fg_flow", flow->buf),
    };
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_w"),  .data = &dst->w },
        { .var = pl_var_int("fg_h"),  .data = &dst->h },
        { .var = pl_var_int("fg_c"),  .data = &dst->c },
        { .var = pl_var_int("fg_fc"), .data = &flow->c },
        { .var = pl_var_int("fg_fo"), .data = &flow_offset },
        { .var = pl_var_int("fg_gridw"), .data = &grid.w },
    };

    // grid_sample with align_corners=true and border padding. Building the
    // normalized grid and dividing the flow by (size-1)/2 cancels exactly, so
    // this is simply a pixel-space backward warp - worth knowing, because the
    // normalized form is easy to get subtly wrong.
    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg warp",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { GROUP_SIZE, 1 },
        .prelude = FG_INDEX_PRELUDE,
        .body =
            "int fg_i = FG_INDEX;                                            \n"
            "if (fg_i < fg_w * fg_h * fg_c) {                                \n"
            "    int fg_p = fg_i / fg_c;                                     \n"
            "    int fg_ch = fg_i - fg_p * fg_c;                             \n"
            "    int fg_y = fg_p / fg_w;                                     \n"
            "    int fg_x = fg_p - fg_y * fg_w;                              \n"
            "    float fx = float(fg_x) +                                    \n"
            "        imageLoad(fg_flow, fg_p * fg_fc + fg_fo).r;            \n"
            "    float fy = float(fg_y) +                                    \n"
            "        imageLoad(fg_flow, fg_p * fg_fc + fg_fo + 1).r;        \n"
            "    float fx0 = floor(fx), fy0 = floor(fy);                     \n"
            "    float wx = fx - fx0, wy = fy - fy0;                         \n"
            "    int x0 = clamp(int(fx0), 0, fg_w - 1);                      \n"
            "    int x1 = clamp(int(fx0) + 1, 0, fg_w - 1);                  \n"
            "    int y0 = clamp(int(fy0), 0, fg_h - 1);                      \n"
            "    int y1 = clamp(int(fy0) + 1, 0, fg_h - 1);                  \n"
            "    float v00 = imageLoad(fg_src, (y0*fg_w+x0)*fg_c+fg_ch).r;  \n"
            "    float v01 = imageLoad(fg_src, (y0*fg_w+x1)*fg_c+fg_ch).r;  \n"
            "    float v10 = imageLoad(fg_src, (y1*fg_w+x0)*fg_c+fg_ch).r;  \n"
            "    float v11 = imageLoad(fg_src, (y1*fg_w+x1)*fg_c+fg_ch).r;  \n"
            "    float v = mix(mix(v00, v01, wx), mix(v10, v11, wx), wy);    \n"
            "    imageStore(fg_dst, fg_i, vec4(v));                          \n"
            "}                                                               \n",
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
    return fg_dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "warp %dx%dx%d", dst->w, dst->h, dst->c));
}

bool fg_add(struct fg_ops *ops, struct fg_tensor_buf *dst,
            const struct fg_tensor_buf *a, const struct fg_tensor_buf *b)
{
    if (a->w != b->w || a->h != b->h || a->c != b->c)
        return false;
    if (dst->w != a->w || dst->h != a->h || dst->c != a->c)
        return false;

    int n = dst->w * dst->h * dst->c;
    struct fg_grid grid = fg_grid_1d(ops, (size_t) n);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        fg_desc_store("fg_dst", dst),
        fg_desc_load("fg_a", a->buf),
        fg_desc_load("fg_b", b->buf),
    };
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_n"), .data = &n },
        { .var = pl_var_int("fg_gridw"), .data = &grid.w },
    };

    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg add",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { GROUP_SIZE, 1 },
        .prelude = FG_INDEX_PRELUDE,
        .body =
            "int fg_i = FG_INDEX;                                            \n"
            "if (fg_i < fg_n) {                                              \n"
            "    imageStore(fg_dst, fg_i,                                    \n"
            "               vec4(imageLoad(fg_a, fg_i).r +                  \n"
            "                    imageLoad(fg_b, fg_i).r));                 \n"
            "}                                                               \n",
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
    return fg_dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "add %dx%dx%d", dst->w, dst->h, dst->c));
}

bool fg_merge(struct fg_ops *ops, struct fg_tensor_buf *dst,
              const struct fg_tensor_buf *a, const struct fg_tensor_buf *b,
              const struct fg_tensor_buf *mask)
{
    if (a->w != b->w || a->h != b->h || a->c != b->c)
        return false;
    if (dst->w != a->w || dst->h != a->h || dst->c != a->c)
        return false;
    if (mask->w != a->w || mask->h != a->h || mask->c != 1)
        return false;

    int n = dst->w * dst->h * dst->c;
    struct fg_grid grid = fg_grid_1d(ops, (size_t) n);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        fg_desc_store("fg_dst", dst),
        fg_desc_load("fg_a", a->buf),
        fg_desc_load("fg_b", b->buf),
        fg_desc_load("fg_m", mask->buf),
    };
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_n"), .data = &n },
        { .var = pl_var_int("fg_c"), .data = &dst->c },
        { .var = pl_var_int("fg_gridw"), .data = &grid.w },
    };

    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg merge",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { GROUP_SIZE, 1 },
        .prelude = FG_INDEX_PRELUDE,
        .body =
            "int fg_i = FG_INDEX;                                            \n"
            "if (fg_i < fg_n) {                                              \n"
            "    float fg_w = 1.0 / (1.0 +                                   \n"
            "        exp(-imageLoad(fg_m, fg_i / fg_c).r));                 \n"
            "    float fg_va = imageLoad(fg_a, fg_i).r;                     \n"
            "    float fg_vb = imageLoad(fg_b, fg_i).r;                     \n"
            "    imageStore(fg_dst, fg_i,                                    \n"
            "               vec4(fg_va * fg_w + fg_vb * (1.0 - fg_w)));      \n"
            "}                                                               \n",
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
    return fg_dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "merge %dx%dx%d", dst->w, dst->h, dst->c));
}
