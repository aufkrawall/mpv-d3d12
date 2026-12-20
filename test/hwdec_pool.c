/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#include <assert.h>
#include <limits.h>

#include "filters/f_decoder_wrapper.h"

int main(void)
{
    int out = -1;
    assert(mp_hwdec_frame_count_add(2, 3, &out) && out == 5);
    assert(mp_hwdec_frame_count_add(0, 0, &out) && out == 0);
    assert(mp_hwdec_frame_count_add(INT_MAX, 0, &out) && out == INT_MAX);
    assert(mp_hwdec_frame_count_add(INT_MAX - 1, 1, &out) && out == INT_MAX);

    out = 123;
    assert(!mp_hwdec_frame_count_add(INT_MAX, 1, &out) && out == 123);
    assert(!mp_hwdec_frame_count_add(-1, 0, &out) && out == 123);
    assert(!mp_hwdec_frame_count_add(0, -1, &out) && out == 123);
    assert(!mp_hwdec_frame_count_add(INT_MAX, INT_MAX, &out) && out == 123);
    return 0;
}
