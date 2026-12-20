/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation; either version 2.1 of the License, or
 * (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <stdbool.h>

// --deinterlace=auto insertion/release hysteresis.
//
// Insertion is immediate: one decoder-flagged interlaced frame is enough, so a
// stream that switches into interlaced content is deinterlaced from that frame
// on. Release is hysteretic: the filter only leaves the chain after this many
// consecutive frames without MP_IMGFIELD_INTERLACED. A single misflagged frame
// or one progressive shot inside an interlaced programme would otherwise tear
// the filter down and rebuild it - a chain drain plus a fresh deinterlacer
// setup - and, worse, a stream that never flags again would keep paying the
// field-rate output and reference retention long after it stopped being
// interlaced. 120 frames is ~4 s at 30 fps and ~2 s at 60 fps.
//
// Only distinct newly consumed input frames advance the run; a frame held while
// a subfilter drains or output is backpressured is not counted again. Switching
// from forced yes to auto preserves the run already observed: an established
// 120-frame progressive history releases immediately, while a shorter history
// releases after the remaining frames. Other mode changes and resets start a
// fresh window.
#define MP_DEINT_AUTO_RELEASE_FRAMES 120

// Should the deinterlacer be in the chain for the frame just read?
//
// `mode` is the --deinterlace value (1 = yes, 0 = no, -1 = auto), `interlaced`
// whether the frame carries MP_IMGFIELD_INTERLACED, `inserted` whether the
// filter is logically in the chain (including one currently draining), and
// `progressive_run` the number of consecutive unflagged input frames since the
// last flagged one.
bool mp_deint_filter_needed(int mode, bool interlaced, bool inserted,
                            int progressive_run);
