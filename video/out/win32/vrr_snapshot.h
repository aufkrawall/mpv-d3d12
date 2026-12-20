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

#ifndef MP_WIN32_VRR_SNAPSHOT_H_
#define MP_WIN32_VRR_SNAPSHOT_H_

#include <stdbool.h>
#include <stddef.h>
#include <wchar.h>

#include "edid.h"

// The VRR range snapshot the win32 backend shares between the GUI thread
// (which reads the EDID) and the VO thread (which decides engagement on every
// present). Everything travels in ONE 64-bit word so the range ends, the
// range's source and the monitor identity can never be read from different
// monitors:
//
//   bits  0..19  minimum rate, millihertz (0 = none stated)
//   bits 20..39  maximum rate, millihertz
//   bits 40..43  enum mp_edid_vrr_source
//   bits 44..63  monitor identity (session index, 0 = unknown)
//
// Millihertz is finer than any display states; 20 bits per end cover
// 0..1048.575 Hz, above the parser's EDID_RATE_MAX of 1000 Hz.
//
// Pure byte/word code with no platform dependency beyond wchar.h, so it is
// unit tested (test/w32_vrr_snapshot.c); the GUI-thread caller lives in
// w32_common.c.

// Largest rate the 20-bit millihertz fields represent ((2^20 - 1) / 1000).
#define MP_VRR_SNAPSHOT_MAX_HZ 1048.575

// Monitor identity table: maps an identity key to a stable 1-based session
// index (0 = unknown). The key is the monitor's displayconfig device
// interface path when available - stable across GDI device-name reassignment
// within a session (hotplug, topology changes) - falling back to the GDI
// device name. Keys are NUL-terminated and at most MP_VRR_SNAPSHOT_KEY_MAX-1
// wchar_t long; both real key sources (monitorDevicePath, szDevice) are
// bounded below that, longer keys are truncated (and can then collide).
#define MP_VRR_SNAPSHOT_MAX_MONITORS 16
#define MP_VRR_SNAPSHOT_KEY_MAX 128

struct mp_vrr_monitor_table {
    wchar_t keys[MP_VRR_SNAPSHOT_MAX_MONITORS][MP_VRR_SNAPSHOT_KEY_MAX];
    int count;
};

// Pack one monitor's snapshot. Rates are validated (finite, positive,
// ordered, within the 20-bit millihertz fields) BEFORE any integer cast - a
// NaN/Inf/huge rate must never reach the multiply-and-cast. An unusable
// range packs as zero ends; a source that describes the numbers (range-limits,
// cta-adaptive-sync) is demoted to none with them, while displayid survives
// without numbers (it flags an unparsed block, not these numbers). Out-of-field
// source/monitor values are clamped to none/unknown rather than silently
// aliasing another monitor.
unsigned long long mp_vrr_snapshot_pack(double min_hz, double max_hz,
                                        enum mp_edid_vrr_source source,
                                        unsigned monitor);

void mp_vrr_snapshot_unpack(unsigned long long packed, double *min_hz,
                            double *max_hz, enum mp_edid_vrr_source *source,
                            unsigned *monitor);

// The 1-based session index of the identity key, assigning a new slot on
// first sight. The same key always returns the same index for the life of
// the table (a monitor that disappears and reappears with the same device
// path keeps its identity and its blocked state). Returns 0 for an
// empty/NULL key or when the table is full.
unsigned mp_vrr_monitor_identity(struct mp_vrr_monitor_table *table,
                                 const wchar_t *key);

#endif
