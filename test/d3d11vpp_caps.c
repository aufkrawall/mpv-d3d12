/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#include "test_utils.h"
#include "video/filter/d3d11vpp_caps.h"

static D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS caps(
    UINT processor_caps, UINT past, UINT future)
{
    return (D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS){
        .ProcessorCaps = processor_caps,
        .PastFrames = past,
        .FutureFrames = future,
    };
}

static void test_progressive_passthrough_ignores_driver_refs(void)
{
    const D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS all_excessive[] = {
        caps(D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE, 9, 12),
        caps(D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BOB, 20, 20),
        caps(0, 30, 40),
    };
    struct mp_d3d11vpp_selection selection = mp_d3d11vpp_select_processor(
        0, all_excessive, MP_ARRAY_SIZE(all_excessive));
    assert_int_equal(selection.status, MP_D3D11VPP_SELECT_OK);
    assert_int_equal(selection.index, 0);
    assert_true(selection.mode_found);
    assert_int_equal(selection.past_frames, 0);
    assert_int_equal(selection.future_frames, 0);
}

static void test_temporal_selection_bound(void)
{
    const D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS excessive[] = {
        caps(D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE, 9, 1),
        caps(D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE, 1, 9),
    };
    int adaptive = D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE;
    struct mp_d3d11vpp_selection selection = mp_d3d11vpp_select_processor(
        adaptive, excessive, MP_ARRAY_SIZE(excessive));
    assert_int_equal(selection.status, MP_D3D11VPP_SELECT_REFS_EXCEEDED);
    assert_int_equal(selection.index, -1);

    const D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS mixed[] = {
        excessive[0],
        caps(adaptive, 8, 8),
    };
    selection = mp_d3d11vpp_select_processor(adaptive, mixed, MP_ARRAY_SIZE(mixed));
    assert_int_equal(selection.status, MP_D3D11VPP_SELECT_OK);
    assert_int_equal(selection.index, 1);
    assert_int_equal(selection.past_frames, 8);
    assert_int_equal(selection.future_frames, 8);
}

static void test_fallback_and_zero_ref_modes(void)
{
    const int adaptive = D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE;
    const int bob = D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BOB;
    const D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS fallback[] = {
        caps(bob, 2, 3),
    };
    struct mp_d3d11vpp_selection selection = mp_d3d11vpp_select_processor(
        adaptive, fallback, MP_ARRAY_SIZE(fallback));
    assert_int_equal(selection.status, MP_D3D11VPP_SELECT_OK);
    assert_int_equal(selection.index, 0);
    assert_false(selection.mode_found);
    assert_int_equal(selection.past_frames, 2);
    assert_int_equal(selection.future_frames, 3);

    const D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS excessive_fallback[] = {
        caps(bob, 9, 9),
    };
    selection = mp_d3d11vpp_select_processor(
        adaptive, excessive_fallback, MP_ARRAY_SIZE(excessive_fallback));
    assert_int_equal(selection.status, MP_D3D11VPP_SELECT_FALLBACK_REFS_EXCEEDED);

    // BOB/BLEND keep their historical zero-reference behavior even when the
    // driver advertises references or the requested bit is unsupported.
    selection = mp_d3d11vpp_select_processor(
        bob, excessive_fallback, MP_ARRAY_SIZE(excessive_fallback));
    assert_int_equal(selection.status, MP_D3D11VPP_SELECT_OK);
    assert_int_equal(selection.past_frames, 0);
    assert_int_equal(selection.future_frames, 0);

    selection = mp_d3d11vpp_select_processor(0, NULL, 0);
    assert_int_equal(selection.status, MP_D3D11VPP_SELECT_NO_CAPS);
}

static void test_temporal_reserve_matches_selector(void)
{
    const D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS nvidia_8k[] = {
        caps(0x17, 2, 1),
    };
    assert_int_equal(mp_d3d11vpp_compute_temporal_reserve(
        nvidia_8k, MP_ARRAY_SIZE(nvidia_8k)), 3);

    const D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS full_refs[] = {
        caps(D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE, 8, 8),
    };
    assert_int_equal(mp_d3d11vpp_compute_temporal_reserve(
        full_refs, MP_ARRAY_SIZE(full_refs)), 16);
}

static void test_temporal_reserve_ignores_unsupported_modes(void)
{
    const D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS excessive[] = {
        caps(D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE, 9, 9),
    };
    // Adaptive is rejected, while passthrough/BOB/BLEND still need only the
    // refqueue's minimum one-frame PTS lookahead.
    assert_int_equal(mp_d3d11vpp_compute_temporal_reserve(
        excessive, MP_ARRAY_SIZE(excessive)), 1);

    const D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS no_refs[] = {
        caps(0, 0, 0),
    };
    assert_int_equal(mp_d3d11vpp_compute_temporal_reserve(
        no_refs, MP_ARRAY_SIZE(no_refs)), 1);
    assert_int_equal(mp_d3d11vpp_compute_temporal_reserve(NULL, 0), 0);
}

int main(void)
{
    test_progressive_passthrough_ignores_driver_refs();
    test_temporal_selection_bound();
    test_fallback_and_zero_ref_modes();
    test_temporal_reserve_matches_selector();
    test_temporal_reserve_ignores_unsupported_modes();
    return 0;
}
