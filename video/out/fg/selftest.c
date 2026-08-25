/*
 * Frame generation: op self-tests.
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

#include "common/common.h"
#include "mpv_talloc.h"

#include "internal.h"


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

bool fg_selftest_conv(struct fg_ops *ops)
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

    // DirectML requires bound tensor offsets to be 16-byte aligned. Mirror the
    // model packer's alignment here as well, including padding before bias.
    const int weight_elems = oc * kh * kw * ic;
    const int bias_off = (weight_elems + 3) & ~3;
    float packed[2 * 3 * 3 * 3 + 3 + 2];
    memset(packed, 0, sizeof(packed));
    memcpy(packed, wt, sizeof(wt));
    memcpy(packed + bias_off, bias, sizeof(bias));

    struct fg_tensor_buf in = {0}, out = {0};
    pl_buf wbuf = NULL;
    float *got = NULL;
    bool ok = false;

    pl_fmt fmt = fg_texel_fmt(ops->gpu);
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
        .b_off = bias_off,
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

bool fg_selftest_convt(struct fg_ops *ops)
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

    // The op consumes parity-regrouped weights. `wt` stays in the natural
    // [out][kH][kW][in] order, which is what the scatter reference below
    // reads, so the rearrangement itself is under test too.
    float packed[8 * 4 * 4 * 2 + 8];
    fg_convt_rearrange(wt, oc, ic, packed);
    memcpy(packed + fg_convt_weight_elems(oc, ic), bias, sizeof(bias));

    struct fg_tensor_buf in = {0}, out = {0};
    pl_buf wbuf = NULL;
    float *got = NULL, *ref = NULL;
    bool ok = false;

    pl_fmt fmt = fg_texel_fmt(ops->gpu);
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
        .weights = wbuf, .w_off = 0,
        .b_off = (int) fg_convt_weight_elems(oc, ic), .beta_off = -1,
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

bool fg_selftest_warp_resize(struct fg_ops *ops)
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

bool fg_selftest_channels(struct fg_ops *ops)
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
    return ok;
}

bool fg_ops_selftest(struct fg_ops *ops)
{
    bool ok = fg_selftest_channels(ops) &&
              fg_selftest_conv(ops) &&
              fg_selftest_convt(ops) &&
              fg_selftest_warp_resize(ops);
    if (ok) {
        MP_VERBOSE(ops, "frame generation: compute self-test passed\n");
    } else {
        MP_ERR(ops, "frame generation: compute self-test failed; the texel "
                    "buffer path does not work on this backend\n");
    }
    return ok;
}
