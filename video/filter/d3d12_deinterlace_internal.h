/*
 * This file is part of mpv.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d12va.h>
#include <libavutil/version.h>
#include <libplacebo/d3d12.h>
#include <libplacebo/dispatch.h>

#include "common/msg.h"
#include "video/mp_image.h"
#include "d3d12_deinterlace.h"

struct mp_d3d12_vpp;

struct mp_d3d12_deint {
    struct mp_log *log;
    pl_log pllog;
    pl_d3d12 d3d12;
    pl_dispatch dispatch;
    AVBufferRef *hwframes;
    AVBufferPool *pool;
    AVD3D12VADeviceContext *device;
    struct mp_d3d12_vpp *vpp;
    DXGI_FORMAT resource_format;
    DXGI_FORMAT plane_formats[2];
    int width, height;
    int depth;
    int past, future;
    double fps;
    bool shader_logged;
    bool boundary_logged;
    bool failed;
    struct mp_d3d12_deint_stats stats;
    uint32_t field_index;
};

// Called while holding device->lock, including submission and publication of
// the per-surface fence value. The renderer uses the same recursive lock.
static inline AVD3D12VAFrame *mp_d3d12_deint_frame(struct mp_image *img)
{
    return img ? (AVD3D12VAFrame *)img->planes[0] : NULL;
}

static inline unsigned mp_d3d12_deint_slice(AVD3D12VAFrame *frame)
{
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 12, 100)
    return frame->flags & AV_D3D12VA_FRAME_FLAG_TEXTURE_ARRAY
           ? frame->subresource_index : 0;
#else
    return 0;
#endif
}

struct mp_d3d12_vpp *mp_d3d12_vpp_create(struct mp_d3d12_deint *p,
    const struct mp_image *format);
void mp_d3d12_vpp_destroy(struct mp_d3d12_vpp **vpp);
void mp_d3d12_vpp_reset(struct mp_d3d12_vpp *vpp);
// 1: processed with CUSTOM; 0: use shader BWDIF; -1: fatal submission error.
int mp_d3d12_vpp_render(struct mp_d3d12_deint *p,
    const struct mp_d3d12_deint_source *src, struct mp_image *out);
