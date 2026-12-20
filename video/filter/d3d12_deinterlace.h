/*
 * This file is part of mpv.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <libavutil/buffer.h>
#include <d3d12.h>

#include "deint_refs.h"

struct mp_image;
struct mp_log;
struct mp_d3d12_deint;

// Bounded temporal retention; the decoder reserves these extra surfaces.
#define MP_D3D12_DEINT_MAX_REFS MP_DEINT_MAX_REFS

struct mp_d3d12_deint_source {
    struct mp_image *cur;
    struct mp_image *past[MP_D3D12_DEINT_MAX_REFS]; // nearest first
    struct mp_image *future[MP_D3D12_DEINT_MAX_REFS];
    bool top_first;
    bool second_field;
};

struct mp_d3d12_deint_stats {
    uint64_t native_fields;
    uint64_t bwdif_fields;
};

// queue must be the renderer's DIRECT queue on the input's D3D12 device.
// A private libplacebo context imports that queue, so filter and VO CPU state
// are independent while all shader work stays on the same DIRECT queue.
struct mp_d3d12_deint *mp_d3d12_deint_create(struct mp_log *log,
    AVBufferRef *hwframes, ID3D12CommandQueue *queue,
    const struct mp_image *format, bool force_bwdif);
void mp_d3d12_deint_destroy(struct mp_d3d12_deint **p);
void mp_d3d12_deint_reset(struct mp_d3d12_deint *p);
void mp_d3d12_deint_refs(struct mp_d3d12_deint *p, int *past, int *future);
struct mp_d3d12_deint_stats mp_d3d12_deint_get_stats(struct mp_d3d12_deint *p);
struct mp_image *mp_d3d12_deint_render(struct mp_d3d12_deint *p,
    const struct mp_d3d12_deint_source *src);
