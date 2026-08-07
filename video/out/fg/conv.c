/*
 * Frame generation: the convolutions.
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

#include <stdio.h>
#include <string.h>

#include <libplacebo/shaders/custom.h>

#include "common/common.h"

#include "internal.h"
#include "prof.h"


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
        fg_desc_store("fg_dst", dst),
        fg_desc_load("fg_src", src->buf),
        fg_desc_load("fg_w", d->weights),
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
    return fg_dispatch_grid(ops, sh, grid,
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

    struct fg_grid grid = fg_grid_1d(ops, (size_t) dst->w * dst->h * dst->c);
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        fg_desc_store("fg_dst", dst),
        fg_desc_load("fg_src", src->buf),
        fg_desc_load("fg_w", d->weights),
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
    return fg_dispatch_grid(ops, sh, grid,
        fg_prof_timer(ops, "conv_transpose2d %dx%d %d->%d", dst->w, dst->h,
                      d->cin, dst->c));
}
