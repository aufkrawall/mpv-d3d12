/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#include <libplacebo/d3d12.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/sampling.h>
#include <string.h>

#include "test_utils.h"

enum { SCALER_INPUT = 128, SCALER_OUTPUT = 25, SCALER_BORDER = 5 };

static void test_polar(pl_gpu gpu)
{
    pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
        PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
    assert_true(fmt);
    float input[SCALER_INPUT][SCALER_INPUT], output[SCALER_OUTPUT][SCALER_OUTPUT], reference[SCALER_OUTPUT][SCALER_OUTPUT];
    pl_tex source = pl_tex_create(gpu, pl_tex_params(
        .w = SCALER_INPUT, .h = SCALER_INPUT, .format = fmt,
        .sampleable = true, .host_writable = true));
    pl_tex target = pl_tex_create(gpu, pl_tex_params(
        .w = SCALER_OUTPUT, .h = SCALER_OUTPUT, .format = fmt, .renderable = true,
        .storable = fmt->caps & PL_FMT_CAP_STORABLE, .host_readable = true));
    assert_true(source && target);
    pl_dispatch dp = pl_dispatch_create(gpu->log, gpu);
    pl_shader_obj lut = NULL;
    const struct { float offset, amplitude; } patterns[] = {
        {0.5f, 0.5f}, {5, 3}, {8, 8}, {0, 1}, {16, 0}, {0, 0},
    };
    for (int p = 0; p < MP_ARRAY_SIZE(patterns); p++) {
        for (int y = 0; y < SCALER_INPUT; y++) {
            for (int x = 0; x < SCALER_INPUT; x++) {
                input[y][x] = patterns[p].offset + patterns[p].amplitude *
                    cosf(2 * M_PI * 0.24f * (x + y));
            }
        }
        assert_true(pl_tex_upload(gpu, pl_tex_transfer_params(
            .tex = source, .ptr = input)));
        for (int compute = 0; compute < 2; compute++) {
            for (int ar = 0; ar < 2; ar++) {
                struct pl_filter_config filter = pl_filter_ewa_lanczos;
                filter.antiring = ar ? 0.6f : 0.0f;
                pl_shader sh = pl_dispatch_begin(dp);
                assert_true(pl_shader_sample_polar(sh, pl_sample_src(
                    .tex = source, .new_w = SCALER_OUTPUT, .new_h = SCALER_OUTPUT, .components = 1),
                    pl_sample_filter_params(.filter = filter, .lut = &lut,
                                           .no_compute = !compute)));
                assert_true(pl_dispatch_finish(dp, pl_dispatch_params(
                    .shader = &sh, .target = target)));
                assert_true(pl_tex_download(gpu, pl_tex_transfer_params(
                    .tex = target, .ptr = output)));
                if (!ar)
                    memcpy(reference, output, sizeof(reference));
                for (int y = SCALER_BORDER; y < SCALER_OUTPUT - SCALER_BORDER; y++) {
                    for (int x = SCALER_BORDER; x < SCALER_OUTPUT - SCALER_BORDER; x++) {
                        assert_true(isfinite(output[y][x]));
                        // These frequencies are well outside the passband.
                        // Anti-ringing must not turn them back into detail.
                        assert_float_equal(output[y][x], reference[y][x],
                            1e-4f * (1 + fabsf(reference[y][x])));
                    }
                }
            }
        }
    }
    pl_shader_obj_destroy(&lut);
    pl_dispatch_destroy(&dp);
    pl_tex_destroy(gpu, &source);
    pl_tex_destroy(gpu, &target);
    puts("Polar anti-ringing: SDR, HDR, signed RGB, constants, compute/fragment OK");
}

static void test_renderer(pl_gpu gpu)
{
    pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
        PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
    assert_true(fmt);
    float input[SCALER_INPUT][SCALER_INPUT][4];
    pl_tex source = pl_tex_create(gpu, pl_tex_params(
        .w = SCALER_INPUT, .h = SCALER_INPUT, .format = fmt,
        .sampleable = true, .host_writable = true));
    pl_tex target_tex = pl_tex_create(gpu, pl_tex_params(
        .w = SCALER_OUTPUT, .h = SCALER_OUTPUT, .format = fmt, .renderable = true,
        .storable = fmt->caps & PL_FMT_CAP_STORABLE, .host_readable = true));
    assert_true(source && target_tex);
    struct pl_frame image = {
        .num_planes = 1,
        .planes = {{.texture = source, .components = 4,
                    .component_mapping = {0, 1, 2, 3}}},
        .repr = pl_color_repr_rgb,
    };
    pl_renderer rr = pl_renderer_create(gpu->log, gpu);
    for (int hdr = 0; hdr < 2; hdr++) {
        image.color = hdr ? pl_color_space_hdr10 : pl_color_space_srgb;
        if (hdr)
            image.color.hdr.max_luma = 10000;
        else
            image.color.transfer = PL_COLOR_TRC_LINEAR;
        for (int y = 0; y < SCALER_INPUT; y++) {
            for (int x = 0; x < SCALER_INPUT; x++) {
                float wave = cosf(2 * M_PI * 0.24f * (x + y));
                float sample = hdr ? pl_hdr_rescale(PL_HDR_NORM, PL_HDR_PQ, 5 + 3 * wave)
                                   : 0.5f + 0.5f * wave;
                for (int c = 0; c < 3; c++)
                    input[y][x][c] = sample;
                input[y][x][3] = 1;
            }
        }
        assert_true(pl_tex_upload(gpu, pl_tex_transfer_params(
            .tex = source, .ptr = input)));
        struct pl_frame target = image;
        target.planes[0].texture = target_tex;
        // Exercise a single pass and the renderer's strong-downscale split.
        for (int size = SCALER_OUTPUT; size <= 32; size += 7) {
            target.crop = (pl_rect2df) {.x1 = size, .y1 = size};
            assert_true(pl_tex_recreate(gpu, &target_tex, pl_tex_params(
                .w = size, .h = size, .format = fmt, .renderable = true,
                .storable = fmt->caps & PL_FMT_CAP_STORABLE, .host_readable = true)));
            target.planes[0].texture = target_tex;
            float pixels[32][32][4];
            struct pl_filter_config filter = pl_filter_ewa_lanczos;
            filter.blur = 0.981251f;
            filter.antiring = 0.6f;
            struct pl_render_params params = {.downscaler = &filter};
            assert_true(pl_render_image(rr, &image, &target, &params));
            assert_int_equal(pl_renderer_get_errors(rr).errors, PL_RENDER_ERR_NONE);
            assert_true(pl_tex_download(gpu, pl_tex_transfer_params(
                .tex = target_tex, .ptr = pixels)));
            float *samples = &pixels[0][0][0];
            for (int y = SCALER_BORDER; y < size - SCALER_BORDER; y++) {
                for (int x = SCALER_BORDER; x < size - SCALER_BORDER; x++) {
                    for (int c = 0; c < 3; c++) {
                        float value = samples[(y * size + x) * 4 + c];
                        if (hdr)
                            value = pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NORM, value);
                        assert_true(isfinite(value));
                        assert_float_equal(value, hdr ? 5 : 0.5f, hdr ? 0.015f : 0.002f);
                    }
                    assert_float_equal(samples[(y * size + x) * 4 + 3], 1, 1e-6);
                }
            }
        }
    }
    pl_renderer_destroy(&rr);
    pl_tex_destroy(gpu, &source);
    pl_tex_destroy(gpu, &target_tex);
    puts("Renderer downscaling: SDR/HDR, single/split EWA, alpha OK");
}

int main(int argc, char **argv)
{
    bool hardware = argc == 2 && strcmp(argv[1], "--hardware") == 0;
    assert_true(argc == 1 || hardware);
    pl_log log = pl_log_create(PL_API_VER, pl_log_params(
        .log_cb = pl_log_simple, .log_level = PL_LOG_WARN));
    // Offscreen shader readbacks only: no window, swapchain, video, or mpv.
    pl_d3d12 d3d12 = pl_d3d12_create(log, pl_d3d12_params(
        .force_software = !hardware, .allow_software = !hardware));
    assert_true(d3d12);
    test_polar(d3d12->gpu);
    test_renderer(d3d12->gpu);
    pl_d3d12_destroy(&d3d12);
    pl_log_destroy(&log);
    return 0;
}
