/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#include <libplacebo/d3d12.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/sampling.h>
#include <string.h>

#include "test_utils.h"
#include "video/out/gpu/range_conversion.h"

enum { WIDTH = 8, HEIGHT = 2 };

static const float pixels[HEIGHT][WIDTH][4] = {
    {
        {0, 0, 0, 1},
        {16.0f / 255, 16.0f / 255, 16.0f / 255, 1},
        {0.25f, 0.5f, 0.75f, 1},
        {235.0f / 255, 235.0f / 255, 235.0f / 255, 1},
        {1, 1, 1, 1},
        {0.1f, 0.25f, 0.4f, 0.5f},
        {0, 0, 0, 0},
        {-0.1f, 1.1f, 0.5f, 1},
    },
    {
        {1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 1, 1, 1},
        {0, 0, 0, 1}, {0.25f, 0.25f, 0.25f, 0.5f},
        {0, 0, 0, 0}, {0.5f, 0.5f, 0.5f, 1},
    },
};

static void download(pl_gpu gpu, pl_tex tex, float out[HEIGHT][WIDTH][4])
{
    assert_true(pl_tex_download(gpu, pl_tex_transfer_params(
        .tex = tex, .ptr = out)));
}

static void test_native_shader(pl_gpu gpu, pl_tex source, pl_tex target)
{
    pl_dispatch dp = pl_dispatch_create(gpu->log, gpu);
    for (int mode = MP_VIDEO_RANGE_NO; mode <= MP_VIDEO_RANGE_LIMITED_TO_FULL_2X; mode++) {
        pl_shader sh = pl_dispatch_begin(dp);
        assert_true(pl_shader_sample_direct(sh, pl_sample_src(.tex = source)));
        const struct pl_hook *hook = mp_video_range_conversion_hook(mode);
        if (hook) {
            struct pl_hook_res res = hook->hook(hook->priv, &(struct pl_hook_params) {
                .sh = sh, .components = 4,
            });
            assert_false(res.failed);
            assert_int_equal(res.output, PL_HOOK_SIG_NONE);
        }
        assert_true(pl_dispatch_finish(dp, pl_dispatch_params(
            .shader = &sh, .target = target)));
        float out[HEIGHT][WIDTH][4];
        download(gpu, target, out);
        for (int y = 0; y < HEIGHT; y++) {
            for (int x = 0; x < WIDTH; x++) {
                for (int c = 0; c < 4; c++) {
                    float expected = pixels[y][x][c];
                    float alpha = pixels[y][x][3];
                    if (c < 3 && mode == MP_VIDEO_RANGE_FULL_TO_LIMITED)
                        expected = expected * (219.0f / 255) + alpha * (16.0f / 255);
                    int expansions = mode == MP_VIDEO_RANGE_LIMITED_TO_FULL ? 1
                                   : mode == MP_VIDEO_RANGE_LIMITED_TO_FULL_2X ? 2 : 0;
                    for (int i = 0; c < 3 && i < expansions; i++)
                        expected = (expected - alpha * (16.0f / 255)) * (255.0f / 219);
                    assert_float_equal(out[y][x][c], expected, 1e-6);
                }
            }
        }
    }
    pl_dispatch_destroy(&dp);
}

struct source_state {
    pl_tex tex;
    int acquires, releases;
};

static bool acquire(pl_gpu gpu, struct pl_frame *frame)
{
    struct source_state *s = frame->user_data;
    assert_false(frame->planes[0].texture);
    s->acquires++;
    frame->planes[0].texture = s->tex;
    return true;
}

static void release(pl_gpu gpu, struct pl_frame *frame)
{
    struct source_state *s = frame->user_data;
    s->releases++;
    frame->planes[0].texture = NULL;
}

static void test_prepared_hooks(pl_gpu gpu, pl_tex source, pl_tex output)
{
    const char *text[] = {
        "//!HOOK MAINPRESUB\n//!BIND HOOKED\n"
        "vec4 hook() { return HOOKED_texOff(0) * (219.0 / 255.0) + (16.0 / 255.0); }\n",
        "//!HOOK MAINPRESUB\n//!BIND HOOKED\n"
        "vec4 hook() { return (HOOKED_texOff(0) - (16.0 / 255.0)) * (255.0 / 219.0); }\n",
    };
    const struct pl_hook *custom[2];
    for (int i = 0; i < 2; i++) {
        custom[i] = pl_mpv_user_shader_parse(gpu, text[i], strlen(text[i]));
        assert_true(custom[i]);
    }
    struct source_state state = {.tex = source};
    struct pl_frame image = {
        .num_planes = 1,
        .planes = {{.components = 4, .component_mapping = {0, 1, 2, 3}}},
        .crop = {.x1 = WIDTH, .y1 = HEIGHT},
        .repr = {
            .sys = PL_COLOR_SYSTEM_RGB, .levels = PL_COLOR_LEVELS_FULL,
            .alpha = PL_ALPHA_PREMULTIPLIED,
        },
        .color = pl_color_space_srgb,
        .acquire = acquire, .release = release, .user_data = &state,
    };
    struct pl_frame target = image;
    target.planes[0].texture = output;
    target.acquire = NULL;
    target.release = NULL;
    target.user_data = NULL;
    const uint64_t signature = 123;
    const double timestamp = 0;
    struct pl_frame_mix mix = {
        .num_frames = 1,
        .frames = &(const struct pl_frame *) {&image},
        .signatures = &signature, .timestamps = &timestamp,
        .vsync_duration = 1.0f / 60,
    };
    pl_renderer rr = pl_renderer_create(gpu->log, gpu);
    // Reuse the same source signature across live native/custom/off toggles.
    // Two uses of the same hook match the original double-expansion binding.
    const struct pl_hook *modes[][2] = {
        {NULL}, {custom[0]}, {custom[1]}, {custom[1], custom[1]},
        {mp_video_range_conversion_hook(MP_VIDEO_RANGE_FULL_TO_LIMITED)},
        {mp_video_range_conversion_hook(MP_VIDEO_RANGE_LIMITED_TO_FULL)},
        {mp_video_range_conversion_hook(MP_VIDEO_RANGE_LIMITED_TO_FULL_2X)},
        {mp_video_range_conversion_hook(MP_VIDEO_RANGE_FULL_TO_LIMITED), custom[1]},
        {NULL},
    };
    float previous[HEIGHT][WIDTH][4] = {0};
    for (int m = 0; m < MP_ARRAY_SIZE(modes); m++) {
        fprintf(stderr, "Prepared range hook case %d\n", m);
        struct pl_render_params params = pl_render_default_params;
        params.frame_mixer = &pl_filter_oversample;
        params.hooks = modes[m];
        params.num_hooks = !!modes[m][0] + !!modes[m][1];
        float expected[HEIGHT][WIDTH][4], actual[HEIGHT][WIDTH][4];
        assert_true(pl_render_image(rr, &image, &target, &params));
        download(gpu, output, expected);
        if (m > 0 && m < 4)
            assert_true(fabsf(expected[0][2][0] - previous[0][2][0]) > 0.005f);
        memcpy(previous, expected, sizeof(previous));
        int acquired = state.acquires;
        assert_true(pl_render_image_prepare(rr, &mix, &target, &params, PL_PREPARE_PRE));
        assert_int_equal(state.acquires, acquired + 1);
        assert_int_equal(state.releases, state.acquires);
        assert_true(pl_render_image_prepare(rr, &mix, &target, &params, PL_PREPARE_POST));
        assert_int_equal(state.acquires, acquired + 1);
        assert_true(pl_render_image_mix(rr, &mix, &target, &params));
        download(gpu, output, actual);
        for (int y = 0; y < HEIGHT; y++) {
            for (int x = 0; x < WIDTH; x++) {
                for (int c = 0; c < 4; c++)
                    assert_float_equal(actual[y][x][c], expected[y][x][c], 0.002);
            }
        }
        assert_int_equal(pl_renderer_get_errors(rr).errors, PL_RENDER_ERR_NONE);
    }
    pl_renderer_destroy(&rr);
    for (int i = 0; i < 2; i++)
        pl_mpv_user_shader_destroy(&custom[i]);
}

int main(void)
{
    pl_log log = pl_log_create(PL_API_VER, pl_log_params(
        .log_cb = pl_log_simple, .log_level = PL_LOG_WARN));
    // Offscreen WARP only: no mpv process, window, swapchain, or playback.
    pl_d3d12 d3d12 = pl_d3d12_create(log, pl_d3d12_params(.force_software = true));
    assert_true(d3d12);
    pl_gpu gpu = d3d12->gpu;
    pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
        PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
    assert_true(fmt);
    pl_tex source = pl_tex_create(gpu, pl_tex_params(
        .w = WIDTH, .h = HEIGHT, .format = fmt, .sampleable = true,
        .initial_data = pixels));
    pl_tex target = pl_tex_create(gpu, pl_tex_params(
        .w = WIDTH, .h = HEIGHT, .format = fmt,
        .renderable = true, .host_readable = true));
    assert_true(source && target);
    test_native_shader(gpu, source, target);
    test_prepared_hooks(gpu, source, target);
    pl_tex_destroy(gpu, &target);
    pl_tex_destroy(gpu, &source);
    pl_d3d12_destroy(&d3d12);
    pl_log_destroy(&log);
    return 0;
}
