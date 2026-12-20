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
#include <stdint.h>

#include "filters/f_decoder_wrapper.h"
#include "video/filter/deint_refs.h"

// Fallback number of extra surfaces for fixed-size hw frame pools, if the
// actual requirement cannot be determined.
#define MP_HWDEC_EXTRA_FRAMES 6

// Surfaces referenced outside of libavcodec on top of what the VO declares.
#define MP_HWDEC_EXTRA_INFLIGHT_FRAMES 3

// FFmpeg's D3D11VA hwcontext silently clamps decoder-bound texture arrays to
// this driver limit. Reject an excessive request instead of letting that clamp
// shrink the pool after all consumers have been counted.
#define MP_HWDEC_D3D11VA_MAX_POOL_SURFACES 64

// Runtime filter insertion/removal must not reinitialize a decoder. Fixed
// pools therefore reserve temporal references up front. D3D11VA derives the
// reserve from the processor capabilities when possible; this is the upper
// bound and the fallback when that query fails. The codec base comes from
// avcodec_get_hw_frames_parameters and includes active frame threads.
#define MP_HWDEC_DEINT_RESERVE (2 * MP_DEINT_MAX_REFS)

// Attached to AVHWFramesContext.user_opaque for D3D11VA decoder pools so the
// filter can reject a later mode whose references exceed the actual reserve.
#define MP_HWDEC_POOL_INFO_MAGIC 0x4d505048
struct mp_hwdec_pool_info {
    uint32_t magic;
    int temporal_refs;
};

static inline struct mp_hwdec_pool_info *mp_hwdec_pool_info_get(
    AVHWFramesContext *fctx)
{
    if (!fctx)
        return NULL;
    struct mp_hwdec_pool_info *info = fctx->user_opaque;
    return info && info->magic == MP_HWDEC_POOL_INFO_MAGIC ? info : NULL;
}

struct mp_hwdec_extra_frames_params {
    int user_extra;             // -1 for automatic base sizing
    int auto_base;
    int vo_extra;               // VO references plus external in-flight frames
    int player_hint;            // decoder queue and other structural users
    int temporal_refs;
    bool temporal_with_user_extra;
};

// Compute surfaces needed outside the codec's own fixed-pool allocation.
// temporal_with_user_extra preserves APIs whose explicit user override replaces
// the automatic temporal reservation, while allowing D3D11VA to reserve its
// runtime-filter worst case in both modes.
static inline bool mp_hwdec_compute_extra_frames(
    const struct mp_hwdec_extra_frames_params *params, int *out)
{
    if (params->user_extra < -1 || params->auto_base < 0 ||
        params->vo_extra < 0 || params->player_hint < 0 ||
        params->temporal_refs < 0)
        return false;

    int extra = params->user_extra;
    if (extra < 0) {
        extra = params->auto_base > params->vo_extra ?
                params->auto_base : params->vo_extra;
        if (!mp_hwdec_frame_count_add(extra, params->temporal_refs, &extra))
            return false;
    } else if (params->temporal_with_user_extra) {
        if (!mp_hwdec_frame_count_add(extra, params->temporal_refs, &extra))
            return false;
    }
    return mp_hwdec_frame_count_add(extra, params->player_hint, out);
}

enum mp_hwdec_pool_status {
    MP_HWDEC_POOL_OK,
    MP_HWDEC_POOL_INVALID,
    MP_HWDEC_POOL_OVERFLOW,
    MP_HWDEC_POOL_TOO_LARGE,
};

// One surface is already included by libavcodec. max_pool_size=0 disables the
// device-specific limit. On TOO_LARGE, out still receives the checked size so
// the caller can report it; on other failures out is left unchanged.
static inline enum mp_hwdec_pool_status mp_hwdec_compute_fixed_pool_size(
    int codec_pool_size, int extra_frames, int max_pool_size, int *out)
{
    if (codec_pool_size <= 0 || extra_frames < 0 || max_pool_size < 0)
        return MP_HWDEC_POOL_INVALID;

    int pool_extra = extra_frames > 0 ? extra_frames - 1 : 0;
    int pool_size;
    if (!mp_hwdec_frame_count_add(codec_pool_size, pool_extra, &pool_size))
        return MP_HWDEC_POOL_OVERFLOW;

    *out = pool_size;
    if (max_pool_size > 0 && pool_size > max_pool_size)
        return MP_HWDEC_POOL_TOO_LARGE;
    return MP_HWDEC_POOL_OK;
}
