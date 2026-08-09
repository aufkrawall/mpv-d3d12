/*
 * Frame generation: per-dispatch GPU profiling.
 *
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

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/common.h"
#include "mpv_talloc.h"

#include "ops.h"
#include "prof.h"
#include "timing.h"

#define FG_PROF_LABEL 72

struct fg_prof_slot {
    pl_timer timer;
    char label[FG_PROF_LABEL];
};

struct fg_prof {
    struct fg_prof_slot *slots;
    int num;                    // issued since fg_prof_begin
    int cap;                    // slots with a live timer
    bool collecting;
};

// One line of the report: several dispatches sharing a label.
struct fg_prof_row {
    const char *label;
    uint64_t ns;
    int calls;
};

void fg_prof_free(struct fg_ops *ops)
{
    struct fg_prof *p = ops->prof;
    if (!p)
        return;
    for (int i = 0; i < p->cap; i++)
        pl_timer_destroy(ops->gpu, &p->slots[i].timer);
    talloc_free(p);
    ops->prof = NULL;
}

void fg_prof_begin(struct fg_ops *ops)
{
    struct fg_prof *p = ops->prof;
    if (!p) {
        p = talloc_zero(ops, struct fg_prof);
        ops->prof = p;
    }
    // Drain whatever a previous, uncollected run left behind. Without this a
    // stale result would be attributed to a dispatch it has nothing to do with.
    for (int i = 0; i < p->cap; i++) {
        while (pl_timer_query(ops->gpu, p->slots[i].timer))
            ;
    }
    p->num = 0;
    p->collecting = true;
}

pl_timer fg_prof_timer(struct fg_ops *ops, const char *fmt, ...)
{
    struct fg_prof *p = ops->prof;
    if (!p || !p->collecting)
        return fg_timing_timer(ops);

    if (p->num == p->cap) {
        MP_TARRAY_GROW(p, p->slots, p->num);
        p->slots[p->cap].timer = pl_timer_create(ops->gpu);
        if (!p->slots[p->cap].timer)
            return NULL;
        p->cap++;
    }
    struct fg_prof_slot *slot = &p->slots[p->num++];

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(slot->label, sizeof(slot->label), fmt, ap);
    va_end(ap);
    return slot->timer;
}

static int row_cmp(const void *a, const void *b)
{
    const struct fg_prof_row *ra = a, *rb = b;
    if (ra->ns != rb->ns)
        return ra->ns < rb->ns ? 1 : -1;   // descending
    return strcmp(ra->label, rb->label);
}

void fg_prof_report(struct fg_ops *ops, const char *what)
{
    struct fg_prof *p = ops->prof;
    if (!p || !p->collecting)
        return;
    p->collecting = false;

    struct fg_prof_row *rows = talloc_array(NULL, struct fg_prof_row, p->num);
    int num_rows = 0;
    uint64_t total = 0;
    int missing = 0;

    for (int i = 0; i < p->num; i++) {
        uint64_t ns = pl_timer_query(ops->gpu, p->slots[i].timer);
        if (!ns) {
            missing++;
            continue;
        }
        total += ns;
        int j = 0;
        for (; j < num_rows; j++) {
            if (strcmp(rows[j].label, p->slots[i].label) == 0)
                break;
        }
        if (j == num_rows) {
            rows[num_rows++] = (struct fg_prof_row) {
                .label = p->slots[i].label,
            };
        }
        rows[j].ns += ns;
        rows[j].calls++;
    }

    qsort(rows, num_rows, sizeof(rows[0]), row_cmp);

    MP_INFO(ops, "frame generation: %s - %d dispatches, %.3f ms total\n",
            what, p->num, total / 1e6);
    if (missing) {
        // A timer reads zero when its dispatch has not retired. Reporting
        // before the work completed is the only way that happens, and silently
        // dropping those would understate the total.
        MP_WARN(ops, "frame generation: %d of %d timers had no result yet; "
                "the numbers below are incomplete\n", missing, p->num);
    }
    for (int i = 0; i < num_rows; i++) {
        MP_INFO(ops, "  %7.3f ms  %5.1f%%  %4d x  %s\n",
                rows[i].ns / 1e6,
                total ? 100.0 * rows[i].ns / total : 0.0,
                rows[i].calls, rows[i].label);
    }
    talloc_free(rows);
}
