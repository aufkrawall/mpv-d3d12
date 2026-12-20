/*
 * This file is part of mpv.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

// Maximum temporal references retained by the built-in D3D11/D3D12
// deinterlacers in each direction. Decoder pool hints use the selected actual
// total, not this worst-case bound.
#define MP_DEINT_MAX_REFS 8
