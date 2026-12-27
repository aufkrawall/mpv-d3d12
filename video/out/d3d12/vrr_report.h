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

#include <dxgi.h>

// Debug builds: 1 records the state of the system once a display follows, and again as
// soon as it does not. Then mpv stops instead of falling back. `d3d12-vrr=auto` only.
#define MP_D3D12_VRR_REPORT 0

struct mp_d3d12_vrr_events;

struct mp_d3d12_vrr_report_info {
    const wchar_t *path;    // file to write
    const char *state;      // what the caller knows, written first
    struct mp_d3d12_vrr_events *events; // written last, may be NULL
    IDXGIOutput *output;    // whose vertical blanks are measured, may be NULL
    const wchar_t *message; // shown once the file is complete, may be NULL
    void (*done)(void *ctx); // called on the thread of the report after that, or NULL
    void *done_ctx;
};

// Writes a report in another thread, which takes about a second. It contains names of
// processes and window classes, but no window titles, paths or command lines.
struct mp_d3d12_vrr_report;

struct mp_d3d12_vrr_report *mp_d3d12_vrr_report_start(
    const struct mp_d3d12_vrr_report_info *info);

// Whether it is still being written, or the message is shown.
bool mp_d3d12_vrr_report_running(struct mp_d3d12_vrr_report *r);

// Waits until it is complete (and the message was closed).
void mp_d3d12_vrr_report_destroy(struct mp_d3d12_vrr_report *r);
