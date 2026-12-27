/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#pragma once

#include <stdbool.h>

#include <dxgi.h>

// Measures when a display really refreshes, by waiting for its vertical blanks.
//
// DXGI_FRAME_STATISTICS can't be relied on while a display follows tearing presents:
// SyncRefreshCount and SyncQPCTime can stop then, although PresentCount continues.
struct mp_d3d12_vblank;

struct mp_d3d12_vblank *mp_d3d12_vblank_create(void);
void mp_d3d12_vblank_destroy(struct mp_d3d12_vblank *v);

// Start over with this output. The thread sleeps as long as it is NULL.
void mp_d3d12_vblank_set_output(struct mp_d3d12_vblank *v, IDXGIOutput *output);

// Whether an output is being measured, i.e. it is set and waiting for it works.
bool mp_d3d12_vblank_running(struct mp_d3d12_vblank *v);

// Refresh rate (Hz) of a window that was completed since the last call, or 0.
double mp_d3d12_vblank_poll(struct mp_d3d12_vblank *v);
