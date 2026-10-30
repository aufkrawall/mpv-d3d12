/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#pragma once

enum mp_video_range_conversion {
    MP_VIDEO_RANGE_NO,
    MP_VIDEO_RANGE_FULL_TO_LIMITED,
    MP_VIDEO_RANGE_LIMITED_TO_FULL,
    MP_VIDEO_RANGE_LIMITED_TO_FULL_2X,
};

// Applied to premultiplied RGB at MAINPRESUB, before scaling/subtitles.
// Returns NULL when disabled. Alpha is preserved, including at zero opacity.
const char *mp_video_range_conversion_glsl(enum mp_video_range_conversion mode);

struct pl_hook;
const struct pl_hook *mp_video_range_conversion_hook(enum mp_video_range_conversion mode);
