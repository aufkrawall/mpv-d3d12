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
// The staged im2col patch is stored four adjacent output pixels per vec4, so
// the inner loop reads A from shared memory 128 bits at a time and the
// register micro-tile accumulates vectors instead of scalars. The global
// staging reads stay scalar and kk-fastest: four adjacent output pixels are
// ic floats apart in the NHWC input, so packing them into the vec4 *loads*
// would trade one cache line for four scattered ones.
//
// The naive form this replaced indexed the input as (sy*iw + sx)*ic + ci with
// adjacent lanes differing in x, so neighbouring lanes sat 4*ic floats apart -
// 3 KB at ic=192 - and every warp-wide load touched a separate cache line per
// lane. That measured 0.26% of the GPU's arithmetic peak.

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <libplacebo/shaders/custom.h>

#include "common/common.h"
#include "mpv_talloc.h"

#include "internal.h"
#include "dml.h"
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

// Tile shape, chosen per layer by a small deterministic search instead of
// hand-tuned tiers. Feasibility is decided by three constraints:
//
// - the thread decomposition lm = tid / NT, ln = tid % NT only covers the
//   block when MT * NT == FG_THREADS. A shape violating that computes
//   plausible-looking wrong answers (this shipped once), so it is excluded by
//   construction here and re-checked loudly by the caller.
// - the staging buffers must fit the device shared-memory limit.
// - bn is capped at cout: a 64-wide N tile on a 32-channel layer stages and
//   multiplies a half-block of guarded-out zeros, which measured slower than
//   the narrower tile it replaced.
//
// Against that, a wide register micro-tile (large rm * rn) buys
// multiply-accumulates per staged shared-memory access, but bigger blocks
// also shrink the grid, and a layer whose grid collapses to a handful of
// workgroups starves the GPU no matter how good its arithmetic intensity is
// (a 64-pixel coarse level under a 64-wide m tile is three workgroups on the
// whole device). The score therefore discounts intensity by how far the grid
// falls short of CONV_WG_FLOOR workgroups - softly, because on starved layers
// a tall register micro-tile hides shared-memory latency through ILP and
// measurably beats wider grids - and by how much of each block is live
// output rather than guarded-out padding.
struct conv_tile {
    int bm, bn, rm, rn;
};

#define CONV_WG_FLOOR 256

static struct conv_tile pick_tile(int cout, int npix, size_t max_shmem)
{
    static const int bms[] = { 8, 16, 32, 64, 128 };
    // Feasible initial value for every cout >= 1, even where its bn exceeds
    // a tiny cout; the search replaces it whenever anything scores better.
    struct conv_tile best = { .bm = 128, .bn = 4, .rm = 1, .rn = 2 };
    float best_score = -1.0f;

    for (size_t bi = 0; bi < MP_ARRAY_SIZE(bms); bi++) {
        int bm = bms[bi];
        int am = bm / 4;
        for (int rm = 1; rm <= am; rm++) {
            if (am % rm)
                continue;
            int mt = am / rm;
            int bn_max = cout < 64 ? cout : 64;
            for (int bn = 1; bn <= bn_max; bn *= 2) {
                size_t shmem = ((size_t) CONV_BK * (am + 1) * 16 +
                                (size_t) CONV_BK * (bn + 1) * 4);
                if (shmem > max_shmem)
                    continue;
                for (int rn = 1; rn <= bn && rn <= 8; rn *= 2) {
                    if (bn % rn || rm * rn > 16)
                        continue;
                    int nt = bn / rn;
                    if (mt * nt != CONV_THREADS)
                        continue;
                    long long wg = (long long)
                        ((npix + bm - 1) / bm) * ((cout + bn - 1) / bn);
                    float intensity = (float) (4 * rm * rn) / (rm + rn);
                    // Live-output fractions of the covered block: a block
                    // size far past the layer computes mostly guards.
                    float coverage =
                        (float) npix / (((npix + bm - 1) / bm) * bm) *
                        (float) cout / (((cout + bn - 1) / bn) * bn);
                    float fill = wg >= CONV_WG_FLOOR ? 1.0f
                                   : sqrtf((float) wg / CONV_WG_FLOOR);
                    float score = intensity * coverage * fill;
                    if (score > best_score) {
                        best_score = score;
                        best = (struct conv_tile) {
                            .bm = bm, .bn = bn, .rm = rm, .rn = rn };
                    }
                }
            }
        }
    }
    return best;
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
    int npix = g->mw * g->mh;
    struct conv_tile t = pick_tile(g->cout, npix,
                                   ops->gpu->glsl.max_shmem_size);
    // The thread decomposition below only covers the block when the m/n
    // thread counts multiply out to the group size. Violating that does not
    // fail loudly on its own - it computes plausible-looking wrong answers -
    // so refuse it explicitly. The search above excludes such shapes by
    // construction; this guard exists so a future edit cannot reintroduce one
    // silently.
    if ((t.bm / 4 / t.rm) * (t.bn / t.rn) != CONV_THREADS) {
        MP_ERR(ops, "conv tile %dx%d rm%d rn%d breaks the thread "
                    "decomposition\n", t.bm, t.bn, t.rm, t.rn);
        ops->failed = true;
        return false;
    }
    void *tmp = talloc_new(NULL);
    bool ok = false;

    int ktot = g->kh * g->kw * g->cin;
    int kchunks = (ktot + CONV_BK - 1) / CONV_BK;
    int mtiles = (npix + t.bm - 1) / t.bm;
    int ntiles = (g->cout + t.bn - 1) / t.bn;
    struct fg_grid grid = fg_grid_for(ops, (size_t) mtiles * ntiles);

    // The +1 paddings make the staging writes, which walk consecutive kk
    // entries, land in distinct banks; without them every lane of a warp hits
    // the same bank. fg_as is padded in vec4 granules, fg_bs in floats.
    int am = t.bm / 4;
    size_t shmem = ((size_t) CONV_BK * (am + 1) * 16 +
                    (size_t) CONV_BK * (t.bn + 1) * 4);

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
        "#define FG_AM (FG_BM / 4)\n"
        "#define FG_AMP (FG_AM + 1)\n"
        "#define FG_BNP (FG_BN + 1)\n"
        "#define FG_MT %d\n#define FG_NT %d\n#define FG_THREADS %d\n"
        "#define FG_KTOT (fg_kh * fg_kw * fg_ic)\n",
        t.bm, t.bn, CONV_BK, t.rm, t.rn,
        t.bm / 4 / t.rm, t.bn / t.rn, CONV_THREADS);

    const char *se = store_expr(g->store);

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
            "vec4 fg_acc[FG_RM][FG_RN];                                      \n"
            "for (int i = 0; i < FG_RM; i++)                                 \n"
            "    for (int j = 0; j < FG_RN; j++)                             \n"
            "        fg_acc[i][j] = vec4(0.0);                               \n"
            "for (int fg_kc = 0; fg_kc < fg_kchunks; fg_kc++) {              \n"
            "    int fg_k0 = fg_kc * FG_BK;                                  \n"
            "    barrier();                                                  \n"
            // Stage the im2col patch, four adjacent output pixels per vec4.
            // `t` runs kk fastest, so a warp still reads consecutive input
            // channels of one pixel: one cache line, not 32. The four
            // components are gathered straight-line: fxc refuses shaders
            // that index a local vector dynamically (X3511).
            "    for (int t = fg_tid; t < FG_AM * FG_BK; t += FG_THREADS) {  \n"
            "        int fg_am = t / FG_BK;                                  \n"
            "        int kk = t - fg_am * FG_BK;                             \n"
            "        int k = fg_k0 + kk;                                     \n"
            "        float v0 = 0.0, v1 = 0.0, v2 = 0.0, v3 = 0.0;           \n"
            "        if (k < FG_KTOT) {                                      \n"
            "            int ky = k / (fg_kw * fg_ic);                       \n"
            "            int r = k - ky * (fg_kw * fg_ic);                   \n"
            "            int kx = r / fg_ic;                                 \n"
            "            int c = r - kx * fg_ic;                             \n"
            // Zero outside the input is exactly the padding the reference
            // applies, so no separate border case is needed.
            "            int m = fg_m0 + fg_am * 4;                          \n"
            "            if (m < fg_npix) {                                  \n"
            "                int oy = m / fg_mw;                             \n"
            "                int sy = oy * fg_stride - fg_pady + ky;         \n"
            "                int sx = (m - oy * fg_mw) * fg_stride - fg_padx + kx; \n"
            "                if (sy >= 0 && sy < fg_ih && sx >= 0 && sx < fg_iw) \n"
            "                    v0 = imageLoad(fg_src,                      \n"
            "                            (sy * fg_iw + sx) * fg_ic + c).r;   \n"
            "            }                                                   \n"
            "            if (m + 1 < fg_npix) {                              \n"
            "                int oy = (m + 1) / fg_mw;                       \n"
            "                int sy = oy * fg_stride - fg_pady + ky;         \n"
            "                int sx = ((m + 1) - oy * fg_mw) * fg_stride - fg_padx + kx; \n"
            "                if (sy >= 0 && sy < fg_ih && sx >= 0 && sx < fg_iw) \n"
            "                    v1 = imageLoad(fg_src,                      \n"
            "                            (sy * fg_iw + sx) * fg_ic + c).r;   \n"
            "            }                                                   \n"
            "            if (m + 2 < fg_npix) {                              \n"
            "                int oy = (m + 2) / fg_mw;                       \n"
            "                int sy = oy * fg_stride - fg_pady + ky;         \n"
            "                int sx = ((m + 2) - oy * fg_mw) * fg_stride - fg_padx + kx; \n"
            "                if (sy >= 0 && sy < fg_ih && sx >= 0 && sx < fg_iw) \n"
            "                    v2 = imageLoad(fg_src,                      \n"
            "                            (sy * fg_iw + sx) * fg_ic + c).r;   \n"
            "            }                                                   \n"
            "            if (m + 3 < fg_npix) {                              \n"
            "                int oy = (m + 3) / fg_mw;                       \n"
            "                int sy = oy * fg_stride - fg_pady + ky;         \n"
            "                int sx = ((m + 3) - oy * fg_mw) * fg_stride - fg_padx + kx; \n"
            "                if (sy >= 0 && sy < fg_ih && sx >= 0 && sx < fg_iw) \n"
            "                    v3 = imageLoad(fg_src,                      \n"
            "                            (sy * fg_iw + sx) * fg_ic + c).r;   \n"
            "            }                                                   \n"
            "        }                                                       \n"
            "        fg_as[kk * FG_AMP + fg_am] = vec4(v0, v1, v2, v3);      \n"
            "    }                                                           \n"
            "    for (int t = fg_tid; t < FG_BN * FG_BK; t += FG_THREADS) {  \n"
            "        int ln = t / FG_BK;                                     \n"
            "        int kk = t - ln * FG_BK;                                \n"
            "        int k = fg_k0 + kk;                                     \n"
            "        int n = fg_n0 + ln;                                     \n"
            "        float v = 0.0;                                          \n"
            "        if (k < FG_KTOT && n < fg_oc)                           \n"
            "            v = imageLoad(fg_w, fg_woff + n * FG_KTOT + k).r;   \n"
            "        fg_bs[kk * FG_BNP + ln] = v;                            \n"
            "    }                                                           \n"
            "    barrier();                                                  \n"
            "    for (int kk = 0; kk < FG_BK; kk++) {                        \n"
            "        float bv[FG_RN];                                        \n"
            "        for (int j = 0; j < FG_RN; j++)                         \n"
            "            bv[j] = fg_bs[kk * FG_BNP + fg_ln + j * FG_NT];     \n"
            "        for (int i = 0; i < FG_RM; i++) {                       \n"
            "            vec4 av = fg_as[kk * FG_AMP + fg_lm + i * FG_MT];   \n"
            "            for (int j = 0; j < FG_RN; j++)                     \n"
            "                fg_acc[i][j] += av * bv[j];                     \n"
            "        }                                                       \n"
            "    }                                                           \n"
            "}                                                               \n"
            "for (int i = 0; i < FG_RM; i++) {                               \n"
            "    int fg_mb = fg_m0 + (fg_lm + i * FG_MT) * 4;                \n"
            "    for (int j = 0; j < FG_RN; j++) {                           \n"
            "        int fg_o = fg_n0 + fg_ln + j * FG_NT;                   \n"
            "        if (fg_o >= fg_oc)                                      \n"
            "            continue;                                           \n"
            "        float fg_bias = imageLoad(fg_w, fg_boff + fg_o).r;      \n"
            "        float fg_beta = 0.0;                                    \n"
            "        if (fg_res != 0)                                        \n"
            "            fg_beta = imageLoad(fg_w, fg_betaoff + fg_o).r;     \n"
            // One copy per pixel component, unrolled: fxc cannot index a
            // local vector dynamically.
            "        if (fg_mb + 0 < fg_npix) {                              \n"
            "            int fg_p = fg_mb + 0;                               \n"
            "            float fg_v = fg_acc[i][j].x + fg_bias;              \n"
            "            if (fg_res != 0)                                    \n"
            "                fg_v = fg_v * fg_beta +                         \n"
            "                       imageLoad(fg_src, fg_p * fg_ic + fg_o).r;\n"
            "            if (fg_act != 0 && fg_v < 0.0)                      \n"
            "                fg_v *= 0.2;                                    \n"
            "            %s"
            "            imageStore(fg_dst, fg_di, vec4(fg_v));              \n"
            "        }                                                       \n"
            "        if (fg_mb + 1 < fg_npix) {                              \n"
            "            int fg_p = fg_mb + 1;                               \n"
            "            float fg_v = fg_acc[i][j].y + fg_bias;              \n"
            "            if (fg_res != 0)                                    \n"
            "                fg_v = fg_v * fg_beta +                         \n"
            "                       imageLoad(fg_src, fg_p * fg_ic + fg_o).r;\n"
            "            if (fg_act != 0 && fg_v < 0.0)                      \n"
            "                fg_v *= 0.2;                                    \n"
            "            %s"
            "            imageStore(fg_dst, fg_di, vec4(fg_v));              \n"
            "        }                                                       \n"
            "        if (fg_mb + 2 < fg_npix) {                              \n"
            "            int fg_p = fg_mb + 2;                               \n"
            "            float fg_v = fg_acc[i][j].z + fg_bias;              \n"
            "            if (fg_res != 0)                                    \n"
            "                fg_v = fg_v * fg_beta +                         \n"
            "                       imageLoad(fg_src, fg_p * fg_ic + fg_o).r;\n"
            "            if (fg_act != 0 && fg_v < 0.0)                      \n"
            "                fg_v *= 0.2;                                    \n"
            "            %s"
            "            imageStore(fg_dst, fg_di, vec4(fg_v));              \n"
            "        }                                                       \n"
            "        if (fg_mb + 3 < fg_npix) {                              \n"
            "            int fg_p = fg_mb + 3;                               \n"
            "            float fg_v = fg_acc[i][j].w + fg_bias;              \n"
            "            if (fg_res != 0)                                    \n"
            "                fg_v = fg_v * fg_beta +                         \n"
            "                       imageLoad(fg_src, fg_p * fg_ic + fg_o).r;\n"
            "            if (fg_act != 0 && fg_v < 0.0)                      \n"
            "                fg_v *= 0.2;                                    \n"
            "            %s"
            "            imageStore(fg_dst, fg_di, vec4(fg_v));              \n"
            "        }                                                       \n"
            "    }                                                           \n"
            "}                                                               \n",
            se, se, se, se);

    ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "fg conv2d",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { CONV_THREADS, 1 },
        .compute_shmem = shmem,
        .prelude = prelude,
        .header =
            "shared vec4 fg_as[FG_BK * FG_AMP];                              \n"
            "shared float fg_bs[FG_BK * FG_BNP];                             \n",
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
             fg_prof_timer(ops, "%s %dx%d %d->%d k%d s%d [t%dx%d r%dx%d]",
                           g->what, g->mw, g->mh, g->cin, g->cout,
                           g->kw, g->stride, t.bm, t.bn, t.rm, t.rn));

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

    if (ops->dml) {
        bool ok = fg_dml_conv2d(ops->dml, dst, src, d);
        if (!ok)
            ops->failed = true;
        return ok;
    }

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

bool fg_conv2d_join(struct fg_ops *ops, struct fg_tensor_buf *dst,
                    const struct fg_tensor_buf *const *srcs, int num_srcs,
                    const char *weight_name, int stride, int pad,
                    enum fg_act act)
{
    if (!ops->dml || !ops->model || !ops->weights || !srcs || num_srcs < 1)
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

    int cin = 0;
    for (int i = 0; i < num_srcs; i++) {
        if (!srcs[i])
            return false;
        cin += srcs[i]->c;
    }
    if (cin != w->dims[3]) {
        MP_ERR(ops, "DirectML join has %d channels, %s expects %d\n",
               cin, weight_name, w->dims[3]);
        return false;
    }

    struct fg_conv_desc d = {
        .weights = ops->weights,
        .w_off = (int) (w->offset / 4),
        .b_off = (int) (b->offset / 4),
        .beta_off = -1,
        .cout = w->dims[0], .kh = w->dims[1], .kw = w->dims[2],
        .cin = w->dims[3],
        .stride = stride, .pad = pad, .act = act,
    };
    return fg_dml_conv2d_join(ops->dml, dst, srcs, num_srcs, &d);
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
