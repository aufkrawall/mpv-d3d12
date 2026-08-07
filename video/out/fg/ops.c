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
#include "prof.h"

// One workgroup covers this many texels of a flat 1D dispatch. 64 keeps a
// full wave busy on every vendor without over-subscribing shared memory.
#define GROUP_SIZE 64

// Every op addresses a flat 1D index space, but D3D12 caps a dispatch at 65535
// workgroups per dimension and a 4K tensor needs far more than that - a single
// full-resolution warp is already 391k groups. So the flat grid is folded into
// two dimensions and unfolded again in the shader. `fg_gridw` carries the fold
// width because HLSL has no gl_NumWorkGroups equivalent that survives the
// SPIR-V translation.
#define FG_STR_(x) #x
#define FG_STR(x) FG_STR_(x)

// One line on purpose: a GLSL #define does not continue across a newline.
#define FG_INDEX_PRELUDE                                                    \
    "#define FG_INDEX (int(gl_WorkGroupID.y) * fg_gridw * "                 \
    FG_STR(GROUP_SIZE) " + int(gl_GlobalInvocationID.x))\n"

struct fg_grid {
    int w, h;
};

// Fold `groups` workgroups into a 2D grid. The height is made as small as it
// can be, then the width is trimmed to match, so the grid overshoots by fewer
// than `h` groups. Every op guards its own index, so an overshooting group
// simply does nothing.
static struct fg_grid fg_grid_for(struct fg_ops *ops, size_t groups)
{
    uint32_t maxw = ops->gpu->limits.max_dispatch[0];
    if (groups <= maxw)
        return (struct fg_grid) { (int) groups, 1 };
    size_t h = (groups + maxw - 1) / maxw;
    return (struct fg_grid) { (int) ((groups + h - 1) / h), (int) h };
}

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
    pl_fmt load = find_texel_fmt(gpu, PL_FMT_CAP_TEXEL_STORAGE);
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
    pl_fmt fmt = find_texel_fmt(ops->gpu, PL_FMT_CAP_TEXEL_STORAGE);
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

// Bind a buffer for reading.
//
// Deliberately texel *storage* with readonly access, not texel uniform:
// libplacebo caps `uniform` buffers at max_ubo_size, which is 64 KiB on D3D12,
// and both the weights (22 MB) and any real-resolution tensor blow straight
// through that. Texel storage is bounded by max_ssbo_size instead. Reading an
// r32f imageBuffer needs typed UAV load, which D3D12 guarantees for exactly
// the 32-bit single-component formats - hence r32f throughout.
static struct pl_shader_desc desc_load(const char *name, pl_buf buf)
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

// The grid a flat 1D shader over `count` texels needs. Computed before the
// shader is built, because its width is a shader variable.
static struct fg_grid grid_1d(struct fg_ops *ops, size_t count)
{
    return fg_grid_for(ops, (count + GROUP_SIZE - 1) / GROUP_SIZE);
}

static bool dispatch_grid(struct fg_ops *ops, pl_shader sh, struct fg_grid g,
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
    struct fg_grid grid = grid_1d(ops, pixels * (size_t) count);
    pl_shader sh = pl_dispatch_begin(ops->dp);

    struct pl_shader_desc descs[] = { desc_store("fg_dst", dst) };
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
    return dispatch_grid(ops, sh, grid,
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
    struct fg_grid grid = grid_1d(ops, pixels * (size_t) count);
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
    return dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "copy %dx%dx%d", dst->w, dst->h, count));
}

// Tile shape of the implicit-GEMM convolution. One workgroup computes a
// CONV_BM x CONV_BN block of (output pixels x output channels); each of its
// CONV_THREADS threads keeps a CONV_RM x CONV_RN micro-tile in registers and
// reads its operands out of shared memory. The C side needs these to size the
// dispatch and declare the shared memory, the shader needs them as literals,
// so they are stringified into the prelude rather than written twice.
#define CONV_BM 32
#define CONV_BN 32
#define CONV_BK 32
#define CONV_RM 4
#define CONV_RN 4
#define CONV_MT (CONV_BM / CONV_RM)
#define CONV_NT (CONV_BN / CONV_RN)
#define CONV_THREADS (CONV_MT * CONV_NT)
#define CONV_SHMEM (((size_t) CONV_BK * (CONV_BM + 1) + \
                     (size_t) CONV_BK * (CONV_BN + 1)) * sizeof(float))

#define CONV_DEF(name, value) "#define " name " " FG_STR(value) "\n"
#define CONV_PRELUDE                          \
    CONV_DEF("FG_BM", CONV_BM)                \
    CONV_DEF("FG_BN", CONV_BN)                \
    CONV_DEF("FG_BK", CONV_BK)                \
    CONV_DEF("FG_RM", CONV_RM)                \
    CONV_DEF("FG_RN", CONV_RN)                \
    CONV_DEF("FG_MT", CONV_MT)                \
    CONV_DEF("FG_NT", CONV_NT)                \
    CONV_DEF("FG_THREADS", CONV_THREADS)      \
    /* The reduction length. All three are compile-time constants, so the */ \
    /* divisions by fg_ic below become multiply-shift sequences. */          \
    "#define FG_KTOT (fg_kh * fg_kw * fg_ic)\n"

bool fg_conv2d_raw(struct fg_ops *ops, struct fg_tensor_buf *dst,
                   const struct fg_tensor_buf *src,
                   const struct fg_conv_desc *d)
{
    if (src->c != d->cin || dst->c != d->cout)
        return false;
    // Output geometry must match what the caller allocated: a mismatch here
    // would write past the end of the destination.
    int ow = (src->w + 2 * d->pad - d->kw) / d->stride + 1;
    int oh = (src->h + 2 * d->pad - d->kh) / d->stride + 1;
    if (ow != dst->w || oh != dst->h)
        return false;
    bool residual = d->beta_off >= 0;
    if (residual && (src->w != dst->w || src->h != dst->h || src->c != dst->c))
        return false;

    // Implicit GEMM: C[m][n] = bias[n] + sum_k A[m][k] * B[n][k], with m an
    // output pixel, n an output channel and k running over (ky, kx, ci). B is
    // the weight tensor, which is already stored [out][kH][kW][in] and is
    // therefore contiguous in k; A is the im2col gather of the input.
    int npix = dst->w * dst->h;
    int ktot = d->kh * d->kw * d->cin;
    int kchunks = (ktot + CONV_BK - 1) / CONV_BK;
    int mtiles = (npix + CONV_BM - 1) / CONV_BM;
    int ntiles = (d->cout + CONV_BN - 1) / CONV_BN;
    struct fg_grid grid = fg_grid_for(ops, (size_t) mtiles * ntiles);

    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        desc_store("fg_dst", dst),
        desc_load("fg_src", src->buf),
        desc_load("fg_w", d->weights),
    };
    int use_res = residual ? 1 : 0;
    int use_act = d->act == FG_ACT_LRELU ? 1 : 0;
    int beta_off = residual ? d->beta_off : 0;
    // Spatial extents stay uniforms: they change with resolution, and baking
    // them in would recompile every shader on resize.
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_iw"),   .data = &src->w },
        { .var = pl_var_int("fg_ih"),   .data = &src->h },
        { .var = pl_var_int("fg_ow"),   .data = &dst->w },
        { .var = pl_var_int("fg_woff"), .data = &d->w_off },
        { .var = pl_var_int("fg_boff"), .data = &d->b_off },
        { .var = pl_var_int("fg_betaoff"), .data = &beta_off },
        { .var = pl_var_int("fg_npix"), .data = &npix },
        { .var = pl_var_int("fg_mtiles"), .data = &mtiles },
        { .var = pl_var_int("fg_gridw"), .data = &grid.w },
        // Deliberately a uniform, not a constant: a compile-time trip count
        // invites the shader compiler to fully unroll a loop that contains two
        // barriers and the whole inner product.
        { .var = pl_var_int("fg_kchunks"), .data = &kchunks },
    };

    // Everything the inner loops are bounded by is a compile-time constant, so
    // the kernel loops unroll and the channel loop becomes a fixed trip count.
    // Uniform bounds are what makes the naive form as slow as it is. The
    // network only has a handful of distinct conv shapes, so this costs a
    // bounded number of extra compiles, cached like any other shader.
    struct pl_shader_const consts[] = {
        { .type = PL_VAR_SINT, .name = "fg_ic",     .data = &d->cin,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_oc",     .data = &d->cout,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_kh",     .data = &d->kh,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_kw",     .data = &d->kw,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_stride", .data = &d->stride,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_pad",    .data = &d->pad,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_res",    .data = &use_res,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_act",    .data = &use_act,
          .compile_time = true },
    };

    // One workgroup owns a CONV_BM x CONV_BN block of the output and marches
    // over k in CONV_BK-sized chunks staged in shared memory. That staging is
    // the entire point of this kernel.
    //
    // The naive form indexed the input as (sy*iw + sx)*ic + ci with adjacent
    // lanes differing in x, so neighbouring lanes were 4*ic floats apart -
    // 3 KB at ic=192 - and every warp-wide load touched a separate cache line
    // per lane. Profiling put that at 0.26% of the GPU's arithmetic peak and
    // ~258G texel loads per second: memory-transaction bound, not compute
    // bound. Here the global reads run along k, which is the contiguous axis
    // of both operands, and each staged value is reused CONV_BM or CONV_BN
    // times out of shared memory.
    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg conv2d",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { CONV_THREADS, 1 },
        .compute_shmem = CONV_SHMEM,
        .prelude = CONV_PRELUDE,
        // The +1 padding makes the staging writes, which run along kk with a
        // stride of the tile width, land in distinct banks; without it every
        // lane of a warp hits the same bank.
        .header =
            "shared float fg_as[FG_BK * (FG_BM + 1)];                        \n"
            "shared float fg_bs[FG_BK * (FG_BN + 1)];                        \n",
        .body =
            "int fg_tid = int(gl_LocalInvocationID.x);                       \n"
            "int fg_tile = int(gl_WorkGroupID.y) * fg_gridw +                \n"
            "              int(gl_WorkGroupID.x);                            \n"
            // A tile past the end produces m0 >= npix and n0 >= oc, so every
            // load reads zero and every store is guarded out. That keeps the
            // barriers below in unconditional control flow, which is what the
            // 2D grid fold would otherwise put at risk.
            "int fg_m0 = (fg_tile % fg_mtiles) * FG_BM;                      \n"
            "int fg_n0 = (fg_tile / fg_mtiles) * FG_BN;                      \n"
            "int fg_ln = fg_tid % FG_NT;                                     \n"
            "int fg_lm = fg_tid / FG_NT;                                     \n"
            "float fg_acc[FG_RM][FG_RN];                                     \n"
            "for (int i = 0; i < FG_RM; i++)                                 \n"
            "    for (int j = 0; j < FG_RN; j++)                             \n"
            "        fg_acc[i][j] = 0.0;                                     \n"
            "for (int fg_kc = 0; fg_kc < fg_kchunks; fg_kc++) {              \n"
            "    int fg_k0 = fg_kc * FG_BK;                                  \n"
            "    barrier();                                                  \n"
            // Stage the im2col patch. `t` runs kk fastest, so a warp reads
            // consecutive input channels of one pixel: one cache line, not 32.
            "    for (int t = fg_tid; t < FG_BM * FG_BK; t += FG_THREADS) {  \n"
            "        int lm = t / FG_BK;                                     \n"
            "        int kk = t - lm * FG_BK;                                \n"
            "        int k = fg_k0 + kk;                                     \n"
            "        int m = fg_m0 + lm;                                     \n"
            "        float v = 0.0;                                          \n"
            "        if (k < FG_KTOT && m < fg_npix) {                       \n"
            "            int ky = k / (fg_kw * fg_ic);                       \n"
            "            int r = k - ky * (fg_kw * fg_ic);                   \n"
            "            int kx = r / fg_ic;                                 \n"
            "            int c = r - kx * fg_ic;                             \n"
            "            int oy = m / fg_ow;                                 \n"
            "            int ox = m - oy * fg_ow;                            \n"
            "            int sy = oy * fg_stride - fg_pad + ky;              \n"
            "            int sx = ox * fg_stride - fg_pad + kx;              \n"
            // Zero outside the input is exactly the padding the reference
            // applies, so no separate border case is needed.
            "            if (sy >= 0 && sy < fg_ih && sx >= 0 && sx < fg_iw) \n"
            "                v = imageLoad(fg_src,                           \n"
            "                        (sy * fg_iw + sx) * fg_ic + c).r;       \n"
            "        }                                                       \n"
            "        fg_as[kk * (FG_BM + 1) + lm] = v;                       \n"
            "    }                                                           \n"
            "    for (int t = fg_tid; t < FG_BN * FG_BK; t += FG_THREADS) {  \n"
            "        int ln = t / FG_BK;                                     \n"
            "        int kk = t - ln * FG_BK;                                \n"
            "        int k = fg_k0 + kk;                                     \n"
            "        int n = fg_n0 + ln;                                     \n"
            "        float v = 0.0;                                          \n"
            "        if (k < FG_KTOT && n < fg_oc)                           \n"
            "            v = imageLoad(fg_w, fg_woff + n * FG_KTOT + k).r;   \n"
            "        fg_bs[kk * (FG_BN + 1) + ln] = v;                       \n"
            "    }                                                           \n"
            "    barrier();                                                  \n"
            "    for (int kk = 0; kk < FG_BK; kk++) {                        \n"
            "        float av[FG_RM], bv[FG_RN];                             \n"
            "        for (int i = 0; i < FG_RM; i++)                         \n"
            "            av[i] = fg_as[kk * (FG_BM + 1) + fg_lm + i * FG_MT];\n"
            "        for (int j = 0; j < FG_RN; j++)                         \n"
            "            bv[j] = fg_bs[kk * (FG_BN + 1) + fg_ln + j * FG_NT];\n"
            "        for (int i = 0; i < FG_RM; i++)                         \n"
            "            for (int j = 0; j < FG_RN; j++)                     \n"
            "                fg_acc[i][j] += av[i] * bv[j];                  \n"
            "    }                                                           \n"
            "}                                                               \n"
            "for (int i = 0; i < FG_RM; i++) {                               \n"
            "    int fg_p = fg_m0 + fg_lm + i * FG_MT;                       \n"
            "    if (fg_p >= fg_npix)                                        \n"
            "        continue;                                               \n"
            "    for (int j = 0; j < FG_RN; j++) {                           \n"
            "        int fg_o = fg_n0 + fg_ln + j * FG_NT;                   \n"
            "        if (fg_o >= fg_oc)                                      \n"
            "            continue;                                           \n"
            "        float fg_v = fg_acc[i][j] +                             \n"
            "                     imageLoad(fg_w, fg_boff + fg_o).r;         \n"
            "        if (fg_res != 0) {                                      \n"
            "            fg_v = fg_v * imageLoad(fg_w,                       \n"
            "                          fg_betaoff + fg_o).r +                \n"
            "                   imageLoad(fg_src, fg_p * fg_ic + fg_o).r;    \n"
            "        }                                                       \n"
            "        if (fg_act != 0 && fg_v < 0.0)                          \n"
            "            fg_v *= 0.2;                                        \n"
            "        imageStore(fg_dst, fg_p * fg_oc + fg_o, vec4(fg_v));    \n"
            "    }                                                           \n"
            "}                                                               \n",
        .descriptors = descs,
        .num_descriptors = MP_ARRAY_SIZE(descs),
        .variables = vars,
        .num_variables = MP_ARRAY_SIZE(vars),
        .constants = consts,
        .num_constants = MP_ARRAY_SIZE(consts),
    });

    if (!ok) {
        pl_dispatch_abort(ops->dp, &sh);
        ops->failed = true;
        return false;
    }
    return dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "conv2d %dx%d %d->%d k%d s%d", dst->w, dst->h, d->cin, d->cout,
                      d->kw, d->stride));
}

bool fg_conv2d(struct fg_ops *ops, struct fg_tensor_buf *dst,
               const struct fg_tensor_buf *src, const char *weight_name,
               int stride, int pad, enum fg_act act, const char *beta_name)
{
    if (!ops->model || !ops->weights)
        return false;
    char bias_name[128];
    snprintf(bias_name, sizeof(bias_name), "%.*s.bias",
             (int) (strlen(weight_name) - strlen(".weight")), weight_name);

    const struct fg_tensor *w = fg_model_find(ops->model, weight_name);
    const struct fg_tensor *b = fg_model_find(ops->model, bias_name);
    if (!w || !b || w->kind != FG_TENSOR_CONV) {
        MP_ERR(ops, "model is missing %s or %s\n", weight_name, bias_name);
        return false;
    }
    const struct fg_tensor *beta = NULL;
    if (beta_name) {
        beta = fg_model_find(ops->model, beta_name);
        if (!beta) {
            MP_ERR(ops, "model is missing %s\n", beta_name);
            return false;
        }
    }

    struct fg_conv_desc d = {
        .weights = ops->weights,
        .w_off = (int) (w->offset / 4),
        .b_off = (int) (b->offset / 4),
        .beta_off = beta ? (int) (beta->offset / 4) : -1,
        .cout = w->dims[0], .kh = w->dims[1], .kw = w->dims[2],
        .cin = w->dims[3],
        .stride = stride, .pad = pad, .act = act,
    };
    return fg_conv2d_raw(ops, dst, src, &d);
}

bool fg_conv_transpose2d(struct fg_ops *ops, struct fg_tensor_buf *dst,
                         const struct fg_tensor_buf *src,
                         const struct fg_conv_desc *d, bool pixel_shuffle)
{
    // Only the 4x4 stride-2 pad-1 form the network uses, which doubles the
    // spatial size exactly.
    if (d->kh != 4 || d->kw != 4 || d->stride != 2 || d->pad != 1)
        return false;
    if (src->c != d->cin)
        return false;

    int tw = src->w * 2, th = src->h * 2;   // transposed-conv output size
    int shuffle = pixel_shuffle ? 1 : 0;
    // The shuffle is folded into the write: it only permutes which (position,
    // channel) of the transposed convolution an output element comes from, so
    // materialising the intermediate would be pure bandwidth.
    int want_w = shuffle ? tw * 2 : tw;
    int want_h = shuffle ? th * 2 : th;
    int want_c = shuffle ? d->cout / 4 : d->cout;
    if (dst->w != want_w || dst->h != want_h || dst->c != want_c)
        return false;

    struct fg_grid grid = grid_1d(ops, (size_t) dst->w * dst->h * dst->c);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        desc_store("fg_dst", dst),
        desc_load("fg_src", src->buf),
        desc_load("fg_w", d->weights),
    };
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_iw"),   .data = &src->w },
        { .var = pl_var_int("fg_ih"),   .data = &src->h },
        { .var = pl_var_int("fg_ic"),   .data = &d->cin },
        { .var = pl_var_int("fg_th"),   .data = &th },
        { .var = pl_var_int("fg_ow"),   .data = &dst->w },
        { .var = pl_var_int("fg_oh"),   .data = &dst->h },
        { .var = pl_var_int("fg_oc"),   .data = &dst->c },
        { .var = pl_var_int("fg_woff"), .data = &d->w_off },
        { .var = pl_var_int("fg_boff"), .data = &d->b_off },
        { .var = pl_var_int("fg_shuffle"), .data = &shuffle },
        { .var = pl_var_int("fg_gridw"), .data = &grid.w },
    };

    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg conv_transpose2d",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { GROUP_SIZE, 1 },
        .prelude = FG_INDEX_PRELUDE,
        .body =
            "int fg_i = FG_INDEX;                                            \n"
            "if (fg_i < fg_ow * fg_oh * fg_oc) {                             \n"
            "    int fg_p = fg_i / fg_oc;                                    \n"
            "    int fg_c = fg_i - fg_p * fg_oc;                             \n"
            "    int fg_Y = fg_p / fg_ow;                                    \n"
            "    int fg_X = fg_p - fg_Y * fg_ow;                             \n"
            "    int fg_y = fg_Y, fg_x = fg_X, fg_o = fg_c;                  \n"
            "    if (fg_shuffle != 0) {                                      \n"
            "        // torch PixelShuffle channel order is (C, r, r).       \n"
            "        fg_y = fg_Y / 2;                                        \n"
            "        fg_x = fg_X / 2;                                        \n"
            "        fg_o = fg_c * 4 + (fg_Y - fg_y * 2) * 2                 \n"
            "               + (fg_X - fg_x * 2);                             \n"
            "    }                                                           \n"
            "    float fg_acc = imageLoad(fg_w, fg_boff + fg_o).r;          \n"
            "    for (int ky = 0; ky < 4; ky++) {                            \n"
            "        int ny = fg_y + 1 - ky;                                 \n"
            "        if (ny < 0 || (ny & 1) != 0)                            \n"
            "            continue;                                           \n"
            "        int sy = ny >> 1;                                       \n"
            "        if (sy >= fg_ih)                                        \n"
            "            continue;                                           \n"
            "        for (int kx = 0; kx < 4; kx++) {                        \n"
            "            int nx = fg_x + 1 - kx;                             \n"
            "            if (nx < 0 || (nx & 1) != 0)                        \n"
            "                continue;                                       \n"
            "            int sx = nx >> 1;                                   \n"
            "            if (sx >= fg_iw)                                    \n"
            "                continue;                                       \n"
            "            int sb = (sy * fg_iw + sx) * fg_ic;                 \n"
            "            int wb = fg_woff + ((fg_o * 4 + ky) * 4 + kx)       \n"
            "                     * fg_ic;                                   \n"
            "            for (int ci = 0; ci < fg_ic; ci++) {                \n"
            "                fg_acc += imageLoad(fg_src, sb + ci).r *       \n"
            "                          imageLoad(fg_w, wb + ci).r;          \n"
            "            }                                                   \n"
            "        }                                                       \n"
            "    }                                                           \n"
            "    imageStore(fg_dst, fg_i, vec4(fg_acc));                     \n"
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
    return dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "conv_transpose2d %dx%d %d->%d", dst->w, dst->h,
                      d->cin, dst->c));
}

bool fg_resize(struct fg_ops *ops, struct fg_tensor_buf *dst,
               const struct fg_tensor_buf *src, float scale_mul)
{
    if (dst->c != src->c)
        return false;

    float sx = (float) src->w / dst->w;
    float sy = (float) src->h / dst->h;
    struct fg_grid grid = grid_1d(ops, (size_t) dst->w * dst->h * dst->c);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        desc_store("fg_dst", dst),
        desc_load("fg_src", src->buf),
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
    return dispatch_grid(ops, sh, grid,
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
    struct fg_grid grid = grid_1d(ops, (size_t) dst->w * dst->h * count);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        desc_store("fg_dst", dst),
        desc_load("fg_src", src->buf),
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
    return dispatch_grid(ops, sh, grid,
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

    struct fg_grid grid = grid_1d(ops, (size_t) dst->w * dst->h * dst->c);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        desc_store("fg_dst", dst),
        desc_load("fg_src", src->buf),
        desc_load("fg_flow", flow->buf),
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
    return dispatch_grid(ops, sh, grid,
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
    struct fg_grid grid = grid_1d(ops, (size_t) n);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        desc_store("fg_dst", dst),
        desc_load("fg_a", a->buf),
        desc_load("fg_b", b->buf),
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
    return dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "add %dx%dx%d", dst->w, dst->h, dst->c));
}

// Independent C implementation of the same convolution, used to check the
// shader. Written straight from the definition rather than shared with it, so
// an indexing or layout mistake in one does not cancel in the other.
static float conv_ref(const float *src, int iw, int ih, int ic,
                      const float *w, const float *b, int kh, int kw,
                      int stride, int pad, int y, int x, int o)
{
    float acc = b[o];
    for (int ky = 0; ky < kh; ky++) {
        int sy = y * stride - pad + ky;
        if (sy < 0 || sy >= ih)
            continue;
        for (int kx = 0; kx < kw; kx++) {
            int sx = x * stride - pad + kx;
            if (sx < 0 || sx >= iw)
                continue;
            for (int ci = 0; ci < ic; ci++) {
                acc += src[(sy * iw + sx) * ic + ci] *
                       w[((o * kh + ky) * kw + kx) * ic + ci];
            }
        }
    }
    return acc;
}

static bool selftest_conv(struct fg_ops *ops)
{
    const int iw = 5, ih = 4, ic = 3, oc = 2, kh = 3, kw = 3;
    const int stride = 1, pad = 1;
    const int ow = (iw + 2 * pad - kw) / stride + 1;
    const int oh = (ih + 2 * pad - kh) / stride + 1;

    float src[5 * 4 * 3];
    for (int i = 0; i < iw * ih * ic; i++)
        src[i] = sinf(i * 0.7f);          // deterministic, not degenerate
    float wt[2 * 3 * 3 * 3];
    for (int i = 0; i < oc * kh * kw * ic; i++)
        wt[i] = cosf(i * 0.37f) * 0.5f;
    float bias[2] = { 0.25f, -0.5f };

    // Weights, then bias, in one buffer, mirroring how the model blob packs.
    float packed[2 * 3 * 3 * 3 + 2];
    memcpy(packed, wt, sizeof(wt));
    memcpy(packed + oc * kh * kw * ic, bias, sizeof(bias));

    struct fg_tensor_buf in = {0}, out = {0};
    pl_buf wbuf = NULL;
    float *got = NULL;
    bool ok = false;

    pl_fmt fmt = find_texel_fmt(ops->gpu, PL_FMT_CAP_TEXEL_STORAGE);
    if (!fmt)
        goto done;
    wbuf = pl_buf_create(ops->gpu, pl_buf_params(
        .size = sizeof(packed),
        .format = fmt,
        .storable = true,
        .initial_data = packed,
    ));
    if (!wbuf)
        goto done;

    if (!fg_tensor_alloc(ops, &in, iw, ih, ic) ||
        !fg_tensor_alloc(ops, &out, ow, oh, oc))
        goto done;
    pl_buf_write(ops->gpu, in.buf, 0, src, sizeof(src));

    struct fg_conv_desc d = {
        .weights = wbuf,
        .w_off = 0,
        .b_off = oc * kh * kw * ic,
        .beta_off = -1,
        .kh = kh, .kw = kw, .cin = ic, .cout = oc,
        .stride = stride, .pad = pad,
        .act = FG_ACT_LRELU,
    };
    if (!fg_conv2d_raw(ops, &out, &in, &d))
        goto done;

    size_t texels = (size_t) ow * oh * oc;
    got = talloc_array(NULL, float, texels);
    if (!pl_buf_read(ops->gpu, out.buf, 0, got, texels * sizeof(float)))
        goto done;

    ok = true;
    for (int y = 0; y < oh && ok; y++) {
        for (int x = 0; x < ow && ok; x++) {
            for (int o = 0; o < oc; o++) {
                float want = conv_ref(src, iw, ih, ic, wt, bias, kh, kw,
                                      stride, pad, y, x, o);
                if (want < 0.0f)
                    want *= 0.2f;               // LeakyReLU(0.2)
                float have = got[(y * ow + x) * oc + o];
                if (fabsf(have - want) > 1e-5f) {
                    MP_ERR(ops, "conv self-test failed at (%d,%d,%d): "
                           "got %f, want %f\n", y, x, o, have, want);
                    ok = false;
                    break;
                }
            }
        }
    }

done:
    talloc_free(got);
    if (wbuf)
        pl_buf_destroy(ops->gpu, &wbuf);
    fg_tensor_free(ops, &in);
    fg_tensor_free(ops, &out);
    return ok;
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
    struct fg_grid grid = grid_1d(ops, (size_t) n);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        desc_store("fg_dst", dst),
        desc_load("fg_a", a->buf),
        desc_load("fg_b", b->buf),
        desc_load("fg_m", mask->buf),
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
    return dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "merge %dx%dx%d", dst->w, dst->h, dst->c));
}

// Reference transposed convolution, scatter form - written the opposite way
// round from the shader's gather form on purpose, so the two agree only if
// both are right.
static void convt_ref(const float *src, int iw, int ih, int ic,
                      const float *w, const float *b, int oc, float *out)
{
    int ow = iw * 2, oh = ih * 2;
    for (int i = 0; i < ow * oh * oc; i++)
        out[i] = b[i % oc];
    for (int y = 0; y < ih; y++) {
        for (int x = 0; x < iw; x++) {
            for (int ky = 0; ky < 4; ky++) {
                int oy = y * 2 - 1 + ky;
                if (oy < 0 || oy >= oh)
                    continue;
                for (int kx = 0; kx < 4; kx++) {
                    int ox = x * 2 - 1 + kx;
                    if (ox < 0 || ox >= ow)
                        continue;
                    for (int o = 0; o < oc; o++) {
                        float acc = 0;
                        for (int ci = 0; ci < ic; ci++) {
                            acc += src[(y * iw + x) * ic + ci] *
                                   w[((o * 4 + ky) * 4 + kx) * ic + ci];
                        }
                        out[(oy * ow + ox) * oc + o] += acc;
                    }
                }
            }
        }
    }
}

static bool selftest_convt(struct fg_ops *ops)
{
    const int iw = 4, ih = 3, ic = 2, oc = 8;   // 8 = 2 channels after shuffle
    const int tw = iw * 2, th = ih * 2;
    const int ow = tw * 2, oh = th * 2, occ = oc / 4;

    float src[4 * 3 * 2];
    for (int i = 0; i < iw * ih * ic; i++)
        src[i] = sinf(i * 1.1f);
    float wt[8 * 4 * 4 * 2];
    for (int i = 0; i < oc * 4 * 4 * ic; i++)
        wt[i] = cosf(i * 0.23f) * 0.4f;
    float bias[8];
    for (int i = 0; i < oc; i++)
        bias[i] = 0.1f * i - 0.3f;

    float packed[8 * 4 * 4 * 2 + 8];
    memcpy(packed, wt, sizeof(wt));
    memcpy(packed + oc * 4 * 4 * ic, bias, sizeof(bias));

    struct fg_tensor_buf in = {0}, out = {0};
    pl_buf wbuf = NULL;
    float *got = NULL, *ref = NULL;
    bool ok = false;

    pl_fmt fmt = find_texel_fmt(ops->gpu, PL_FMT_CAP_TEXEL_STORAGE);
    if (!fmt)
        goto done;
    wbuf = pl_buf_create(ops->gpu, pl_buf_params(
        .size = sizeof(packed), .format = fmt, .storable = true,
        .initial_data = packed,
    ));
    if (!wbuf)
        goto done;
    if (!fg_tensor_alloc(ops, &in, iw, ih, ic) ||
        !fg_tensor_alloc(ops, &out, ow, oh, occ))
        goto done;
    pl_buf_write(ops->gpu, in.buf, 0, src, sizeof(src));

    struct fg_conv_desc d = {
        .weights = wbuf, .w_off = 0, .b_off = oc * 4 * 4 * ic, .beta_off = -1,
        .kh = 4, .kw = 4, .cin = ic, .cout = oc, .stride = 2, .pad = 1,
    };
    if (!fg_conv_transpose2d(ops, &out, &in, &d, true))
        goto done;

    size_t n = (size_t) ow * oh * occ;
    got = talloc_array(NULL, float, n);
    ref = talloc_array(NULL, float, (size_t) tw * th * oc);
    if (!pl_buf_read(ops->gpu, out.buf, 0, got, n * sizeof(float)))
        goto done;
    convt_ref(src, iw, ih, ic, wt, bias, oc, ref);

    ok = true;
    for (int Y = 0; Y < oh && ok; Y++) {
        for (int X = 0; X < ow && ok; X++) {
            for (int c = 0; c < occ; c++) {
                // PixelShuffle(2) with torch's (C, r, r) channel order.
                int y = Y / 2, x = X / 2;
                int o = c * 4 + (Y % 2) * 2 + (X % 2);
                float want = ref[(y * tw + x) * oc + o];
                float have = got[(Y * ow + X) * occ + c];
                if (fabsf(have - want) > 1e-5f) {
                    MP_ERR(ops, "conv_transpose self-test failed at "
                           "(%d,%d,%d): got %f, want %f\n", Y, X, c,
                           have, want);
                    ok = false;
                    break;
                }
            }
        }
    }

done:
    talloc_free(got);
    talloc_free(ref);
    if (wbuf)
        pl_buf_destroy(ops->gpu, &wbuf);
    fg_tensor_free(ops, &in);
    fg_tensor_free(ops, &out);
    return ok;
}

static bool selftest_warp_resize(struct fg_ops *ops)
{
    const int w = 8, h = 6, c = 2;
    float src[8 * 6 * 2];
    for (int i = 0; i < w * h * c; i++)
        src[i] = (float) i;

    struct fg_tensor_buf in = {0}, flow = {0}, out = {0}, big = {0};
    float *got = NULL;
    bool ok = false;

    if (!fg_tensor_alloc(ops, &in, w, h, c) ||
        !fg_tensor_alloc(ops, &flow, w, h, 4) ||
        !fg_tensor_alloc(ops, &out, w, h, c) ||
        !fg_tensor_alloc(ops, &big, w * 2, h * 2, c))
        goto done;
    pl_buf_write(ops->gpu, in.buf, 0, src, sizeof(src));

    // An integer shift of +1 in x has an exact expected answer, so this
    // catches an off-by-one or a transposed axis, which a smooth flow would
    // hide. Flow channels 2..3 are left zero to check the offset is honoured.
    if (!fg_fill_channels(ops, &flow, 0, 1, 1.0f) ||
        !fg_fill_channels(ops, &flow, 1, 3, 0.0f))
        goto done;
    if (!fg_warp(ops, &out, &in, &flow, 0))
        goto done;

    size_t n = (size_t) w * h * c;
    got = talloc_array(NULL, float, n);
    if (!pl_buf_read(ops->gpu, out.buf, 0, got, n * sizeof(float)))
        goto done;

    ok = true;
    for (int y = 0; y < h && ok; y++) {
        for (int x = 0; x < w && ok; x++) {
            int sx = x + 1 < w ? x + 1 : w - 1;   // border clamp
            for (int ch = 0; ch < c; ch++) {
                float want = src[(y * w + sx) * c + ch];
                float have = got[(y * w + x) * c + ch];
                if (fabsf(have - want) > 1e-4f) {
                    MP_ERR(ops, "warp self-test failed at (%d,%d,%d): "
                           "got %f, want %f\n", y, x, ch, have, want);
                    ok = false;
                    break;
                }
            }
        }
    }
    if (!ok)
        goto done;

    // Upscaling by exactly 2 with align_corners=false puts every output
    // sample a quarter texel inside its source cell, so the corner sample is
    // an exact copy - a cheap check that the coordinate mapping is right.
    if (!fg_resize(ops, &big, &in, 2.0f)) {
        ok = false;
        goto done;
    }
    talloc_free(got);
    got = talloc_array(NULL, float, (size_t) big.w * big.h * big.c);
    if (!pl_buf_read(ops->gpu, big.buf, 0, got,
                     (size_t) big.w * big.h * big.c * sizeof(float))) {
        ok = false;
        goto done;
    }
    float want0 = src[0] * 2.0f;             // scale_mul is applied too
    if (fabsf(got[0] - want0) > 1e-4f) {
        MP_ERR(ops, "resize self-test failed at origin: got %f, want %f\n",
               got[0], want0);
        ok = false;
    }

done:
    talloc_free(got);
    fg_tensor_free(ops, &in);
    fg_tensor_free(ops, &flow);
    fg_tensor_free(ops, &out);
    fg_tensor_free(ops, &big);
    return ok;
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

    if (ok)
        ok = selftest_conv(ops);
    if (ok)
        ok = selftest_convt(ops);
    if (ok)
        ok = selftest_warp_resize(ops);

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
