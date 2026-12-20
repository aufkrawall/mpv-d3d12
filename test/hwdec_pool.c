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

static void check_threaded_example(int active_threads, int vo_refs,
                                   int expected_extra, int expected_pool,
                                   enum mp_hwdec_pool_status expected_status)
{
    const struct mp_hwdec_extra_frames_params params = {
        .user_extra = -1,
        .auto_base = MP_HWDEC_EXTRA_FRAMES,
        .vo_extra = vo_refs + MP_HWDEC_EXTRA_INFLIGHT_FRAMES,
        .player_hint = 8,
        .temporal_refs = MP_HWDEC_DEINT_RESERVE,
        .temporal_with_user_extra = true,
    };
    int extra = 0;
    assert_true(mp_hwdec_compute_extra_frames(&params, &extra));
    assert_int_equal(extra, expected_extra);

    int pool = 0;
    assert_int_equal(mp_hwdec_compute_fixed_pool_size(
        17 + active_threads, extra, MP_HWDEC_D3D11VA_MAX_POOL_SURFACES, &pool),
        expected_status);
    assert_int_equal(pool, expected_pool);
}

static void test_d3d11va_static_reservation(void)
{
    // FFmpeg adds thread_count only while FF_THREAD_FRAME is active. Thus
    // hwdec-threads=1 adds 0, the default 4 adds 4, and an explicit 8 adds 8.
    // With the shipped queue of 8 and 16 temporal surfaces, the H.264/HEVC
    // example is: pool = 40 + active_threads + max(6, vo_refs + 3).
    // The existing extra-1 accounting is included in that formula.
    check_threaded_example(0, 20, 47, 63, MP_HWDEC_POOL_OK);
    check_threaded_example(1, 20, 47, 64, MP_HWDEC_POOL_OK);
    check_threaded_example(2, 20, 47, 65, MP_HWDEC_POOL_TOO_LARGE);
    check_threaded_example(4, 20, 47, 67, MP_HWDEC_POOL_TOO_LARGE);
    check_threaded_example(8, 20, 47, 71, MP_HWDEC_POOL_TOO_LARGE);

    // gpu-next peaks at 19 references rather than the VO clamp's 20. Its
    // boundary is 62 + active_threads, so 2 fits and 3 fails. Default 4 needs
    // 66 surfaces. Lower retention still fits: max(6, 2 + 3) selects the
    // fallback base of 6, giving 46 + active_threads (50 at default 4).
    check_threaded_example(0, 19, 46, 62, MP_HWDEC_POOL_OK);
    check_threaded_example(2, 19, 46, 64, MP_HWDEC_POOL_OK);
    check_threaded_example(3, 19, 46, 65, MP_HWDEC_POOL_TOO_LARGE);
    check_threaded_example(4, 19, 46, 66, MP_HWDEC_POOL_TOO_LARGE);
    check_threaded_example(4, 2, 30, 50, MP_HWDEC_POOL_OK);

    // AV1 has no active frame-thread surcharge in FFmpeg's native decoder.
    // With VO refs 11, queue 8 and the RTX 5070's 8K capability reserve of
    // 2 past + 1 future, the real 8K example is 9 + (14 + 3 + 8) - 1 = 33.
    const struct mp_hwdec_extra_frames_params av1_8k = {
        .user_extra = -1,
        .auto_base = MP_HWDEC_EXTRA_FRAMES,
        .vo_extra = 11 + MP_HWDEC_EXTRA_INFLIGHT_FRAMES,
        .player_hint = 8,
        .temporal_refs = 3,
        .temporal_with_user_extra = true,
    };
    int av1_extra = 0;
    assert_true(mp_hwdec_compute_extra_frames(&av1_8k, &av1_extra));
    assert_int_equal(av1_extra, 25);
    int av1_pool = 0;
    assert_int_equal(mp_hwdec_compute_fixed_pool_size(
        9, av1_extra, MP_HWDEC_D3D11VA_MAX_POOL_SURFACES, &av1_pool),
        MP_HWDEC_POOL_OK);
    assert_int_equal(av1_pool, 33);

    // An explicit base does not remove the D3D11VA runtime-filter reserve.
    struct mp_hwdec_extra_frames_params params = {
        .user_extra = 10,
        .auto_base = MP_HWDEC_EXTRA_FRAMES,
        .vo_extra = 20 + MP_HWDEC_EXTRA_INFLIGHT_FRAMES,
        .player_hint = 8,
        .temporal_refs = MP_HWDEC_DEINT_RESERVE,
        .temporal_with_user_extra = true,
    };
    int extra = 0;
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
