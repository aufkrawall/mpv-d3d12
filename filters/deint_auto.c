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

#include "deint_auto.h"

bool mp_deint_filter_needed(int mode, bool interlaced, bool inserted,
                            int progressive_run)
{
    // --deinterlace=yes keeps the filter in the chain unconditionally, =no
    // never inserts one, and any other value behaves like =no.
    if (mode == 1)
        return true;
    if (mode != -1)
        return false;

    // auto: one flagged frame inserts the filter ...
    if (interlaced)
        return true;

    // ... and only a sustained run of unflagged frames releases it again. An
    // already inserted filter is kept while the run is short, so a shot
    // boundary or a single unflagged frame cannot churn the chain; a stream
    // that stays progressive is released after MP_DEINT_AUTO_RELEASE_FRAMES.
    return inserted && progressive_run < MP_DEINT_AUTO_RELEASE_FRAMES;
}
