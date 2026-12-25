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

#include "paused_refresh.h"

int64_t mp_paused_refresh_wait(int64_t now, int64_t last_draw, int64_t vsync)
{
    int64_t next = last_draw + (vsync > 1 ? vsync / 2 : 0);
    return next > now ? next : 0;
}

bool mp_paused_refresh_drawn(struct mp_paused_refresh *pr, int64_t start)
{
    if (!pr->presents++)
        pr->first = start;
    pr->last = start;
    return pr->presents == MP_PAUSED_REFRESH_REPORT;
}

double mp_paused_refresh_rate(const struct mp_paused_refresh *pr)
{
    if (pr->presents < 2 || pr->last <= pr->first)
        return 0;
    return (pr->presents - 1) * 1e9 / (pr->last - pr->first);
}
