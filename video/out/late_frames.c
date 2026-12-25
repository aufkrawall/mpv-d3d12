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

#include <math.h>

#include "common/common.h"
#include "late_frames.h"

static struct mp_late_frames_present *get_present(struct mp_late_frames *lf,
                                                  int age)
{
    return &lf->presents[(lf->num_presents - 1 - age) % MP_LATE_FRAMES_PRESENTS];
}

// The median, or the last one until there are enough.
static int64_t get_cost(const struct mp_late_frames *lf, int64_t def)
{
    const int64_t *c = lf->costs;
    if (!lf->num_costs)
        return def;
    if (lf->num_costs < MP_LATE_FRAMES_COSTS)
        return c[lf->num_costs - 1];
    return MPMAX(MPMIN(c[0], c[1]), MPMIN(MPMAX(c[0], c[1]), c[2]));
}

// Number of refreshes missed by something that is ready `late` after the first.
static int missed_vsyncs(double late, double vsync, bool paced)
{
    // A paced present can become visible at any time. If it is just a bit late
    // this beats waiting for the next refresh. A queued one can not, and needs
    // to be there slightly before the refresh.
    double n = paced ? floor(late / vsync + 0.35) : ceil(late / vsync + 0.05);
    return MPCLAMP(n, 0, 10000);
}

void mp_late_frames_reset(struct mp_late_frames *lf)
{
    lf->num_presents = 0;
    lf->next = (struct mp_late_frames_present) {0};
    lf->history = 0;
    lf->history_start = 0;
    lf->late = lf->idle = false;
    lf->last_done = lf->calm_since = 0;
}

void mp_late_frames_resized(struct mp_late_frames *lf)
{
    mp_late_frames_reset(lf);
    lf->num_costs = 0;
    lf->exit_time = 0;
    if (lf->active)
        lf->exit_delay = MP_LATE_FRAMES_EXIT_NS;
}

// Without waiting: which pictures were still being rendered when they were due?
static void check_late(struct mp_late_frames *lf,
                       const struct mp_late_frames_fns *fns, int64_t now,
                       double vsync)
{
    int num = MPMIN(lf->num_presents, MP_LATE_FRAMES_PRESENTS);
    lf->idle = lf->idle || fns->idle(fns->priv);
    for (int age = num - 1; age >= 0; age--) {
        struct mp_late_frames_present *p = get_present(lf, age);
        if (p->checked || !p->display_time)
            continue;
        if (now < p->display_time + vsync / 4)
            break;
        p->checked = true;
        if (p->first) {
            lf->history = lf->history << 1 | (lf->late && !lf->idle);
            lf->late = lf->idle = false;
        }
        if (p->changed && !fns->frame_done(fns->priv, age, 0))
            lf->late = true;
    }
}

static void update_mode(struct mp_late_frames *lf, int64_t now,
                        const struct mp_late_frames_draw *draw)
{
    if (!lf->active) {
        if (!lf->history_start)
            lf->history_start = now;
        if (now - lf->history_start < MP_LATE_FRAMES_GRACE_NS)
            return;
        int late = 0;
        for (int n = 0; n < 8; n++)
            late += (lf->history >> n) & 1;
        if (late < MP_LATE_FRAMES_ENTER)
            return;
        bool relapse = lf->exit_time &&
                       now - lf->exit_time < MP_LATE_FRAMES_RELAPSE_NS;
        lf->exit_delay = relapse
            ? MPMIN(lf->exit_delay * 2, MP_LATE_FRAMES_EXIT_MAX_NS)
            : MP_LATE_FRAMES_EXIT_NS;
        lf->active = true;
        lf->history = 0;
        lf->last_done = lf->calm_since = 0;
        lf->num_costs = 0;
        // Everything queued so far has to be finished before it can work, but
        // says nothing about the time for a single frame.
        *get_present(lf, 0) = (struct mp_late_frames_present) {
            .display_time = get_present(lf, 0)->display_time,
        };
        return;
    }

    if (draw->duration <= 0)
        return;
    if (get_cost(lf, draw->duration) > MP_LATE_FRAMES_EXIT_LOAD * draw->duration) {
        lf->calm_since = 0;
    } else if (!lf->calm_since) {
        lf->calm_since = now;
    } else if (now - lf->calm_since >= lf->exit_delay) {
        lf->active = false;
        lf->exit_time = now;
        lf->history = 0;
    }
}

// Wait for the last picture, and learn from it.
static void wait_done(struct mp_late_frames *lf,
                      const struct mp_late_frames_fns *fns,
                      struct mp_late_frames_present *p, int64_t timeout)
{
    if (p->checked)
        return;

    bool waited = !fns->frame_done(fns->priv, 0, 0);
    if (waited && !fns->frame_done(fns->priv, 0, timeout))
        return;
    p->checked = true;
    int64_t done = fns->now(fns->priv);
    int64_t cost = done - MPMAX(p->start, lf->last_done);
    lf->last_done = done;
    if (!p->start)
        return;
    // If there was nothing to wait for this is only an upper limit.
    if (waited || !lf->num_costs || cost < get_cost(lf, 0))
        lf->costs[lf->num_costs++ % MP_LATE_FRAMES_COSTS] = MPMAX(cost, 0);
}

// The timeout only matters if the device hangs.
static void wait_last(struct mp_late_frames *lf,
                      const struct mp_late_frames_fns *fns)
{
    if (lf->num_presents)
        wait_done(lf, fns, get_present(lf, 0), INT64_C(1000000000));
}

int mp_late_frames_plan(struct mp_late_frames *lf,
                        const struct mp_late_frames_fns *fns,
                        const struct mp_late_frames_draw *draw)
{
    if (!isfinite(draw->vsync) || draw->vsync <= 0)
        return 0;

    // The present of the next frame is held back until it is due. No need to wait
    // for the GPU here, so that the player can get that frame ready meanwhile.
    if (lf->active && !draw->first)
        return draw->num_vsyncs;

    int64_t now = fns->now(fns->priv);
    if (lf->active) {
        wait_last(lf, fns);
        now = fns->now(fns->priv);
    } else {
        check_late(lf, fns, now, draw->vsync);
    }
    update_mode(lf, now, draw);

    int skip = 0;
    if (lf->active && !draw->first) {
        return draw->num_vsyncs;
    } else if (lf->active && lf->num_presents) {
        wait_last(lf, fns); // if the mode has just changed
        now = fns->now(fns->priv);

        const struct mp_late_frames_present *last = get_present(lf, 0);
        int64_t cost = get_cost(lf, draw->duration);
        int64_t ready = now + lf->record_time + cost;
        skip = missed_vsyncs(ready - draw->display_time, draw->vsync, draw->paced);

        // The last picture may have become visible later than planned, too.
        if (last->display_time) {
            int late = missed_vsyncs(lf->last_done - last->display_time,
                                     draw->vsync, draw->paced);
            double next = last->display_time + (late + 1) * draw->vsync;
            double min_skip = MPCLAMP((next - draw->display_time) / draw->vsync,
                                      0.0, 10000.0);
            skip = MPMAX(skip, (int) llrint(min_skip));
        }

        int max = draw->num_vsyncs;
        if (!draw->can_drop || now - lf->last_done >
                               MPMAX(MP_LATE_FRAMES_MAX_GAP_NS, 3 * cost))
            max -= 1;
        skip = MPCLAMP(skip, 0, max);
    }

    lf->planned_at = now;
    lf->max_block = 2 * draw->vsync;
    lf->next = (struct mp_late_frames_present) {
        .display_time = draw->display_time + skip * draw->vsync,
        .first = draw->first,
        .changed = draw->first || draw->interpolated,
    };
    if (skip >= draw->num_vsyncs)
        lf->next = (struct mp_late_frames_present) {0}; // nothing will be drawn
    // Queued presents have to arrive after the previous refresh.
    double lead = draw->paced ? 0 : 1 - MP_LATE_FRAMES_REFRESH_MARGIN;
    lf->present_at = lf->next.display_time - lead * draw->vsync;
    return skip;
}

void mp_late_frames_acquired(struct mp_late_frames *lf,
                             const struct mp_late_frames_fns *fns)
{
    if (lf->active || !lf->next.display_time)
        return;
    // Normally the queue takes a new present at each refresh. If not, the display
    // is waiting for the GPU. By now it may have run out of work, but only because
    // of this.
    if (fns->now(fns->priv) - lf->planned_at > lf->max_block) {
        lf->late = true;
    } else {
        lf->idle = lf->idle || fns->idle(fns->priv);
    }
}

void mp_late_frames_submitted(struct mp_late_frames *lf, int64_t now)
{
    if (!lf->next.display_time)
        return;
    // Limited, because it may include waiting for a free buffer.
    lf->record_time = MPCLAMP(now - lf->planned_at, 0, INT64_C(2000000));
    lf->next.start = now;
}

void mp_late_frames_finish(struct mp_late_frames *lf,
                           const struct mp_late_frames_fns *fns)
{
    if (!lf->next.display_time || !lf->active)
        return;
    // Waiting for the GPU is only accurate to about a millisecond.
    int64_t left = lf->present_at - fns->now(fns->priv) - INT64_C(1500000);
    if (left > 0)
        wait_done(lf, fns, &lf->next, left);
}

void mp_late_frames_presented(struct mp_late_frames *lf)
{
    lf->num_presents++;
    *get_present(lf, 0) = lf->next;
    lf->next = (struct mp_late_frames_present) {0};
}

int64_t mp_late_frames_cost(const struct mp_late_frames *lf)
{
    return get_cost(lf, 0);
}

void mp_late_frames_missed(struct mp_late_frames *lf)
{
    lf->late = true;
}
