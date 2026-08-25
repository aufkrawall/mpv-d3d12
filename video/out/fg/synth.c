/*
 * Frame generation: texture-backed playback synthesis.
 *
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <math.h>

#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/custom.h>

#include "common/common.h"
#include "mpv_talloc.h"

#include "fixture.h"
#include "internal.h"
#include "net.h"
#include "ort_dml.h"
#include "synth.h"
#include "timing.h"

#define TEX_GROUP 8

struct fg_input_slot {
    struct fg_tensor_buf tensor;
    bool valid;
    uint64_t signature;
    uint64_t token;
    pl_fmt format;
    pl_rect2df rect;
    struct pl_color_space color;
    struct pl_color_repr repr;
    int comps;
};

struct fg_synth {
    struct fg_ops *ops;
    struct fg_net *net;
    struct fg_ort *ort;
    struct fg_input_slot input[2];
    struct fg_tensor_buf ort_timestep;
    struct fg_tensor_buf ort_grid;
    struct fg_tensor_buf ort_output;
    uint64_t next_input_token;
    pl_tex flow_tex;
    pl_tex mask_tex;
    int src_w, src_h;
    int inf_w, inf_h;
    int padded_w, padded_h;
    int div;
    float scale;
    bool failed;
};

static void release_resources(struct fg_synth *s)
{
    if (!s)
        return;
    // ORT may still have external queue work referring to the tensors. Its
    // teardown drains that exact queue before the caller-owned buffers go.
    fg_ort_destroy(&s->ort);
    pl_tex_destroy(s->ops->gpu, &s->flow_tex);
    pl_tex_destroy(s->ops->gpu, &s->mask_tex);
    fg_tensor_free(s->ops, &s->input[0].tensor);
    fg_tensor_free(s->ops, &s->input[1].tensor);
    fg_tensor_free(s->ops, &s->ort_timestep);
    fg_tensor_free(s->ops, &s->ort_grid);
    fg_tensor_free(s->ops, &s->ort_output);
    fg_net_destroy(&s->net);
}

void fg_synth_invalidate(struct fg_synth *s)
{
    if (!s)
        return;
    s->input[0].valid = false;
    s->input[1].valid = false;
    s->next_input_token = 1;
    if (s->net)
        fg_net_invalidate(s->net);
}

void fg_synth_destroy(struct fg_synth **p_state)
{
    struct fg_synth *s = *p_state;
    if (!s)
        return;
    release_resources(s);
    talloc_free(s);
    *p_state = NULL;
}

static bool fill_ort_grid(struct fg_synth *s);

static bool configure(struct fg_synth **p_state, void *ta_parent,
                      struct fg_ops *ops, int w, int h, float scale, int div)
{
    struct fg_synth *s = *p_state;
    if (s && s->ops == ops && s->src_w == w && s->src_h == h &&
        s->scale == scale && s->div == div)
        return !s->failed;

    fg_synth_destroy(p_state);
    fg_timing_reset(ops);
    s = talloc_zero(ta_parent, struct fg_synth);
    *p_state = s;
    s->ops = ops;
    s->src_w = w;
    s->src_h = h;
    s->scale = scale;
    s->div = div;
    s->next_input_token = 1;

    if (ops->backend == FG_BACKEND_ORT_DML) {
        // The optimized ONNX exports are fixed at the native, 64-padded RIFE
        // shape. Precision/resolution shortcuts are deliberately rejected.
        if (scale != 1.0f || div != 1) {
            MP_ERR(ops, "frame generation ORT: only native FP32 scale=1 and "
                        "flow-div=1 are supported\n");
            goto fail;
        }
        s->inf_w = s->padded_w = MP_ALIGN_UP(w, 64);
        s->inf_h = s->padded_h = MP_ALIGN_UP(h, 64);
        if (!fg_tensor_alloc(ops, &s->input[0].tensor,
                             s->inf_w, s->inf_h, 3) ||
            !fg_tensor_alloc(ops, &s->input[1].tensor,
                             s->inf_w, s->inf_h, 3) ||
            !fg_tensor_alloc(ops, &s->ort_timestep,
                             s->inf_w, s->inf_h, 1) ||
            !fg_tensor_alloc(ops, &s->ort_grid,
                             s->inf_w, s->inf_h, 2) ||
            !fg_tensor_alloc(ops, &s->ort_output,
                             s->inf_w, s->inf_h, 3) ||
            !fill_ort_grid(s))
            goto fail;
        s->ort = fg_ort_create(ops, ops->ort_runtime_dir, ops->model_path,
                               s->inf_w, s->inf_h,
                               &s->input[0].tensor, &s->input[1].tensor,
                               &s->ort_timestep,
                               &s->ort_grid, &s->ort_output);
        if (!s->ort)
            goto fail;
        MP_VERBOSE(ops, "frame generation: ORT texture runtime %dx%d, "
                        "fixed inference %dx%d\n",
                   w, h, s->inf_w, s->inf_h);
        return true;
    }

    s->net = fg_net_create_inference(s, ops, w, h, scale, div);
    if (!s->net)
        goto fail;
    fg_net_inference_size(s->net, &s->inf_w, &s->inf_h);
    fg_net_padded_size(s->net, &s->padded_w, &s->padded_h);

    if (!fg_tensor_alloc(ops, &s->input[0].tensor,
                         s->inf_w, s->inf_h, 3) ||
        !fg_tensor_alloc(ops, &s->input[1].tensor,
                         s->inf_w, s->inf_h, 3))
        goto fail;

    int caps = PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE |
               PL_FMT_CAP_LINEAR;
    pl_fmt flow_fmt = pl_find_fmt(ops->gpu, PL_FMT_FLOAT, 4, 32, 32, caps);
    pl_fmt mask_fmt = pl_find_fmt(ops->gpu, PL_FMT_FLOAT, 1, 32, 32, caps);
    if (!flow_fmt || !mask_fmt) {
        MP_ERR(ops, "frame generation: filterable fp32 flow textures are "
                    "not supported on this GPU\n");
        goto fail;
    }

    s->flow_tex = pl_tex_create(ops->gpu, pl_tex_params(
        .w = s->inf_w,
        .h = s->inf_h,
        .format = flow_fmt,
        .sampleable = true,
        .renderable = true,
    ));
    s->mask_tex = pl_tex_create(ops->gpu, pl_tex_params(
        .w = s->inf_w,
        .h = s->inf_h,
        .format = mask_fmt,
        .sampleable = true,
        .renderable = true,
    ));
    if (!s->flow_tex || !s->mask_tex)
        goto fail;

    MP_VERBOSE(ops, "frame generation: texture runtime %dx%d, inference "
                    "%dx%d, padded output %dx%d (scale %.3g, div %d)\n",
               w, h, s->inf_w, s->inf_h, s->padded_w, s->padded_h,
               scale, div);
    return true;

fail:
    MP_ERR(ops, "frame generation: failed creating the texture runtime; "
                "presenting real frames\n");
    release_resources(s);
    s->failed = true;
    return false;
}

// PRE composites are already RGB, but running the representation decoder is
// intentional: it is a no-op for that invariant, makes bit normalization
// explicit, and converts premultiplied alpha back to the independent RGB that
// RIFE expects. Sampling directly at the inference grid folds padding and the
// div downsample into one hardware-filtered pass.
static bool texture_to_tensor(struct fg_synth *s, struct fg_tensor_buf *dst,
                              const struct pl_synth_frame *frame)
{
    struct fg_ops *ops = s->ops;
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc src_desc = {
        .desc = { .name = "fg_src", .type = PL_DESC_SAMPLED_TEX },
        .binding = {
            .object = frame->tex,
            .address_mode = PL_TEX_ADDRESS_CLAMP,
            .sample_mode = PL_TEX_SAMPLE_LINEAR,
        },
    };
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_sw"), .data = &s->src_w },
        { .var = pl_var_int("fg_sh"), .data = &s->src_h },
        { .var = pl_var_int("fg_iw"), .data = &s->inf_w },
        { .var = pl_var_int("fg_ih"), .data = &s->inf_h },
        { .var = pl_var_int("fg_div"), .data = &s->div },
    };
    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "frame generation texture input",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_COLOR,
        .compute = true,
        .compute_group_size = { TEX_GROUP, TEX_GROUP },
        .output_w = s->inf_w,
        .output_h = s->inf_h,
        .body =
            "ivec2 fg_pos = ivec2(gl_GlobalInvocationID.xy);              \n"
            "if (fg_pos.x < fg_iw && fg_pos.y < fg_ih) {                  \n"
            "    vec2 fg_uv = (vec2(fg_pos) + vec2(0.5)) * float(fg_div) \n"
            "                 / vec2(fg_sw, fg_sh);                       \n"
            "    color = textureLod(fg_src, fg_uv, 0.0);                 \n"
            "}                                                            \n",
        .descriptors = &src_desc,
        .num_descriptors = 1,
        .variables = vars,
        .num_variables = MP_ARRAY_SIZE(vars),
    });

    struct pl_color_repr repr = frame->repr;
    if (ok)
        pl_shader_decode_color_ex(sh, pl_color_decode_args( .repr = &repr ));

    struct pl_shader_desc dst_desc = fg_desc_store("fg_dst", dst);
    const char *store_body = ops->backend == FG_BACKEND_ORT_DML
        ? "ivec2 fg_pos = ivec2(gl_GlobalInvocationID.xy);          \n"
          "if (fg_pos.x < fg_iw && fg_pos.y < fg_ih) {              \n"
          "    vec3 fg_rgb = clamp(color.rgb, vec3(0.0), vec3(1.0));\n"
          "    int fg_p = fg_pos.y * fg_iw + fg_pos.x;              \n"
          "    int fg_plane = fg_iw * fg_ih;                        \n"
          "    imageStore(fg_dst, fg_p,              vec4(fg_rgb.r));\n"
          "    imageStore(fg_dst, fg_plane + fg_p,   vec4(fg_rgb.g));\n"
          "    imageStore(fg_dst, 2 * fg_plane + fg_p, vec4(fg_rgb.b));\n"
          "}                                                        \n"
        : "ivec2 fg_pos = ivec2(gl_GlobalInvocationID.xy);          \n"
          "if (fg_pos.x < fg_iw && fg_pos.y < fg_ih) {              \n"
          "    vec3 fg_rgb = clamp(color.rgb, vec3(0.0), vec3(1.0));\n"
          "    int fg_base = (fg_pos.y * fg_iw + fg_pos.x) * 3;     \n"
          "    imageStore(fg_dst, fg_base + 0, vec4(fg_rgb.r));     \n"
          "    imageStore(fg_dst, fg_base + 1, vec4(fg_rgb.g));     \n"
          "    imageStore(fg_dst, fg_base + 2, vec4(fg_rgb.b));     \n"
          "}                                                        \n";
    if (ok) {
        ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
            .description = "frame generation tensor input",
            .input = PL_SHADER_SIG_COLOR,
            .output = PL_SHADER_SIG_NONE,
            .output_w = s->inf_w,
            .output_h = s->inf_h,
            .body = store_body,
            .descriptors = &dst_desc,
            .num_descriptors = 1,
        });
    }

    if (!ok) {
        pl_dispatch_abort(ops->dp, &sh);
        return false;
    }
    return pl_dispatch_compute(ops->dp, pl_dispatch_compute_params(
        .shader = &sh,
        .dispatch_size = {
            (s->inf_w + TEX_GROUP - 1) / TEX_GROUP,
            (s->inf_h + TEX_GROUP - 1) / TEX_GROUP,
            1,
        },
        .timer = ops->backend == FG_BACKEND_ORT_DML
               ? NULL : fg_timing_timer(ops),
    ));
}

static bool fill_ort_grid(struct fg_synth *s)
{
    struct fg_ops *ops = s->ops;
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc desc = fg_desc_store("fg_grid", &s->ort_grid);
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_w"), .data = &s->inf_w },
        { .var = pl_var_int("fg_h"), .data = &s->inf_h },
    };
    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "frame generation ORT base grid",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_NONE,
        .compute = true,
        .compute_group_size = { TEX_GROUP, TEX_GROUP },
        .body =
            "ivec2 p = ivec2(gl_GlobalInvocationID.xy);               \n"
            "if (p.x < fg_w && p.y < fg_h) {                          \n"
            "    float gx = fg_w > 1 ? -1.0 + 2.0 * p.x / (fg_w - 1)\n"
            "                         : 0.0;                           \n"
            "    float gy = fg_h > 1 ? -1.0 + 2.0 * p.y / (fg_h - 1)\n"
            "                         : 0.0;                           \n"
            "    int i = (p.y * fg_w + p.x) * 2;                      \n"
            "    imageStore(fg_grid, i + 0, vec4(gx));                \n"
            "    imageStore(fg_grid, i + 1, vec4(gy));                \n"
            "}                                                        \n",
        .descriptors = &desc,
        .num_descriptors = 1,
        .variables = vars,
        .num_variables = MP_ARRAY_SIZE(vars),
    });
    if (!ok) {
        pl_dispatch_abort(ops->dp, &sh);
        return false;
    }
    return pl_dispatch_compute(ops->dp, pl_dispatch_compute_params(
        .shader = &sh,
        .dispatch_size = {
            (s->inf_w + TEX_GROUP - 1) / TEX_GROUP,
            (s->inf_h + TEX_GROUP - 1) / TEX_GROUP,
            1,
        },
    ));
}

static bool rect_equal(pl_rect2df a, pl_rect2df b)
{
    return a.x0 == b.x0 && a.y0 == b.y0 &&
           a.x1 == b.x1 && a.y1 == b.y1;
}

static bool input_slot_matches(const struct fg_input_slot *slot,
                               const struct pl_synth_frame *frame)
{
    return slot->valid && slot->signature == frame->signature &&
           slot->format == frame->tex->params.format &&
           slot->comps == frame->comps && rect_equal(slot->rect, frame->rect) &&
           pl_color_space_equal(&slot->color, &frame->color) &&
           pl_color_repr_equal(&slot->repr, &frame->repr);
}

static int find_input_slot(const struct fg_synth *s,
                           const struct pl_synth_frame *frame)
{
    for (int i = 0; i < 2; i++) {
        if (input_slot_matches(&s->input[i], frame))
            return i;
    }
    return -1;
}

static bool prepare_inputs(struct fg_synth *s,
                           const struct pl_synth_params *params,
                           const struct fg_tensor_buf **out0,
                           const struct fg_tensor_buf **out1,
                           uint64_t *token0, uint64_t *token1)
{
    const struct pl_synth_frame *frames[2] = {
        &params->prev, &params->next,
    };
    const struct fg_tensor_buf **outputs[2] = {out0, out1};
    uint64_t *tokens[2] = {token0, token1};
    int selected[2] = {
        find_input_slot(s, frames[0]),
        find_input_slot(s, frames[1]),
    };
    bool pinned[2] = {false, false};
    int hits = 0, misses = 0;
    for (int i = 0; i < 2; i++) {
        if (selected[i] >= 0) {
            pinned[selected[i]] = true;
            hits++;
        }
    }

    // Equal signatures do not distinguish the two endpoint contents. This is
    // permitted by synthetic callers (notably the validation fixture, where
    // both are zero), so bypass reuse for that pair instead of guessing from a
    // renderer-owned texture pointer which cannot be retained past the call.
    bool ambiguous_pair = frames[0]->signature == frames[1]->signature;
    if (ambiguous_pair) {
        fg_synth_invalidate(s);
        selected[0] = selected[1] = -1;
        pinned[0] = pinned[1] = false;
        hits = 0;
    }

    // Reserve two fresh non-zero tokens before touching either endpoint. This
    // also makes the (purely theoretical) uint64 wrap invalidate atomically.
    if (s->next_input_token == 0 ||
        s->next_input_token > UINT64_MAX - 2)
    {
        fg_synth_invalidate(s);
        selected[0] = selected[1] = -1;
        pinned[0] = pinned[1] = false;
        hits = 0;
    }

    for (int endpoint = 0; endpoint < 2; endpoint++) {
        int slot = selected[endpoint];
        // Duplicate endpoints can share one converted tensor. Re-check after
        // the first miss has been populated.
        if (slot < 0 && !ambiguous_pair)
            slot = find_input_slot(s, frames[endpoint]);
        if (slot < 0) {
            for (int i = 0; i < 2; i++) {
                if (!pinned[i]) {
                    slot = i;
                    break;
                }
            }
            if (slot < 0)
                return false;

            struct fg_input_slot *dst = &s->input[slot];
            dst->valid = false;
            if (!texture_to_tensor(s, &dst->tensor, frames[endpoint]))
                return false;
            dst->signature = frames[endpoint]->signature;
            dst->token = s->next_input_token++;
            dst->format = frames[endpoint]->tex->params.format;
            dst->rect = frames[endpoint]->rect;
            dst->color = frames[endpoint]->color;
            dst->repr = frames[endpoint]->repr;
            dst->comps = frames[endpoint]->comps;
            dst->valid = true;
            misses++;
        }
        pinned[slot] = true;
        *outputs[endpoint] = &s->input[slot].tensor;
        *tokens[endpoint] = s->input[slot].token;
    }

    MP_TRACE(s->ops, "frame generation: input cache %d hit(s), %d miss(es)\n",
             hits, misses);
    return true;
}

static bool tensor_to_texture(struct fg_synth *s,
                              const struct fg_tensor_buf *src, pl_tex target)
{
    struct fg_ops *ops = s->ops;
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc desc = fg_desc_load("fg_src", src->buf);
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_w"), .data = &src->w },
        { .var = pl_var_int("fg_c"), .data = &src->c },
    };
    const char *body = src->c == 4
        ? "int fg_i = (int(gl_FragCoord.y) * fg_w + "
          "            int(gl_FragCoord.x)) * fg_c;                 \n"
          "color = vec4(imageLoad(fg_src, fg_i + 0).r,              \n"
          "             imageLoad(fg_src, fg_i + 1).r,              \n"
          "             imageLoad(fg_src, fg_i + 2).r,              \n"
          "             imageLoad(fg_src, fg_i + 3).r);             \n"
        : "int fg_i = (int(gl_FragCoord.y) * fg_w + "
          "            int(gl_FragCoord.x)) * fg_c;                 \n"
          "color = vec4(imageLoad(fg_src, fg_i).r);                 \n";

    bool ok = (src->c == 1 || src->c == 4) &&
              pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "frame generation tensor texture",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_COLOR,
        .output_w = src->w,
        .output_h = src->h,
        .body = body,
        .descriptors = &desc,
        .num_descriptors = 1,
        .variables = vars,
        .num_variables = MP_ARRAY_SIZE(vars),
    });
    if (!ok) {
        pl_dispatch_abort(ops->dp, &sh);
        return false;
    }
    return pl_dispatch_finish(ops->dp, pl_dispatch_params(
        .shader = &sh,
        .target = target,
        .timer = fg_timing_timer(ops),
    ));
}

static bool ort_output_to_texture(struct fg_synth *s,
                                  const struct pl_synth_params *params)
{
    struct fg_ops *ops = s->ops;
    struct fg_tensor_buf *src = &s->ort_output;
    pl_shader sh = pl_dispatch_begin(ops->dp);
    struct pl_shader_desc desc = fg_desc_load("fg_src", src->buf);
    struct pl_shader_var vars[] = {
        { .var = pl_var_int("fg_w"), .data = &src->w },
        { .var = pl_var_int("fg_plane"),
          .data = &(int) { src->w * src->h } },
    };
    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "frame generation ORT tensor output",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_COLOR,
        .output_w = s->src_w,
        .output_h = s->src_h,
        .body =
            "ivec2 p = ivec2(gl_FragCoord.xy);                         \n"
            "int i = p.y * fg_w + p.x;                                \n"
            "color = vec4(imageLoad(fg_src, i).r,                     \n"
            "             imageLoad(fg_src, fg_plane + i).r,          \n"
            "             imageLoad(fg_src, 2 * fg_plane + i).r, 1.0);\n",
        .descriptors = &desc,
        .num_descriptors = 1,
        .variables = vars,
        .num_variables = MP_ARRAY_SIZE(vars),
    });
    if (ok)
        pl_shader_encode_color(sh, &params->prev.repr);
    if (!ok) {
        pl_dispatch_abort(ops->dp, &sh);
        return false;
    }
    return pl_dispatch_finish(ops->dp, pl_dispatch_params(
        .shader = &sh,
        .target = params->out,
    ));
}

static bool render_tail(struct fg_synth *s,
                        const struct pl_synth_params *params)
{
    struct fg_ops *ops = s->ops;
    int has_alpha = params->prev.comps == 4;
    int premul = params->prev.repr.alpha == PL_ALPHA_PREMULTIPLIED;
    float src_size[2] = { s->src_w, s->src_h };
    float padded_size[2] = { s->padded_w, s->padded_h };
    struct pl_shader_var vars[] = {
        { .var = pl_var_vec2("fg_src_size"), .data = src_size },
        { .var = pl_var_vec2("fg_padded_size"), .data = padded_size },
        { .var = pl_var_int("fg_div"), .data = &s->div },
        { .var = pl_var_int("fg_has_alpha"), .data = &has_alpha },
        { .var = pl_var_int("fg_premul"), .data = &premul },
    };
    struct pl_shader_desc descs[] = {
        {
            .desc = { .name = "fg_flow", .type = PL_DESC_SAMPLED_TEX },
            .binding = { .object = s->flow_tex,
                         .address_mode = PL_TEX_ADDRESS_CLAMP,
                         .sample_mode = PL_TEX_SAMPLE_LINEAR },
        }, {
            .desc = { .name = "fg_mask", .type = PL_DESC_SAMPLED_TEX },
            .binding = { .object = s->mask_tex,
                         .address_mode = PL_TEX_ADDRESS_CLAMP,
                         .sample_mode = PL_TEX_SAMPLE_LINEAR },
        }, {
            .desc = { .name = "fg_prev", .type = PL_DESC_SAMPLED_TEX },
            .binding = { .object = params->prev.tex,
                         .address_mode = PL_TEX_ADDRESS_CLAMP,
                         .sample_mode = PL_TEX_SAMPLE_LINEAR },
        }, {
            .desc = { .name = "fg_next", .type = PL_DESC_SAMPLED_TEX },
            .binding = { .object = params->next.tex,
                         .address_mode = PL_TEX_ADDRESS_CLAMP,
                         .sample_mode = PL_TEX_SAMPLE_LINEAR },
        },
    };

    pl_shader sh = pl_dispatch_begin(ops->dp);
    bool ok = pl_shader_custom(sh, &(struct pl_custom_shader) {
        .description = "frame generation texture warp and merge",
        .input = PL_SHADER_SIG_NONE,
        .output = PL_SHADER_SIG_COLOR,
        .output_w = s->src_w,
        .output_h = s->src_h,
        .body =
            "vec2 fg_pos = floor(gl_FragCoord.xy);                         \n"
            "vec2 fg_fuv = (fg_pos + vec2(0.5)) / fg_padded_size;         \n"
            "vec4 fg_f = textureLod(fg_flow, fg_fuv, 0.0) * float(fg_div);\n"
            "float fg_m = 1.0 / (1.0 + exp(-textureLod(                   \n"
            "                              fg_mask, fg_fuv, 0.0).r));     \n"
            "vec2 fg_uv0 = (fg_pos + fg_f.xy + vec2(0.5)) / fg_src_size; \n"
            "vec2 fg_uv1 = (fg_pos + fg_f.zw + vec2(0.5)) / fg_src_size; \n"
            "vec4 fg_a = textureLod(fg_prev, fg_uv0, 0.0);                \n"
            "vec4 fg_b = textureLod(fg_next, fg_uv1, 0.0);                \n"
            "if (fg_has_alpha == 0) {                                     \n"
            "    fg_a.a = 1.0; fg_b.a = 1.0;                              \n"
            "} else if (fg_premul != 0) {                                 \n"
            "    fg_a.rgb = fg_a.a > 1e-6 ? fg_a.rgb / fg_a.a : vec3(0);\n"
            "    fg_b.rgb = fg_b.a > 1e-6 ? fg_b.rgb / fg_b.a : vec3(0);\n"
            "}                                                            \n"
            "color = mix(fg_b, fg_a, fg_m);                               \n",
        .descriptors = descs,
        .num_descriptors = MP_ARRAY_SIZE(descs),
        .variables = vars,
        .num_variables = MP_ARRAY_SIZE(vars),
    });
    if (ok)
        pl_shader_encode_color(sh, &params->prev.repr);
    if (!ok) {
        pl_dispatch_abort(ops->dp, &sh);
        return false;
    }
    return pl_dispatch_finish(ops->dp, pl_dispatch_params(
        .shader = &sh,
        .target = params->out,
        .timer = fg_timing_timer(ops),
    ));
}

bool fg_synth_run(struct fg_synth **p_state, void *ta_parent,
                  struct fg_ops *ops, const struct pl_synth_params *params,
                  float scale, int div,
                  uint64_t *gpu_ns, unsigned *gpu_samples)
{
    if (gpu_ns)
        *gpu_ns = 0;
    if (gpu_samples)
        *gpu_samples = 0;
    bool model_ok = ops && (ops->model ||
                    (ops->backend == FG_BACKEND_ORT_DML &&
                     ops->model_path && ops->model_path[0]));
    if (!model_ok || !params || !params->prev.tex ||
        !params->next.tex || !params->out || !(scale > 0) || div < 1)
        return false;

    int w = params->out->params.w, h = params->out->params.h;
    if (params->prev.tex->params.w != w || params->prev.tex->params.h != h ||
        params->next.tex->params.w != w || params->next.tex->params.h != h)
        return false;

    // pass_read_image() establishes this invariant before PRE is cached. The
    // texture tail samples the endpoints twice, so declining an unexpected
    // representation is safer than trying to duplicate libplacebo's special
    // DOVI/ICtCp decoding manually and risking a plausible wrong picture.
    struct pl_color_repr repr = params->prev.repr;
    float norm = pl_color_repr_normalize(&repr);
    enum pl_color_system sys = repr.sys ? repr.sys : PL_COLOR_SYSTEM_RGB;
    enum pl_color_levels levels = repr.levels ? repr.levels : PL_COLOR_LEVELS_FULL;
    if (sys != PL_COLOR_SYSTEM_RGB || levels != PL_COLOR_LEVELS_FULL ||
        fabsf(norm - 1.0f) > 1e-6f)
    {
        MP_ERR(ops, "frame generation: PRE composite is not normalized RGB; "
                    "presenting a real frame\n");
        return false;
    }

    if (!configure(p_state, ta_parent, ops, w, h, scale, div))
        return false;
    struct fg_synth *s = *p_state;
    if (s->failed)
        return false;

    const struct fg_tensor_buf *input0 = NULL, *input1 = NULL;
    uint64_t token0 = 0, token1 = 0;
    if (ops->backend == FG_BACKEND_ORT_DML) {
        uint64_t ort_ns = 0;
        unsigned ort_samples = 0;
        bool ok = prepare_inputs(s, params, &input0, &input1,
                                 &token0, &token1) &&
                  fg_fill_channels(ops, &s->ort_timestep, 0, 1,
                                   params->phase) &&
                  fg_ort_run(s->ort, input0, input1,
                             &ort_ns, &ort_samples) &&
                  ort_output_to_texture(s, params);
        if (!ok) {
            s->failed = true;
            MP_ERR(ops, "frame generation: ORT RIFE dispatch failed; "
                        "presenting real frames until reconfiguration\n");
        } else {
            if (gpu_ns)
                *gpu_ns = ort_ns;
            if (gpu_samples)
                *gpu_samples = ort_samples;
        }
        return ok;
    }

    fg_timing_begin(ops);
    const struct fg_tensor_buf *flow = NULL, *mask = NULL;
    bool ok = prepare_inputs(s, params, &input0, &input1, &token0, &token1) &&
              fg_net_infer_cached(s->net, input0, token0, input1, token1,
                                  params->phase, &flow, &mask) &&
              tensor_to_texture(s, flow, s->flow_tex) &&
              tensor_to_texture(s, mask, s->mask_tex) &&
              render_tail(s, params);
    if (!ok) {
        fg_timing_abort(ops);
        s->failed = true;
        MP_ERR(ops, "frame generation: RIFE dispatch failed; presenting real "
                    "frames until the next reconfiguration\n");
    } else {
        fg_timing_end(ops, gpu_ns, gpu_samples);
    }
    return ok;
}

bool fg_synth_validate(struct fg_ops *ops, const char *path, float tol)
{
    struct fg_fixture f = {0};
    struct fg_synth *state = NULL;
    pl_tex endpoint[2] = {0};
    pl_tex target = NULL;
    float *rgba[2] = {0};
    float *got = NULL;
    bool ok = false;

    if (!fg_fixture_load(ops, path, &f))
        return false;
    size_t pixels = (size_t) f.w * f.h;
    for (int k = 0; k < 2; k++) {
        rgba[k] = talloc_array(NULL, float, pixels * 4);
        const float *src = k ? f.img1 : f.img0;
        for (size_t i = 0; i < pixels; i++) {
            rgba[k][4 * i + 0] = src[3 * i + 0];
            rgba[k][4 * i + 1] = src[3 * i + 1];
            rgba[k][4 * i + 2] = src[3 * i + 2];
            rgba[k][4 * i + 3] = 1.0f;
        }
    }

    int caps = PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE |
               PL_FMT_CAP_LINEAR;
    pl_fmt fmt = pl_find_fmt(ops->gpu, PL_FMT_FLOAT, 4, 32, 32, caps);
    if (!fmt) {
        MP_ERR(ops, "frame generation: texture validation needs filterable "
                    "renderable rgba32f\n");
        goto done;
    }
    for (int k = 0; k < 2; k++) {
        endpoint[k] = pl_tex_create(ops->gpu, pl_tex_params(
            .w = f.w,
            .h = f.h,
            .format = fmt,
            .sampleable = true,
            .initial_data = rgba[k],
        ));
        if (!endpoint[k])
            goto done;
    }
    target = pl_tex_create(ops->gpu, pl_tex_params(
        .w = f.w,
        .h = f.h,
        .format = fmt,
        .sampleable = true,
        .renderable = true,
        .host_readable = true,
    ));
    if (!target)
        goto done;

    struct pl_color_repr repr = {
        .sys = PL_COLOR_SYSTEM_RGB,
        .levels = PL_COLOR_LEVELS_FULL,
        .alpha = PL_ALPHA_NONE,
    };
    struct pl_synth_params params = {
        .prev = {
            .tex = endpoint[0],
            .rect = { .x1 = f.w, .y1 = f.h },
            .repr = repr,
            .comps = 3,
        },
        .next = {
            .tex = endpoint[1],
            .rect = { .x1 = f.w, .y1 = f.h },
            .repr = repr,
            .comps = 3,
        },
        .phase = f.timestep,
        .out = target,
    };
    if (!fg_synth_run(&state, NULL, ops, &params, f.scale, f.flow_div,
                      NULL, NULL)) {
        MP_ERR(ops, "frame generation: texture validation dispatch failed\n");
        goto done;
    }

    got = talloc_array(NULL, float, pixels * 4);
    if (!pl_tex_download(ops->gpu, pl_tex_transfer_params(
            .tex = target,
            .ptr = got,
        )))
        goto done;

    double sum = 0.0;
    float worst = 0.0f;
    int wx = 0, wy = 0, wc = 0;
    for (uint32_t y = 0; y < f.h; y++) {
        for (uint32_t x = 0; x < f.w; x++) {
            size_t px = (size_t) y * f.w + x;
            for (int c = 0; c < 3; c++) {
                float d = fabsf(got[4 * px + c] - f.expected[3 * px + c]);
                sum += d;
                if (d > worst) {
                    worst = d;
                    wx = x; wy = y; wc = c;
                }
            }
        }
    }
    ok = worst <= tol;
    MP_INFO(ops, "frame generation: texture validation %s - max |diff| "
                 "%.3e at (%d,%d,%d), mean %.3e, tolerance %.3e\n",
            ok ? "PASSED" : "FAILED", worst, wy, wx, wc,
            sum / (double) f.plane, tol);

done:
    fg_synth_destroy(&state);
    pl_tex_destroy(ops->gpu, &endpoint[0]);
    pl_tex_destroy(ops->gpu, &endpoint[1]);
    pl_tex_destroy(ops->gpu, &target);
    talloc_free(rgba[0]);
    talloc_free(rgba[1]);
    talloc_free(got);
    fg_fixture_unload(&f);
    return ok;
}
