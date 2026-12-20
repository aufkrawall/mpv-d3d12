/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <stdbool.h>
#include <d3d11.h>

#include "deint_refs.h"

enum mp_d3d11vpp_select_status {
    MP_D3D11VPP_SELECT_OK,
    MP_D3D11VPP_SELECT_NO_CAPS,
    MP_D3D11VPP_SELECT_REFS_EXCEEDED,
    MP_D3D11VPP_SELECT_FALLBACK_REFS_EXCEEDED,
};

struct mp_d3d11vpp_selection {
    enum mp_d3d11vpp_select_status status;
    int index;
    bool mode_found;
    UINT past_frames;
    UINT future_frames;
};

// Progressive passthrough (mode 0) and BOB/BLEND do not consume temporal
// processor references, regardless of what the driver advertises.
static inline bool mp_d3d11vpp_zero_refs(int mode)
{
    return mode == 0 ||
           mode == D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BOB ||
           mode == D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BLEND;
}

static inline bool mp_d3d11vpp_refs_ok(int mode, UINT past, UINT future)
{
    return mp_d3d11vpp_zero_refs(mode) ||
           (past <= MP_DEINT_MAX_REFS && future <= MP_DEINT_MAX_REFS);
}

// Select the first matching processor within the reference bound. If no mode
// matches, retain the historical processor-0 fallback, but reject it when its
// references exceed the bound. The returned view counts are zero for modes
// which do not consume references, including progressive passthrough.
static inline struct mp_d3d11vpp_selection mp_d3d11vpp_select_processor(
    int mode, const D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS *caps, UINT count)
{
    struct mp_d3d11vpp_selection result = {
        .status = MP_D3D11VPP_SELECT_NO_CAPS,
        .index = -1,
    };
    if (!count)
        return result;

    for (UINT n = 0; n < count; n++) {
        bool mode_matches = (caps[n].ProcessorCaps & mode) == mode;
        result.mode_found |= mode_matches;
        if (mode_matches &&
            mp_d3d11vpp_refs_ok(mode, caps[n].PastFrames, caps[n].FutureFrames) &&
            result.index < 0)
        {
            result.index = n;
        }
    }

    if (result.index < 0) {
        if (result.mode_found) {
            result.status = MP_D3D11VPP_SELECT_REFS_EXCEEDED;
            return result;
        }
        if (!mp_d3d11vpp_refs_ok(mode, caps[0].PastFrames, caps[0].FutureFrames)) {
            result.status = MP_D3D11VPP_SELECT_FALLBACK_REFS_EXCEEDED;
            return result;
        }
        result.index = 0;
    }

    result.status = MP_D3D11VPP_SELECT_OK;
    if (!mp_d3d11vpp_zero_refs(mode)) {
        result.past_frames = caps[result.index].PastFrames;
        result.future_frames = caps[result.index].FutureFrames;
    }
    return result;
}

static inline int mp_d3d11vpp_selection_temporal_refs(
    struct mp_d3d11vpp_selection selection)
{
    return selection.past_frames + (selection.future_frames ?
                                    selection.future_frames : 1);
}

// Maximum temporal surfaces needed by any mode the filter can select. The
// refqueue retains at least one future frame for PTS even when the processor
// uses zero reference views. The current frame is covered by the existing
// extra-1 pool accounting and is not added here.
static inline int mp_d3d11vpp_compute_temporal_reserve(
    const D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS *caps, UINT count)
{
    static const int modes[] = {
        0,
        D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BOB,
        D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BLEND,
        D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE,
        D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_MOTION_COMPENSATION,
        D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_INVERSE_TELECINE,
    };
    int reserve = 0;
    for (UINT i = 0; i < MP_ARRAY_SIZE(modes); i++) {
        struct mp_d3d11vpp_selection selection =
            mp_d3d11vpp_select_processor(modes[i], caps, count);
        if (selection.status != MP_D3D11VPP_SELECT_OK)
            continue;
        int candidate = mp_d3d11vpp_selection_temporal_refs(selection);
        if (candidate > reserve)
            reserve = candidate;
    }
    return reserve;
}
