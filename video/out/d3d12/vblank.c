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

#include <windows.h>
#include <avrt.h>

#include "common/common.h"
#include "osdep/threads.h"
#include "osdep/windows_utils.h"

#include "vblank.h"
#include "vrr.h"

// A wait that returns much faster than any display refreshes did not wait. This
// happens if the display is off.
#define MIN_INTERVAL_S 0.0005
#define MAX_FAILURES 20

struct mp_d3d12_vblank {
    mp_thread thread;
    mp_mutex lock;
    mp_cond wakeup;
    // --- Protected by lock
    bool quit;
    IDXGIOutput *output;
    unsigned generation; // incremented by each change of the output
    bool failed;
    double rate;
};

static MP_THREAD_VOID vblank_thread(void *arg)
{
    struct mp_d3d12_vblank *v = arg;
    mp_thread_set_name("d3d12/vblank");
    // Like the thread that presents, or this would measure how busy the machine is.
    HANDLE task = AvSetMmThreadCharacteristicsW(L"Playback", &(DWORD){0});

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    struct mp_d3d12_vrr_intervals iv = {0};
    unsigned generation = 0;
    int64_t last = 0;
    int failures = 0;

    mp_mutex_lock(&v->lock);
    while (!v->quit) {
        if (generation != v->generation) {
            generation = v->generation;
            iv = (struct mp_d3d12_vrr_intervals){0};
            last = 0;
            failures = 0;
        }
        if (!v->output || v->failed) {
            mp_cond_wait(&v->wakeup, &v->lock);
            continue;
        }
        IDXGIOutput *output = v->output;
        IDXGIOutput_AddRef(output);
        mp_mutex_unlock(&v->lock);

        HRESULT hr = IDXGIOutput_WaitForVBlank(output);
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        IDXGIOutput_Release(output);

        mp_mutex_lock(&v->lock);
        if (generation != v->generation)
            continue;
        double interval = last ? (double) (now.QuadPart - last) / freq.QuadPart : 0;
        bool first = !last;
        last = now.QuadPart;
        if (FAILED(hr) || (!first && interval < MIN_INTERVAL_S)) {
            v->failed = FAILED(hr) || ++failures >= MAX_FAILURES;
            continue;
        }
        if (first)
            continue;
        failures = 0;
        double rate = mp_d3d12_vrr_intervals_add(&iv, interval);
        if (rate > 0)
            v->rate = rate;
    }
    mp_mutex_unlock(&v->lock);

    if (task)
        AvRevertMmThreadCharacteristics(task);
    MP_THREAD_RETURN();
}

struct mp_d3d12_vblank *mp_d3d12_vblank_create(void)
{
    struct mp_d3d12_vblank *v = talloc_zero(NULL, struct mp_d3d12_vblank);
    mp_mutex_init(&v->lock);
    mp_cond_init(&v->wakeup);
    if (mp_thread_create(&v->thread, vblank_thread, v)) {
        mp_cond_destroy(&v->wakeup);
        mp_mutex_destroy(&v->lock);
        talloc_free(v);
        return NULL;
    }
    return v;
}

void mp_d3d12_vblank_destroy(struct mp_d3d12_vblank *v)
{
    if (!v)
        return;
    mp_mutex_lock(&v->lock);
    v->quit = true;
    mp_cond_signal(&v->wakeup);
    mp_mutex_unlock(&v->lock);
    mp_thread_join(v->thread);
    SAFE_RELEASE(v->output);
    mp_cond_destroy(&v->wakeup);
    mp_mutex_destroy(&v->lock);
    talloc_free(v);
}

void mp_d3d12_vblank_set_output(struct mp_d3d12_vblank *v, IDXGIOutput *output)
{
    if (!v)
        return;
    if (output)
        IDXGIOutput_AddRef(output);
    mp_mutex_lock(&v->lock);
    IDXGIOutput *old = v->output;
    v->output = output;
    v->generation++;
    v->failed = false;
    v->rate = 0;
    mp_cond_signal(&v->wakeup);
    mp_mutex_unlock(&v->lock);
    SAFE_RELEASE(old);
}

bool mp_d3d12_vblank_running(struct mp_d3d12_vblank *v)
{
    if (!v)
        return false;
    mp_mutex_lock(&v->lock);
    bool running = v->output && !v->failed;
    mp_mutex_unlock(&v->lock);
    return running;
}

double mp_d3d12_vblank_poll(struct mp_d3d12_vblank *v)
{
    if (!v)
        return 0;
    mp_mutex_lock(&v->lock);
    double rate = v->rate;
    v->rate = 0;
    mp_mutex_unlock(&v->lock);
    return rate;
}
