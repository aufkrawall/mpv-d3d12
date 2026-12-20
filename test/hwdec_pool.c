/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#include <limits.h>

#include "test_utils.h"
#include "video/decode/hwdec_pool.h"

static void test_checked_add(void)
{
    int out = -1;
    assert_true(mp_hwdec_frame_count_add(2, 3, &out));
    assert_int_equal(out, 5);
    assert_true(mp_hwdec_frame_count_add(0, 0, &out));
    assert_int_equal(out, 0);
    assert_true(mp_hwdec_frame_count_add(INT_MAX, 0, &out));
    assert_int_equal(out, INT_MAX);
    assert_true(mp_hwdec_frame_count_add(INT_MAX - 1, 1, &out));
    assert_int_equal(out, INT_MAX);

    out = 123;
    assert_false(mp_hwdec_frame_count_add(INT_MAX, 1, &out));
    assert_int_equal(out, 123);
    assert_false(mp_hwdec_frame_count_add(-1, 0, &out));
    assert_int_equal(out, 123);
    assert_false(mp_hwdec_frame_count_add(0, -1, &out));
    assert_int_equal(out, 123);
    assert_false(mp_hwdec_frame_count_add(INT_MAX, INT_MAX, &out));
    assert_int_equal(out, 123);
}

static void test_d3d11va_static_reservation(void)
{
    // Worst codec base (H.264/HEVC), maximum VO retention plus in-flight
    // frames, and the shipped eight-frame decoder queue fit below 64.
    const struct mp_hwdec_extra_frames_params shipped = {
        .user_extra = -1,
        .auto_base = MP_HWDEC_EXTRA_FRAMES,
        .vo_extra = 20 + MP_HWDEC_EXTRA_INFLIGHT_FRAMES,
        .player_hint = 8,
        .temporal_refs = MP_HWDEC_DEINT_RESERVE,
        .temporal_with_user_extra = true,
    };
    int extra = 0;
    assert_true(mp_hwdec_compute_extra_frames(&shipped, &extra));
    assert_int_equal(extra, 47);
    int pool = 0;
    assert_int_equal(mp_hwdec_compute_fixed_pool_size(
        17, extra, MP_HWDEC_D3D11VA_MAX_POOL_SURFACES, &pool),
        MP_HWDEC_POOL_OK);
    assert_int_equal(pool, 63);

    // The exact limit is accepted; one more surface is rejected with its
    // checked size available for the actionable diagnostic.
    struct mp_hwdec_extra_frames_params params = shipped;
    params.vo_extra++;
    assert_true(mp_hwdec_compute_extra_frames(&params, &extra));
    assert_int_equal(mp_hwdec_compute_fixed_pool_size(
        17, extra, MP_HWDEC_D3D11VA_MAX_POOL_SURFACES, &pool),
        MP_HWDEC_POOL_OK);
    assert_int_equal(pool, 64);
    params.vo_extra++;
    assert_true(mp_hwdec_compute_extra_frames(&params, &extra));
    assert_int_equal(mp_hwdec_compute_fixed_pool_size(
        17, extra, MP_HWDEC_D3D11VA_MAX_POOL_SURFACES, &pool),
        MP_HWDEC_POOL_TOO_LARGE);
    assert_int_equal(pool, 65);

    // An explicit base does not remove the D3D11VA runtime-filter reserve.
    params = shipped;
    params.user_extra = 10;
    assert_true(mp_hwdec_compute_extra_frames(&params, &extra));
    assert_int_equal(extra, 34);

    // Existing D3D12VA explicit-override behavior remains unchanged.
    params.temporal_with_user_extra = false;
    assert_true(mp_hwdec_compute_extra_frames(&params, &extra));
    assert_int_equal(extra, 18);
}

static void test_pool_failures(void)
{
    int out = 123;
    assert_int_equal(mp_hwdec_compute_fixed_pool_size(0, 1, 64, &out),
                     MP_HWDEC_POOL_INVALID);
    assert_int_equal(out, 123);
    assert_int_equal(mp_hwdec_compute_fixed_pool_size(17, -1, 64, &out),
                     MP_HWDEC_POOL_INVALID);
    assert_int_equal(out, 123);
    assert_int_equal(mp_hwdec_compute_fixed_pool_size(INT_MAX, 2, 0, &out),
                     MP_HWDEC_POOL_OVERFLOW);
    assert_int_equal(out, 123);

    const struct mp_hwdec_extra_frames_params overflow = {
        .user_extra = INT_MAX,
        .player_hint = 1,
        .temporal_refs = MP_HWDEC_DEINT_RESERVE,
        .temporal_with_user_extra = true,
    };
    assert_false(mp_hwdec_compute_extra_frames(&overflow, &out));
    assert_int_equal(out, 123);

    struct mp_hwdec_extra_frames_params invalid = overflow;
    invalid.user_extra = -2;
    assert_false(mp_hwdec_compute_extra_frames(&invalid, &out));
    assert_int_equal(out, 123);
    invalid = overflow;
    invalid.user_extra = -1;
    invalid.auto_base = -1;
    assert_false(mp_hwdec_compute_extra_frames(&invalid, &out));
    assert_int_equal(out, 123);
    invalid = overflow;
    invalid.user_extra = 0;
    invalid.player_hint = -1;
    assert_false(mp_hwdec_compute_extra_frames(&invalid, &out));
    assert_int_equal(out, 123);
}

int main(void)
{
    test_checked_add();
    test_d3d11va_static_reservation();
    test_pool_failures();
    return 0;
}
