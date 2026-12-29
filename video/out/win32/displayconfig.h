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

#ifndef MP_WIN32_DISPLAYCONFIG_H_
#define MP_WIN32_DISPLAYCONFIG_H_

#include <stdbool.h>
#include <stddef.h>
#include <wchar.h>

#include "edid.h"

// Given a GDI monitor device name, get the precise refresh rate using the
// Windows 7 DisplayConfig API. Returns 0.0 on failure.
double mp_w32_displayconfig_get_refresh_rate(const wchar_t *device);

// Whether Windows varies the refresh rate of the display itself (the "Dynamic" setting
// of Windows 11). *rate is the one it reports to programs then, which is also what
// mp_w32_displayconfig_get_refresh_rate() returns, and *max_rate the one of the signal.
// Returns false and sets both to 0 otherwise.
bool mp_w32_displayconfig_get_dynamic_rate(const wchar_t *device, double *rate,
                                           double *max_rate);

// Given a GDI monitor device name, get the display's variable-refresh range in
// Hz from its EDID. Returns false and leaves the outputs at 0 when the range
// is unknown (no EDID, no range information in it, or a blob that does not
// parse); *source still reports what the blob states (see edid.h), including
// an unparsed DisplayID 2.0 Adaptive-Sync block when the numeric range is
// only the base-block fallback. See edid.h: this is the only source for the
// range - no Windows API reports it - and the D3D12 managed-VRR path needs it
// to keep its declared presentation grid above the panel's floor, and needs
// the source to tell an adaptive-sync statement from a mere mode range.
bool mp_w32_displayconfig_get_vrr_range(const wchar_t *device,
                                        double *min_hz, double *max_hz,
                                        enum mp_edid_vrr_source *source);

// The monitor's device interface path (\\?\DISPLAY#...#{...}), which identifies
// the physical monitor across GDI device-name reassignment within a session
// (hotplug, topology changes) - GDI \\.\DISPLAYn names can be reused for a
// different physical monitor and reassigned away from the same one. Copied
// into `out` (at most `out_count` wchar_t, always NUL-terminated when true is
// returned). Returns false when the path is unavailable; callers then fall
// back to the GDI device name as identity key, with the reassignment caveat
// that implies.
bool mp_w32_displayconfig_get_monitor_path(const wchar_t *device,
                                           wchar_t *out, size_t out_count);

// Given a GDI monitor device name, get the SDR white level used in HDR mode,
// in nits, using the Windows 10 DisplayConfig API. Returns 0.0 on failure.
double mp_w32_displayconfig_get_sdr_white_level(const wchar_t *device);

// The color mode Windows composites a display in. Anything but SDR means the
// desktop is composited in scRGB and Windows color-manages the output itself,
// including applying the display's ICC profile.
enum mp_w32_color_mode {
    // The query is unavailable (before Windows 11 24H2) or failed.
    MP_W32_COLOR_MODE_UNKNOWN = -1,
    // Plain SDR desktop: no OS color management, applications own the output.
    MP_W32_COLOR_MODE_SDR = 0,
    // Automatic Color Management: SDR luminance, OS-managed color.
    MP_W32_COLOR_MODE_WCG = 1,
    // HDR desktop.
    MP_W32_COLOR_MODE_HDR = 2,
};

// Given a GDI monitor device name, get the active color mode using the
// Windows 11 24H2 DisplayConfig API.
enum mp_w32_color_mode mp_w32_displayconfig_get_color_mode(const wchar_t *device);

const char *mp_w32_color_mode_name(enum mp_w32_color_mode mode);

#endif
