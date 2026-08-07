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

// Both convolutions are the same implicit GEMM:
//
//     C[m][n] = bias[n] + sum_k A[m][k] * B[n][k]
//
// with m an output pixel, n an output channel and k running over the kernel
// footprint (ky, kx, ci). B is the weight tensor, stored [out][kH][kW][in] and
// therefore already contiguous in k; A is the im2col gather of the input.
//
// One workgroup owns a BM x BN block of C and marches over k in BK-sized
// chunks staged in shared memory, so the global reads run along the contiguous
// axis of both operands and each staged value is reused BM or BN times.
//
// The naive form this replaced indexed the input as (sy*iw + sx)*ic + ci with
// adjacent lanes differing in x, so neighbouring lanes sat 4*ic floats apart -
// 3 KB at ic=192 - and every warp-wide load touched a separate cache line per
// lane. That measured 0.26% of the GPU's arithmetic peak.

#include <stdio.h>
#include <string.h>

#include <libplacebo/shaders/custom.h>

#include "common/common.h"
#include "mpv_talloc.h"

#include "internal.h"
#include "prof.h"

// Reduction chunk. Fixed: it only trades shared memory against the number of
// barriers, and 32 keeps the staging reads a full cache line wide.
#define CONV_BK 32
#define CONV_THREADS 64

// How the epilogue turns (pixel, channel) into a destination texel.
enum conv_store {
    // dst[m * dst_c + o]. The m grid is the destination grid.
    CONV_STORE_DENSE = 0,
    // One parity phase of a stride-2 transposed convolution: the m grid is the
    // *input* grid and the result lands at (2y + phase_y, 2x + phase_x).
    CONV_STORE_CONVT,
    // ... with a pixel shuffle of 2 folded into the write.
    CONV_STORE_CONVT_SHUFFLE,
};

struct conv_gemm {
    struct fg_tensor_buf *dst;
    const struct fg_tensor_buf *src;
    pl_buf weights;
    int w_off, b_off, beta_off;     // texel offsets; beta_off < 0 = no residual
    int kh, kw, cin, cout;
    int stride, pad_y, pad_x;
    enum fg_act act;
    enum conv_store store;
    int phase_y, phase_x;
    int mw, mh;                     // the m grid
    const char *what;               // profiling label
};

// Tile shape, chosen from the output channel count.
//
// A fixed 32-wide N tile wastes most of its work when a layer has 4 output
// channels, and the head's final transposed convolution has exactly that. The
// thread count stays 64 in every variant, so only the register micro-tile and
// the shared-memory footprint change.
struct conv_tile {
    int bm, bn, rm, rn;
};

static struct conv_tile pick_tile(int cout)
{
    if (cout >= 32)
        return (struct conv_tile) { .bm = 32,  .bn = 32, .rm = 4,  .rn = 4 };
    if (cout >= 16)
        return (struct conv_tile) { .bm = 64,  .bn = 16, .rm = 8,  .rn = 2 };
    if (cout >= 8)
        return (struct conv_tile) { .bm = 128, .bn = 8,  .rm = 16, .rn = 1 };
    return (struct conv_tile) { .bm = 128, .bn = 4,  .rm = 8,  .rn = 1 };
}

// The destination index, as a GLSL expression over `fg_p` (the m index) and
// `fg_o` (the output channel). fg_dw / fg_dc are the destination geometry.
static const char *store_expr(enum conv_store store)
{
    switch (store) {
    case CONV_STORE_DENSE:
        return "int fg_di = fg_p * fg_dc + fg_o;                          \n";
    case CONV_STORE_CONVT:
        return "int fg_my = fg_p / fg_mw;                                 \n"
               "int fg_mx = fg_p - fg_my * fg_mw;                         \n"
               "int fg_di = ((fg_my * 2 + fg_phy) * fg_dw +               \n"
               "             (fg_mx * 2 + fg_phx)) * fg_dc + fg_o;        \n";
    case CONV_STORE_CONVT_SHUFFLE:
        // torch PixelShuffle(2) channel order is (C, r, r): the low two bits
        // of the transposed-conv output channel select the sub-position.
        return "int fg_my = fg_p / fg_mw;                                 \n"
               "int fg_mx = fg_p - fg_my * fg_mw;                         \n"
               "int fg_sub = fg_o & 3;                                    \n"
               "int fg_dy = (fg_my * 2 + fg_phy) * 2 + (fg_sub >> 1);     \n"
               "int fg_dx = (fg_mx * 2 + fg_phx) * 2 + (fg_sub & 1);      \n"
               "int fg_di = (fg_dy * fg_dw + fg_dx) * fg_dc + (fg_o >> 2);\n";
    }
    return NULL;
}

static bool conv_gemm(struct fg_ops *ops, const struct conv_gemm *g)
{
    struct conv_tile t = pick_tile(g->cout);
    void *tmp = talloc_new(NULL);
    bool ok = false;

    int npix = g->mw * g->mh;
    int ktot = g->kh * g->kw * g->cin;
    int kchunks = (ktot + CONV_BK - 1) / CONV_BK;
    int mtiles = (npix + t.bm - 1) / t.bm;
    int ntiles = (g->cout + t.bn - 1) / t.bn;
    struct fg_grid grid = fg_grid_for(ops, (size_t) mtiles * ntiles);

    // The +1 padding makes the staging writes, which run along kk with a
    // stride of the tile width, land in distinct banks; without it every lane
    // of a warp hits the same bank.
    size_t shmem = ((size_t) CONV_BK * (t.bm + 1) +
                    (size_t) CONV_BK * (t.bn + 1)) * sizeof(float);

    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc descs[] = {
        fg_desc_store("fg_dst", g->dst),
        fg_desc_load("fg_src", g->src->buf),
        fg_desc_load("fg_w", g->weights),
    };
    int use_res = g->beta_off >= 0 ? 1 : 0;
    int use_act = g->act == FG_ACT_LRELU ? 1 : 0;
    int beta_off = use_res ? g->beta_off : 0;
    // Spatial extents stay uniforms: they change with resolution, and baking
    // them in would recompile every shader on resize.
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_iw"),   .data = &g->src->w },
        { .var = pl_var_int("fg_ih"),   .data = &g->src->h },
        { .var = pl_var_int("fg_mw"),   .data = &g->mw },
        { .var = pl_var_int("fg_dw"),   .data = &g->dst->w },
        { .var = pl_var_int("fg_dc"),   .data = &g->dst->c },
        { .var = pl_var_int("fg_woff"), .data = &g->w_off },
        { .var = pl_var_int("fg_boff"), .data = &g->b_off },
        { .var = pl_var_int("fg_betaoff"), .data = &beta_off },
        { .var = pl_var_int("fg_phy"),  .data = &g->phase_y },
        { .var = pl_var_int("fg_phx"),  .data = &g->phase_x },
        { .var = pl_var_int("fg_npix"), .data = &npix },
        { .var = pl_var_int("fg_mtiles"), .data = &mtiles },
        { .var = pl_var_int("fg_gridw"), .data = &grid.w },
        // Deliberately a uniform, not a constant: a compile-time trip count
        // invites the shader compiler to fully unroll a loop that contains two
        // barriers and the whole inner product.
        { .var = pl_var_int("fg_kchunks"), .data = &kchunks },
    };

    // Everything the inner loops are bounded by is a compile-time constant, so
    // the kernel loops unroll and the divisions by fg_ic below become
    // multiply-shift sequences. The network only has a handful of distinct
    // conv shapes, so this costs a bounded number of extra compiles, cached
    // like any other shader.
    struct pl_shader_const consts[] = {
        { .type = PL_VAR_SINT, .name = "fg_ic",    .data = &g->cin,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_oc",    .data = &g->cout,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_kh",    .data = &g->kh,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_kw",    .data = &g->kw,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_stride", .data = &g->stride,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_pady", .data = &g->pad_y,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_padx", .data = &g->pad_x,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_res",  .data = &use_res,
          .compile_time = true },
        { .type = PL_VAR_SINT, .name = "fg_act",  .data = &use_act,
          .compile_time = true },
    };

    const char *prelude = talloc_asprintf(tmp,
        "#define FG_BM %d\n#define FG_BN %d\n#define FG_BK %d\n"
        "#define FG_RM %d\n#define FG_RN %d\n"
        "#define FG_MT %d\n#define FG_NT %d\n#define FG_THREADS %d\n"
        "#define FG_KTOT (fg_kh * fg_kw * fg_ic)\n",
        t.bm, t.bn, CONV_BK, t.rm, t.rn,
        t.bm / t.rm, t.bn / t.rn, CONV_THREADS);

    const char *body = talloc_asprintf(tmp,
            "int fg_tid = int(gl_LocalInvocationID.x);                       \n"
            "int fg_tile = int(gl_WorkGroupID.y) * fg_gridw +                \n"
            "              int(gl_WorkGroupID.x);                            \n"
            // A tile past the end produces m0 >= npix and n0 >= oc, so every
            // load reads zero and every store is guarded out. That keeps the
            // barriers below in unconditional control flow, which is what the
            // 2D grid fold would otherwise put at risk.
            "int fg_m0 = (fg_tile %% fg_mtiles) * FG_BM;                     \n"
            "int fg_n0 = (fg_tile / fg_mtiles) * FG_BN;                      \n"
            "int fg_ln = fg_tid %% FG_NT;                                    \n"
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
            "            int oy = m / fg_mw;                                 \n"
            "            int ox = m - oy * fg_mw;                            \n"
            "            int sy = oy * fg_stride - fg_pady + ky;             \n"
            "            int sx = ox * fg_stride - fg_padx + kx;             \n"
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
            "        %s"
            "        imageStore(fg_dst, fg_di, vec4(fg_v));                  \n"
            "    }                                                           \n"
            "}                                                               \n",
            store_expr(g->store));

    ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg conv2d",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { CONV_THREADS, 1 },
        .compute_shmem = shmem,
        .prelude = prelude,
        .header =
            "shared float fg_as[FG_BK * (FG_BM + 1)];                        \n"
            "shared float fg_bs[FG_BK * (FG_BN + 1)];                        \n",
        .body = body,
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
        goto done;
    }
    ok = fg_dispatch_grid(ops, sh, grid,
             fg_prof_timer(ops, "%s %dx%d %d->%d k%d s%d", g->what,
                           g->mw, g->mh, g->cin, g->cout, g->kw, g->stride));

done:
    talloc_free(tmp);
    return ok;
}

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

    return conv_gemm(ops, &(struct conv_gemm) {
        .dst = dst, .src = src,
        .weights = d->weights,
        .w_off = d->w_off, .b_off = d->b_off, .beta_off = d->beta_off,
        .kh = d->kh, .kw = d->kw, .cin = d->cin, .cout = d->cout,
        .stride = d->stride, .pad_y = d->pad, .pad_x = d->pad,
        .act = d->act,
        .store = CONV_STORE_DENSE,
        .mw = dst->w, .mh = dst->h,
        .what = "conv2d",
    });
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

// A stride-2, pad-1, 4x4 transposed convolution is four ordinary 2x2
// convolutions, one per output parity.
//
// Output row Y = 2y + py draws on kernel rows ky with ny = Y + 1 - ky even,
// i.e. ky congruent to py + 1 mod 2 - two of the four - and reads input row
// sy = ny/2. Writing those two as a 2-tap kernel over sy = y - pad + a gives
//
//     ky(py, a) = (3 - py) - 2a,   pad(py) = 1 - py
//
// so each parity is a 2x2 convolution on the input grid with its own padding,
// and the four together cover the output exactly. Expressing it instead as one
// 3x3 convolution with zeros in the unused taps would also work and need no
// weight rearrangement, but it would do 2.25x the multiply-accumulates.
void fg_convt_rearrange(const float *w, int cout, int cin, float *out)
{
    for (int py = 0; py < 2; py++) {
        for (int px = 0; px < 2; px++) {
            float *phase = out + (size_t) (py * 2 + px) * cout * 4 * cin;
            for (int o = 0; o < cout; o++) {
                for (int a = 0; a < 2; a++) {
                    int ky = (3 - py) - 2 * a;
                    for (int b = 0; b < 2; b++) {
                        int kx = (3 - px) - 2 * b;
                        const float *src =
                            w + (((size_t) o * 4 + ky) * 4 + kx) * cin;
                        float *dst =
                            phase + (((size_t) o * 2 + a) * 2 + b) * cin;
                        memcpy(dst, src, cin * sizeof(float));
                    }
                }
            }
        }
    }
}

size_t fg_convt_weight_elems(int cout, int cin)
{
    return (size_t) cout * 16 * cin;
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
    // The shuffle only permutes which (position, channel) of the transposed
    // convolution an output element comes from, so it is folded into the
    // write; materialising the intermediate would be pure bandwidth.
    int want_w = src->w * 2, want_h = src->h * 2, want_c = d->cout;
    if (pixel_shuffle) {
        if (d->cout % 4)
            return false;
        want_w *= 2; want_h *= 2; want_c /= 4;
    }
    if (dst->w != want_w || dst->h != want_h || dst->c != want_c)
        return false;

    size_t phase = (size_t) d->cout * 4 * d->cin;
    for (int py = 0; py < 2; py++) {
        for (int px = 0; px < 2; px++) {
            bool ok = conv_gemm(ops, &(struct conv_gemm) {
                .dst = dst, .src = src,
                .weights = d->weights,
                .w_off = d->w_off + (int) ((py * 2 + px) * phase),
                .b_off = d->b_off,
                .beta_off = -1,
                .kh = 2, .kw = 2, .cin = d->cin, .cout = d->cout,
                .stride = 1, .pad_y = 1 - py, .pad_x = 1 - px,
                .act = d->act,
                .store = pixel_shuffle ? CONV_STORE_CONVT_SHUFFLE
                                       : CONV_STORE_CONVT,
                .phase_y = py, .phase_x = px,
                .mw = src->w, .mh = src->h,
                .what = "conv_transpose2d",
            });
            if (!ok)
                return false;
        }
    }
    return true;
}
