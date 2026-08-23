/*
 * Frame generation: the RIFE IFNet graph.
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
#include <stdio.h>

#include "common/common.h"
#include "mpv_talloc.h"
#include "osdep/timer.h"

#include "internal.h"
#include "fixture.h"
#include "net.h"
#include "prof.h"

// Architecture, pinned against TOOLS/fg/ifnet.py, which is the validated spec.
// Do not "simplify" any of these without re-running that reference.
static const int BLOCK_C[FG_NUM_BLOCKS] = { 192, 128, 96, 64, 32 };
static const float BASE_SCALE[FG_NUM_BLOCKS] = { 16, 8, 4, 2, 1 };

// Channel budget of a block's concatenated input. Block 0 sees
// img0(3) + img1(3) + f0(4) + f1(4) + timestep(1); every later block adds the
// previous flow(4), mask(1) and feat(8) on top, hence 15 and 28.
#define IN_CH_FIRST 15
#define IN_CH_REST  28
#define HEAD_CH     4     // Head encoder output
#define OUT_CH      13    // flow(4) + mask(1) + feat(8) after the pixel shuffle
#define FEAT_CH     8

// The transposed convolutions: the head's cnn3, then each block's lastconv.
// They are the only layers whose weights need regrouping, and the network is
// the only thing that knows which layers those are - the blob does not mark
// them - so the buffer is owned here rather than by the op layer.
#define NUM_CONVT (FG_NUM_BLOCKS + 1)

struct convt_layer {
    int w_off, b_off;     // texel offsets into fg_net.convt_w
    int cout, cin;
};

struct fg_net {
    struct fg_ops *ops;
    int src_w, src_h;     // requested size
    int w, h;             // padded inference size
    int out_w, out_h;     // padded output size, w*div by construction
    int div;              // inference downscale factor, >= 1
    bool inference_only;  // full-resolution tail is supplied by the caller
    float scale;
    float scales[FG_NUM_BLOCKS];

    pl_buf convt_w;
    struct convt_layer convt[NUM_CONVT];

    // Persistent state across the pyramid.
    struct fg_tensor_buf f0, f1;          // Head features, full res
    // Two flow buffers plus a residual. The accumulation alternates between
    // them because fg_add binds its inputs read-only and its output
    // write-only, so the destination may not alias an input.
    struct fg_tensor_buf flow_buf[2];
    int flow_cur;
    struct fg_tensor_buf flow_res;
    struct fg_tensor_buf mask;             // 1 channel
    struct fg_tensor_buf feat;             // 8 channels
    struct fg_tensor_buf warped0, warped1; // 3 channels
    struct fg_tensor_buf wf0, wf1;         // warped Head features

    // Scratch reused by every block. `a`/`b` ping-pong through the residual
    // stack; `blk_in` is the concatenated, already-downsampled block input.
    struct fg_tensor_buf blk_in, a, b, tmp;
    // Head encoder scratch.
    struct fg_tensor_buf h0, h1;

    // Only allocated when div > 1: the downsampled inputs the pyramid sees,
    // and the full-resolution flow, mask and warps the result is built from.
    struct fg_tensor_buf small0, small1;
    struct fg_tensor_buf big_flow, big_mask, big0, big1;
};

// Name the i'th transposed convolution: 0 is the head's, 1..N each block's.
static void convt_names(int i, char *w, char *b, size_t size)
{
    if (i == 0) {
        snprintf(w, size, "encode.cnn3.weight");
        snprintf(b, size, "encode.cnn3.bias");
    } else {
        snprintf(w, size, "block%d.lastconv.weight", i - 1);
        snprintf(b, size, "block%d.lastconv.bias", i - 1);
    }
}

// Regroup every transposed-conv kernel by output parity and upload the lot,
// biases included, as one buffer. Biases ride along so the op needs a single
// weight binding, the same as an ordinary convolution.
static bool build_convt_weights(struct fg_net *net)
{
    struct fg_ops *ops = net->ops;
    const struct fg_tensor *wt[NUM_CONVT], *bt[NUM_CONVT];
    char wname[128], bname[128];
    size_t total = 0;

    for (int i = 0; i < NUM_CONVT; i++) {
        convt_names(i, wname, bname, sizeof(wname));
        wt[i] = fg_model_find(ops->model, wname);
        bt[i] = fg_model_find(ops->model, bname);
        if (!wt[i] || !bt[i] || wt[i]->kind != FG_TENSOR_CONV) {
            MP_ERR(ops, "model is missing %s or %s\n", wname, bname);
            return false;
        }
        if (wt[i]->dims[1] != 4 || wt[i]->dims[2] != 4) {
            MP_ERR(ops, "%s is not a 4x4 kernel\n", wname);
            return false;
        }
        net->convt[i].cout = wt[i]->dims[0];
        net->convt[i].cin = wt[i]->dims[3];
        net->convt[i].w_off = (int) total;
        total += fg_convt_weight_elems(net->convt[i].cout, net->convt[i].cin);
        net->convt[i].b_off = (int) total;
        total += net->convt[i].cout;
    }

    float *staging = talloc_array(NULL, float, total);
    const float *base = (const float *) ops->model->data;
    for (int i = 0; i < NUM_CONVT; i++) {
        fg_convt_rearrange(base + wt[i]->offset / 4,
                           net->convt[i].cout, net->convt[i].cin,
                           staging + net->convt[i].w_off);
        memcpy(staging + net->convt[i].b_off, base + bt[i]->offset / 4,
               net->convt[i].cout * sizeof(float));
    }

    net->convt_w = pl_buf_create(ops->gpu, pl_buf_params(
        .size = total * sizeof(float),
        .format = fg_texel_fmt(ops->gpu),
        .storable = true,
        .initial_data = staging,
    ));
    talloc_free(staging);
    if (!net->convt_w) {
        MP_ERR(ops, "failed uploading %zu regrouped weight elements\n", total);
        return false;
    }
    return true;
}

static int pad_multiple(const float *scales)
{
    float mx = 0;
    for (int i = 0; i < FG_NUM_BLOCKS; i++)
        mx = MPMAX(mx, scales[i]);
    return (int) (mx * 4);
}

static struct fg_net *net_create(void *ta_parent, struct fg_ops *ops,
                                 int w, int h, float scale, int div,
                                 bool inference_only)
{
    if (w <= 0 || h <= 0 || !(scale > 0) || div < 1)
        return NULL;

    struct fg_net *net = talloc_zero(ta_parent, struct fg_net);
    net->ops = ops;
    net->src_w = w;
    net->src_h = h;
    net->scale = scale;
    net->div = div;
    net->inference_only = inference_only;
    for (int i = 0; i < FG_NUM_BLOCKS; i++)
        net->scales[i] = BASE_SCALE[i] / scale;

    // Pad the *inference* size to the pyramid multiple, then derive the output
    // size from it, so the final upsample is exactly `div` in both axes and
    // the flow magnitude scaling is a single factor.
    int mult = pad_multiple(net->scales);
    // The pyramid halves grid dimensions twice per block and pixel-shuffles
    // them back, which only stays integral when the padded multiple is itself
    // a multiple of 16. Other flow-scale values produce odd intermediate
    // sizes: an op fails quietly and every frame falls back to real frames -
    // which looks exactly like healthy low-load playback. Refuse loudly.
    if (mult % 16 != 0) {
        MP_ERR(ops, "frame generation: flow-scale %.3g produces unsupported "
                    "pyramid multiple %d; use 1, 0.5, 0.25 or 0.8\n",
               scale, mult);
        talloc_free(net);
        return NULL;
    }
    net->w = ((w + div - 1) / div + mult - 1) / mult * mult;
    net->h = ((h + div - 1) / div + mult - 1) / mult * mult;
    net->out_w = net->w * div;
    net->out_h = net->h * div;

    MP_VERBOSE(ops, "frame generation: %dx%d -> output %dx%d, inference %dx%d "
               "(scale %.3g, div %d, pyramid multiple %d)\n",
               w, h, net->out_w, net->out_h, net->w, net->h, scale, div, mult);

    bool ok = fg_tensor_alloc(ops, &net->f0, net->w, net->h, HEAD_CH) &&
              fg_tensor_alloc(ops, &net->f1, net->w, net->h, HEAD_CH) &&
              fg_tensor_alloc(ops, &net->wf0, net->w, net->h, HEAD_CH) &&
              fg_tensor_alloc(ops, &net->wf1, net->w, net->h, HEAD_CH) &&
              fg_tensor_alloc(ops, &net->flow_buf[0], net->w, net->h, 4) &&
              fg_tensor_alloc(ops, &net->flow_buf[1], net->w, net->h, 4) &&
              fg_tensor_alloc(ops, &net->flow_res, net->w, net->h, 4) &&
              fg_tensor_alloc(ops, &net->mask, net->w, net->h, 1) &&
              fg_tensor_alloc(ops, &net->feat, net->w, net->h, FEAT_CH) &&
              fg_tensor_alloc(ops, &net->warped0, net->w, net->h, 3) &&
              fg_tensor_alloc(ops, &net->warped1, net->w, net->h, 3);
    if (ok && div > 1 && !inference_only) {
        ok = fg_tensor_alloc(ops, &net->small0, net->w, net->h, 3) &&
             fg_tensor_alloc(ops, &net->small1, net->w, net->h, 3) &&
             fg_tensor_alloc(ops, &net->big_flow, net->out_w, net->out_h, 4) &&
             fg_tensor_alloc(ops, &net->big_mask, net->out_w, net->out_h, 1) &&
             fg_tensor_alloc(ops, &net->big0, net->out_w, net->out_h, 3) &&
             fg_tensor_alloc(ops, &net->big1, net->out_w, net->out_h, 3);
    }
    if (!ok || !build_convt_weights(net)) {
        fg_net_destroy(&net);
        return NULL;
    }
    return net;
}

struct fg_net *fg_net_create(void *ta_parent, struct fg_ops *ops,
                             int w, int h, float scale, int div)
{
    return net_create(ta_parent, ops, w, h, scale, div, false);
}

struct fg_net *fg_net_create_inference(void *ta_parent, struct fg_ops *ops,
                                       int w, int h, float scale, int div)
{
    return net_create(ta_parent, ops, w, h, scale, div, true);
}

void fg_net_destroy(struct fg_net **p_net)
{
    struct fg_net *net = *p_net;
    if (!net)
        return;
    struct fg_tensor_buf *all[] = {
        &net->f0, &net->f1, &net->wf0, &net->wf1,
        &net->flow_buf[0], &net->flow_buf[1], &net->flow_res,
        &net->mask, &net->feat, &net->warped0, &net->warped1,
        &net->blk_in, &net->a, &net->b, &net->tmp, &net->h0, &net->h1,
        &net->small0, &net->small1, &net->big_flow, &net->big_mask,
        &net->big0, &net->big1,
    };
    for (int i = 0; i < MP_ARRAY_SIZE(all); i++)
        fg_tensor_free(net->ops, all[i]);
    if (net->convt_w)
        pl_buf_destroy(net->ops->gpu, &net->convt_w);
    talloc_free(net);
    *p_net = NULL;
}

void fg_net_padded_size(const struct fg_net *net, int *w, int *h)
{
    *w = net->out_w;
    *h = net->out_h;
}

void fg_net_inference_size(const struct fg_net *net, int *w, int *h)
{
    *w = net->w;
    *h = net->h;
}

// Head: cnn0(3->16, s2) -> cnn1 -> cnn2 (16->16, s1) -> cnn3 ConvT(16->4).
// LeakyReLU after cnn0..2, none after cnn3.
static bool run_head(struct fg_net *net, struct fg_tensor_buf *dst,
                     const struct fg_tensor_buf *img)
{
    struct fg_ops *ops = net->ops;
    int hw = net->w / 2, hh = net->h / 2;

    if (!fg_tensor_alloc(ops, &net->h0, hw, hh, 16) ||
        !fg_tensor_alloc(ops, &net->h1, hw, hh, 16))
        return false;

    if (!fg_conv2d(ops, &net->h0, img, "encode.cnn0.weight", 2, 1,
                   FG_ACT_LRELU, NULL))
        return false;
    if (!fg_conv2d(ops, &net->h1, &net->h0, "encode.cnn1.weight", 1, 1,
                   FG_ACT_LRELU, NULL))
        return false;
    if (!fg_conv2d(ops, &net->h0, &net->h1, "encode.cnn2.weight", 1, 1,
                   FG_ACT_LRELU, NULL))
        return false;

    const struct convt_layer *ct = &net->convt[0];
    struct fg_conv_desc d = {
        .weights = net->convt_w,
        .w_off = ct->w_off,
        .b_off = ct->b_off,
        .beta_off = -1,
        .cout = ct->cout, .kh = 4, .kw = 4, .cin = ct->cin,
        .stride = 2, .pad = 1,
    };
    return fg_conv_transpose2d(ops, dst, &net->h0, &d, false);
}

// One IFBlock. `in` is already concatenated and downsampled to (bw, bh);
// results are written at full resolution into flow_out/mask/feat.
static bool run_block(struct fg_net *net, int idx,
                      const struct fg_tensor_buf *in,
                      struct fg_tensor_buf *flow_out)
{
    struct fg_ops *ops = net->ops;
    int c = BLOCK_C[idx];
    int bw = in->w, bh = in->h;
    char name[128];

    // conv0: two stride-2 convolutions, in -> c/2 -> c.
    if (!fg_tensor_alloc(ops, &net->a, bw / 2, bh / 2, c / 2))
        return false;
    snprintf(name, sizeof(name), "block%d.conv0.0.conv.weight", idx);
    if (!fg_conv2d(ops, &net->a, in, name, 2, 1, FG_ACT_LRELU, NULL))
        return false;

    if (!fg_tensor_alloc(ops, &net->b, bw / 4, bh / 4, c))
        return false;
    snprintf(name, sizeof(name), "block%d.conv0.1.conv.weight", idx);
    if (!fg_conv2d(ops, &net->b, &net->a, name, 2, 1, FG_ACT_LRELU, NULL))
        return false;

    // 8 residual blocks: lrelu(conv(x) * beta + x). Ping-pong between two
    // buffers, since the op cannot read and write the same tensor.
    if (!fg_tensor_alloc(ops, &net->a, bw / 4, bh / 4, c))
        return false;
    struct fg_tensor_buf *cur = &net->b, *nxt = &net->a;
    for (int j = 0; j < 8; j++) {
        char beta[128];
        snprintf(name, sizeof(name), "block%d.convblock.%d.conv.weight",
                 idx, j);
        snprintf(beta, sizeof(beta), "block%d.convblock.%d.beta", idx, j);
        if (!fg_conv2d(ops, nxt, cur, name, 1, 1, FG_ACT_LRELU, beta))
            return false;
        struct fg_tensor_buf *swap = cur;
        cur = nxt;
        nxt = swap;
    }

    // lastconv: ConvT(c -> 52) + PixelShuffle(2), which lands back at (bw, bh)
    // because conv0 downsampled by 4 and this upsamples by 2 twice.
    const struct convt_layer *ct = &net->convt[idx + 1];
    struct fg_conv_desc d = {
        .weights = net->convt_w,
        .w_off = ct->w_off,
        .b_off = ct->b_off,
        .beta_off = -1,
        .cout = ct->cout, .kh = 4, .kw = 4, .cin = ct->cin,
        .stride = 2, .pad = 1,
    };
    if (!fg_tensor_alloc(ops, &net->tmp, bw, bh, OUT_CH))
        return false;
    if (!fg_conv_transpose2d(ops, &net->tmp, cur, &d, true))
        return false;

    // Back to full resolution. The flow is in pixels, so rescaling the field
    // has to scale its magnitude by the same factor - that is the `* scale`
    // in the reference, and forgetting it makes the motion come out too small.
    float s = (float) net->w / bw;
    if (!fg_resize_into(net->ops, flow_out, 0, &net->tmp, 0, 4, s))
        return false;
    if (!fg_resize_into(net->ops, &net->mask, 0, &net->tmp, 4, 1, 1.0f))
        return false;
    if (!fg_resize_into(net->ops, &net->feat, 0, &net->tmp, 5, FEAT_CH, 1.0f))
        return false;
    return true;
}

// The pyramid itself, at the inference resolution. Leaves the accumulated
// flow in *out_flow, the mask in net->mask, and the inference-resolution
// warps in net->warped0/1.
static bool run_pyramid(struct fg_net *net,
                        const struct fg_tensor_buf *img0,
                        const struct fg_tensor_buf *img1, float timestep,
                        bool final_warp, struct fg_tensor_buf **out_flow)
{
    struct fg_ops *ops = net->ops;

    if (!run_head(net, &net->f0, img0) || !run_head(net, &net->f1, img1))
        return false;

    const struct fg_tensor_buf *w0 = img0, *w1 = img1;
    net->flow_cur = 0;
    struct fg_tensor_buf *flow = &net->flow_buf[0];

    for (int i = 0; i < FG_NUM_BLOCKS; i++) {
        // Block input, built directly at the block's working resolution: each
        // part is resized straight into its channel slice, so the full-size
        // concatenation never exists. Exact, because bilinear resizing is per
        // channel and commutes with concatenation.
        int bw = (int) lrintf(net->w / net->scales[i]);
        int bh = (int) lrintf(net->h / net->scales[i]);
        bw = MPMAX(bw, 4);
        bh = MPMAX(bh, 4);
        int in_ch = i == 0 ? IN_CH_FIRST : IN_CH_REST;
        if (!fg_tensor_alloc(ops, &net->blk_in, bw, bh, in_ch))
            return false;

        int off = 0;
        if (!fg_resize_into(ops, &net->blk_in, off, w0, 0, 3, 1.0f))
            return false;
        off += 3;
        if (!fg_resize_into(ops, &net->blk_in, off, w1, 0, 3, 1.0f))
            return false;
        off += 3;
        // Block 0 sees the unwarped features; later blocks see them warped by
        // the flow so far.
        const struct fg_tensor_buf *g0 = i == 0 ? &net->f0 : &net->wf0;
        const struct fg_tensor_buf *g1 = i == 0 ? &net->f1 : &net->wf1;
        if (i > 0) {
            if (!fg_warp(ops, &net->wf0, &net->f0, flow, 0) ||
                !fg_warp(ops, &net->wf1, &net->f1, flow, 2))
                return false;
        }
        if (!fg_resize_into(ops, &net->blk_in, off, g0, 0, HEAD_CH, 1.0f))
            return false;
        off += HEAD_CH;
        if (!fg_resize_into(ops, &net->blk_in, off, g1, 0, HEAD_CH, 1.0f))
            return false;
        off += HEAD_CH;
        if (!fg_fill_channels(ops, &net->blk_in, off, 1, timestep))
            return false;
        off += 1;

        if (i > 0) {
            if (!fg_resize_into(ops, &net->blk_in, off, &net->mask, 0, 1, 1.0f))
                return false;
            off += 1;
            if (!fg_resize_into(ops, &net->blk_in, off, &net->feat, 0,
                                FEAT_CH, 1.0f))
                return false;
            off += FEAT_CH;
            // The flow is concatenated last and rescaled to this level: it is
            // in pixels, so downsampling the field also divides its magnitude.
            float inv = (float) bw / net->w;
            if (!fg_resize_into(ops, &net->blk_in, off, flow, 0, 4, inv))
                return false;
            off += 4;
        }
        if (off != in_ch)
            return false;

        if (i == 0) {
            if (!run_block(net, i, &net->blk_in, flow))
                return false;
        } else {
            // Later blocks predict a residual on top of the flow so far. The
            // sum goes into the other buffer, since fg_add cannot alias.
            if (!run_block(net, i, &net->blk_in, &net->flow_res))
                return false;
            struct fg_tensor_buf *next = &net->flow_buf[1 - net->flow_cur];
            if (!fg_add(ops, next, flow, &net->flow_res))
                return false;
            net->flow_cur = 1 - net->flow_cur;
            flow = next;
        }

        // The final pair is only needed by the buffer-backed merge. Playback
        // performs that warp directly on the endpoint textures, so avoid two
        // otherwise dead full-inference-resolution dispatches there.
        if (i + 1 < FG_NUM_BLOCKS || final_warp) {
            if (!fg_warp(ops, &net->warped0, img0, flow, 0) ||
                !fg_warp(ops, &net->warped1, img1, flow, 2))
                return false;
            w0 = &net->warped0;
            w1 = &net->warped1;
        }
    }

    *out_flow = flow;
    return true;
}

bool fg_net_infer(struct fg_net *net,
                  const struct fg_tensor_buf *img0,
                  const struct fg_tensor_buf *img1, float timestep,
                  const struct fg_tensor_buf **out_flow,
                  const struct fg_tensor_buf **out_mask)
{
    struct fg_ops *ops = net->ops;
    if (!ops->model || !ops->weights || !out_flow || !out_mask)
        return false;
    if (img0->w != net->w || img0->h != net->h || img0->c != 3 ||
        img1->w != net->w || img1->h != net->h || img1->c != 3)
        return false;

    struct fg_tensor_buf *flow = NULL;
    if (!run_pyramid(net, img0, img1, timestep, false, &flow))
        return false;
    *out_flow = flow;
    *out_mask = &net->mask;
    return true;
}

bool fg_net_run(struct fg_net *net, struct fg_tensor_buf *out,
                const struct fg_tensor_buf *img0,
                const struct fg_tensor_buf *img1, float timestep)
{
    struct fg_ops *ops = net->ops;
    if (!ops->model || !ops->weights)
        return false;
    if (img0->w != net->out_w || img0->h != net->out_h || img0->c != 3 ||
        img1->w != net->out_w || img1->h != net->out_h || img1->c != 3)
        return false;

    struct fg_tensor_buf *flow = NULL;
    if (net->div == 1) {
        if (!run_pyramid(net, img0, img1, timestep, true, &flow))
            return false;
        return fg_merge(ops, out, &net->warped0, &net->warped1, &net->mask);
    }

    // Everything above runs on the downsampled pair; only the final warp and
    // merge see full resolution. That is what makes 4K affordable: the head
    // encoder and the per-level warps are the bulk of the cost at div 1 and
    // all of it scales with the square of the divisor, while the flow field
    // is smooth enough to survive being computed coarsely.
    if (net->inference_only)
        return false;
    if (!fg_resize_into(ops, &net->small0, 0, img0, 0, 3, 1.0f) ||
        !fg_resize_into(ops, &net->small1, 0, img1, 0, 3, 1.0f))
        return false;
    if (!run_pyramid(net, &net->small0, &net->small1, timestep, true, &flow))
        return false;

    // The flow is in pixels, so rescaling the field scales its magnitude by
    // the same factor. Forgetting that makes the motion come out too small,
    // which looks like a weak model rather than a bug.
    if (!fg_resize(ops, &net->big_flow, flow, (float) net->div) ||
        !fg_resize(ops, &net->big_mask, &net->mask, 1.0f))
        return false;
    if (!fg_warp(ops, &net->big0, img0, &net->big_flow, 0) ||
        !fg_warp(ops, &net->big1, img1, &net->big_flow, 2))
        return false;
    return fg_merge(ops, out, &net->big0, &net->big1, &net->big_mask);
}

bool fg_net_benchmark(struct fg_ops *ops, int w, int h, float scale, int div,
                      int iterations)
{
    struct fg_net *net = NULL;
    struct fg_tensor_buf in0 = {0}, in1 = {0}, out = {0};
    float *stage = NULL, *sink = NULL;
    bool ok = false;

    if (w <= 0 || h <= 0 || iterations <= 0)
        return false;

    net = fg_net_create(NULL, ops, w, h, scale, div);
    if (!net)
        return false;
    int pw, ph;
    fg_net_padded_size(net, &pw, &ph);

    if (!fg_tensor_alloc(ops, &in0, pw, ph, 3) ||
        !fg_tensor_alloc(ops, &in1, pw, ph, 3) ||
        !fg_tensor_alloc(ops, &out, pw, ph, 3))
        goto done;

    // A multi-octave pattern, shifted between the two inputs. Flat or
    // single-frequency input would let the coarse pyramid levels see nothing,
    // and while that does not change the dispatch cost it does make the run
    // useless for spotting a graph that silently degenerated.
    size_t plane = (size_t) pw * ph * 3;
    stage = talloc_array(NULL, float, plane);
    for (int pass = 0; pass < 2; pass++) {
        float dx = pass * 6.0f, dy = pass * -4.0f;
        for (int y = 0; y < ph; y++) {
            for (int x = 0; x < pw; x++) {
                float fx = x + dx, fy = y + dy;
                float v = 0.5f + 0.25f * sinf(fx * 0.05f + fy * 0.03f)
                                + 0.15f * sinf(fx * 0.31f)
                                + 0.08f * sinf(fy * 1.13f);
                for (int c = 0; c < 3; c++)
                    stage[(y * (size_t) pw + x) * 3 + c] = v + 0.02f * c;
            }
        }
        pl_buf_write(ops->gpu, pass == 0 ? in0.buf : in1.buf, 0, stage,
                     plane * sizeof(float));
    }

    // One texel is enough to make the readback block on the whole pass; there
    // is no reason to move the full frame across PCIe just to wait for it.
    sink = talloc_array(NULL, float, 1);

    double best = 0, total = 0;
    for (int i = 0; i < iterations + 1; i++) {
        // Iteration 0 pays for shader compilation and is not counted.
        bool prof = i == iterations;
        if (prof)
            fg_prof_begin(ops);
        int64_t t0 = mp_time_ns();
        if (!fg_net_run(net, &out, &in0, &in1, 0.5f)) {
            MP_ERR(ops, "frame generation: benchmark forward pass failed\n");
            goto done;
        }
        if (!pl_buf_read(ops->gpu, out.buf, 0, sink, sizeof(float)))
            goto done;
        double ms = (mp_time_ns() - t0) / 1e6;
        if (i == 0)
            continue;
        total += ms;
        if (!best || ms < best)
            best = ms;
    }

    MP_INFO(ops, "frame generation: %dx%d (padded %dx%d) scale %.3g - "
            "%.2f ms best, %.2f ms mean over %d runs\n",
            w, h, pw, ph, scale, best, total / iterations, iterations);
    fg_prof_report(ops, "forward pass");
    ok = true;

done:
    talloc_free(stage);
    talloc_free(sink);
    fg_tensor_free(ops, &in0);
    fg_tensor_free(ops, &in1);
    fg_tensor_free(ops, &out);
    fg_net_destroy(&net);
    return ok;
}

bool fg_net_validate(struct fg_ops *ops, const char *path, float tol)
{
    struct fg_net *net = NULL;
    struct fg_tensor_buf in0 = {0}, in1 = {0}, out = {0};
    struct fg_fixture fixture = {0};
    float *got = NULL, *padded = NULL;
    bool ok = false;

    if (!fg_fixture_load(ops, path, &fixture))
        return false;
    uint32_t w = fixture.w, h = fixture.h, flow_div = fixture.flow_div;
    float timestep = fixture.timestep, scale = fixture.scale;
    size_t plane = fixture.plane;
    const float *f_img0 = fixture.img0;
    const float *f_img1 = fixture.img1;
    const float *f_want = fixture.expected;

    net = fg_net_create(NULL, ops, w, h, scale, flow_div);
    if (!net)
        goto done;
    int pw, ph;
    fg_net_padded_size(net, &pw, &ph);
    // The reference downsamples the real image and pads the *inference* input;
    // here the full-resolution input is padded first and then downsampled, so
    // the two only agree exactly when no padding is needed at all. Fixtures are
    // generated at sizes that divide evenly, so say so rather than reporting a
    // mismatch the implementation is not responsible for.
    if (flow_div > 1 && ((int) w != pw || (int) h != ph)) {
        MP_WARN(ops, "frame generation: fixture is %ux%u but the padded size "
                "is %dx%d; with flow_div > 1 the edge rows differ from the "
                "reference and the comparison below is not exact\n",
                w, h, pw, ph);
    }

    if (!fg_tensor_alloc(ops, &in0, pw, ph, 3) ||
        !fg_tensor_alloc(ops, &in1, pw, ph, 3) ||
        !fg_tensor_alloc(ops, &out, pw, ph, 3))
        goto done;

    // Pad by edge replication, matching the reference.
    padded = talloc_array(NULL, float, (size_t) pw * ph * 3);
    for (int pass = 0; pass < 2; pass++) {
        const float *src = pass == 0 ? f_img0 : f_img1;
        for (int y = 0; y < ph; y++) {
            int sy = MPMIN(y, (int) h - 1);
            for (int x = 0; x < pw; x++) {
                int sx = MPMIN(x, (int) w - 1);
                for (int c = 0; c < 3; c++) {
                    padded[(y * (size_t) pw + x) * 3 + c] =
                        src[(sy * (size_t) w + sx) * 3 + c];
                }
            }
        }
        pl_buf_write(ops->gpu, pass == 0 ? in0.buf : in1.buf, 0, padded,
                     (size_t) pw * ph * 3 * sizeof(float));
    }

    got = talloc_array(NULL, float, (size_t) pw * ph * 3);

    // Time it with the readback included, which blocks until the GPU is done,
    // so this is the real end-to-end cost of one synthesized frame. Run three
    // times: the first pays for shader compilation, the second is the timing,
    // and the third is profiled per dispatch. Profiling is kept out of the
    // timed pass because querying the timers submits the command list.
    double elapsed = 0;
    for (int pass = 0; pass < 3; pass++) {
        if (pass == 2)
            fg_prof_begin(ops);
        int64_t t0 = mp_time_ns();
        if (!fg_net_run(net, &out, &in0, &in1, timestep)) {
            MP_ERR(ops, "frame generation: forward pass failed\n");
            goto done;
        }
        // Blocks until the GPU has retired the whole pass, which is also what
        // makes every profiling timer readable below.
        if (!pl_buf_read(ops->gpu, out.buf, 0, got,
                         (size_t) pw * ph * 3 * sizeof(float)))
            goto done;
        if (pass == 1)
            elapsed = (mp_time_ns() - t0) / 1e6;
    }
    MP_INFO(ops, "frame generation: forward pass %dx%d took %.1f ms\n",
            pw, ph, elapsed);
    fg_prof_report(ops, "forward pass");

    double sum = 0;
    float worst = 0;
    int wx = 0, wy = 0, wc = 0;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            for (int c = 0; c < 3; c++) {
                float a = got[(y * (size_t) pw + x) * 3 + c];
                float b = f_want[(y * (size_t) w + x) * 3 + c];
                float d = fabsf(a - b);
                sum += d;
                if (d > worst) {
                    worst = d;
                    wx = x; wy = y; wc = c;
                }
            }
        }
    }
    double mean = sum / (double) plane;
    ok = worst <= tol;
    MP_INFO(ops, "frame generation: validation %s - max |diff| %.3e at "
            "(%d,%d,%d), mean %.3e, tolerance %.3e\n",
            ok ? "PASSED" : "FAILED", worst, wy, wx, wc, mean, tol);

done:
    talloc_free(got);
    talloc_free(padded);
    fg_fixture_unload(&fixture);
    fg_tensor_free(ops, &in0);
    fg_tensor_free(ops, &in1);
    fg_tensor_free(ops, &out);
    fg_net_destroy(&net);
    return ok;
}
