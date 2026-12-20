/*
 * This file is part of mpv.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

// Maximum temporal references retained by the built-in D3D11/D3D12
// deinterlacers in each direction. Static decoder-pool sizing uses this
// worst-case bound where runtime filter changes must not resize the pool.
#define MP_DEINT_MAX_REFS 8
