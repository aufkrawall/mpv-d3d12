/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "options/options.h"
#include "sub/osd.h"
#include "test_utils.h"
#include "video/mp_image.h"
#include "video/out/aspect.h"

static void assert_rect(struct mp_rect rect, int x0, int y0, int x1, int y1)
{
    assert_int_equal(rect.x0, x0);
    assert_int_equal(rect.y0, y0);
    assert_int_equal(rect.x1, x1);
    assert_int_equal(rect.y1, y1);
}

int main(void)
{
    struct mp_vo_opts opts = {
        .keepaspect = true,
        .scale_x = 1.0,
        .scale_y = 1.0,
    };
    struct mp_image_params video = {
        .w = 3840,
        .h = 1600,
        .p_w = 1,
        .p_h = 1,
    };
    struct mp_rect src, dst;
    struct mp_osd_res osd;

    // A 3840x1600 source is 2.40:1. A 4K fullscreen target must therefore
    // keep 280 rows clear above and below instead of expanding the video to
    // the 16:9 backbuffer.
    mp_get_src_dst_rects(NULL, &opts, 0, &video, 3840, 2160, 1.0,
                         &src, &dst, &osd);
    assert_rect(src, 0, 0, 3840, 1600);
    assert_rect(dst, 0, 280, 3840, 1880);
    assert_int_equal(osd.w, 3840);
    assert_int_equal(osd.h, 2160);
    assert_int_equal(osd.ml, 0);
    assert_int_equal(osd.mr, 0);
    assert_int_equal(osd.mt, 280);
    assert_int_equal(osd.mb, 280);

    // Its aspect-matched window does not need borders.
    mp_get_src_dst_rects(NULL, &opts, 0, &video, 1920, 800, 1.0,
                         &src, &dst, &osd);
    assert_rect(src, 0, 0, 3840, 1600);
    assert_rect(dst, 0, 0, 1920, 800);
    assert_int_equal(osd.mt, 0);
    assert_int_equal(osd.mb, 0);
    return 0;
}
