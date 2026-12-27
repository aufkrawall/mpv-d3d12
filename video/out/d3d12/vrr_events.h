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

#include <stdint.h>
#include <stdio.h>

// Used by debug builds only, see MP_D3D12_VRR_REPORT.
//
// Records which program has the focus, and what the caller adds, with the time. Focus
// changes are reported by Windows, so that short ones are not missed. Everything is
// also appended to a file: names of programs and window classes, but no window titles.
struct mp_d3d12_vrr_events;

struct mp_d3d12_vrr_events *mp_d3d12_vrr_events_create(const wchar_t *path);
void mp_d3d12_vrr_events_destroy(struct mp_d3d12_vrr_events *ev);

// Does not wait for the file.
void mp_d3d12_vrr_events_add(struct mp_d3d12_vrr_events *ev, const char *text);

// Write the latest events, with the time in ms relative to `start` (QPC).
void mp_d3d12_vrr_events_write(struct mp_d3d12_vrr_events *ev, FILE *f, int64_t start);
