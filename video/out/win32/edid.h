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

// Where a reported variable-refresh range came from. Only an adaptive-sync
// statement is evidence that the panel varies its refresh at all: the base
// block's range-limits descriptor states the *mode* range, which
// fixed-refresh panels carry too, so a numeric range alone must not be
// treated as proof of adaptive sync.
enum mp_edid_vrr_source {
    // No range statement was found (or none is usable).
    MP_EDID_VRR_SOURCE_NONE = 0,
    // The base block's Display Range Limits descriptor (tag 0xfd): the mode
    // range, reported as the numeric fallback. Not adaptive-sync proof.
    MP_EDID_VRR_SOURCE_RANGE_LIMITS,
    // A CTA-861 adaptive-sync vendor block (AMD FreeSync VSDB or HDMI Forum
    // VSDB): states the variable-refresh range itself.
    MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC,
    // A DisplayID 2.0 Adaptive-Sync data block is present but not parsed:
    // the panel states its range there, and any numeric range reported
    // alongside this source is only the 0xfd fallback.
    MP_EDID_VRR_SOURCE_DISPLAYID,
};

// Short stable name for logging ("none", "range-limits",
// "cta-adaptive-sync", "displayid").
const char *mp_edid_vrr_source_name(enum mp_edid_vrr_source source);

// Extract the display's variable-refresh range in Hz from a raw EDID blob
// (base block plus any extension blocks). Returns false and leaves the
// outputs at 0 when the blob is unusable or states no range.
//
// *source always reports what the blob states, even when no usable numeric
// range comes out of it (returns false): a DisplayID 2.0 Adaptive-Sync block
// with no base-block range limits yields MP_EDID_VRR_SOURCE_DISPLAYID and
// false. MP_EDID_VRR_SOURCE_RANGE_LIMITS and
// MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC imply a sane numeric range (the
// function returns true);
// MP_EDID_VRR_SOURCE_DISPLAYID means the real range lives in a block this
// parser does not read, and any numbers reported with it are only the 0xfd
// fallback (there may be none).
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
                       double *min_hz, double *max_hz,
                       enum mp_edid_vrr_source *source);

#endif
