#pragma once

#include <libplacebo/d3d12.h>

struct ra_ctx;

struct mp_d3d12_ctx {
    pl_log pllog;
    pl_d3d12 d3d12;
    pl_swapchain swapchain;
};

// Returns a borrowed context, or NULL when this is not the native D3D12 RA.
struct mp_d3d12_ctx *ra_d3d12_ctx_get(struct ra_ctx *ctx);
