/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#include <stddef.h>
#include <libplacebo/shaders/custom.h>

#include "range_conversion.h"

#define COMPRESS "color.rgb = color.rgb * (219.0 / 255.0) + " \
                 "color.aaa * (16.0 / 255.0);\n"
#define EXPAND "color.rgb = (color.rgb - color.aaa * (16.0 / 255.0)) * " \
               "(255.0 / 219.0);\n"

static const char *const shaders[] = {
    [MP_VIDEO_RANGE_NO] = NULL,
    [MP_VIDEO_RANGE_FULL_TO_LIMITED] = COMPRESS,
    [MP_VIDEO_RANGE_LIMITED_TO_FULL] = EXPAND,
    [MP_VIDEO_RANGE_LIMITED_TO_FULL_2X] = EXPAND EXPAND,
};

const char *mp_video_range_conversion_glsl(enum mp_video_range_conversion mode)
{
    return shaders[mode];
}

static struct pl_hook_res range_hook(void *priv, const struct pl_hook_params *p)
{
    const char *body = priv;
    bool ok = pl_shader_custom(p->sh, &(struct pl_custom_shader) {
        .description = "video range conversion",
        .body = body,
        .input = PL_SHADER_SIG_COLOR,
        .output = PL_SHADER_SIG_COLOR,
    });
    // The input shader is modified in place. Keeping the image also keeps
    // its geometry when the shader itself has no fixed output dimensions.
    return (struct pl_hook_res) {
        .failed = !ok,
        .output = PL_HOOK_SIG_NONE,
    };
}

const struct pl_hook *mp_video_range_conversion_hook(enum mp_video_range_conversion mode)
{
#define HOOK(m, body) [m] = { \
    .stages = PL_HOOK_RGB, \
    .input = PL_HOOK_SIG_COLOR, \
    .hook = range_hook, \
    .priv = (void *) body, \
    .signature = 0x6d707672616e6700ULL + m, \
}
    // Each mode needs a distinct cache signature, including live toggles.
    static const struct pl_hook hooks[] = {
        HOOK(MP_VIDEO_RANGE_FULL_TO_LIMITED, COMPRESS),
        HOOK(MP_VIDEO_RANGE_LIMITED_TO_FULL, EXPAND),
        HOOK(MP_VIDEO_RANGE_LIMITED_TO_FULL_2X, EXPAND EXPAND),
    };
#undef HOOK
    return mode == MP_VIDEO_RANGE_NO ? NULL : &hooks[mode];
}
