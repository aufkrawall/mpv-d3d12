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

#include <dxgi1_6.h>
#include <libplacebo/d3d12.h>

// A swapchain which presents to a simulated display, for automated tests. Neither the
// monitor nor the compositor are involved: nothing is shown, and the refreshes, their
// statistics and the frame latency object only depend on the CPU clock.
//
// Everything that renders to it and presents is the same as with a real one.

struct mp_test_swapchain_params {
    double min_hz, max_hz;
    bool follows;       // whether tearing presents vary the refresh rate
    bool dynamic;       // like Windows with a dynamic refresh rate
    int width, height;
    int buffer_count;
    bool allow_tearing;
    DXGI_FORMAT format; // UNKNOWN for the default
};

// Release() it when done. Returns NULL on error.
IDXGISwapChain3 *mp_test_swapchain_create(pl_d3d12 d3d12,
    const struct mp_test_swapchain_params *params);
