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

#ifndef MP_WIN32_EDID_H_
#define MP_WIN32_EDID_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Extract the display's variable-refresh range in Hz from a raw EDID blob
// (base block plus any extension blocks). Returns false and leaves the
// outputs at 0 when the blob is unusable or states no range.
//
// No Windows API reports the VRR range, but the panel does: this is the only
// way for the D3D12 managed-VRR path to know the refresh rate below which the
// panel stops varying its refresh and starts doing its own frame doubling at
// an arbitrary phase. Without it the code has to guess (half the maximum
// refresh rate), which is a safe guess only for panels wide enough to do low
// framerate compensation at all - exactly the ones a guess was not needed for.
//
// Pure byte-buffer code with no platform dependency, so it is unit tested
// (test/w32_edid.c); reading the blob out of the registry lives in
// displayconfig.c.
bool mp_edid_vrr_range(const uint8_t *edid, size_t size,
                       double *min_hz, double *max_hz);

#endif
