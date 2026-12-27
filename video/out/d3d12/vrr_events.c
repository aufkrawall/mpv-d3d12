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

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <windows.h>

#include "vrr_events.h"

#define MAX_EVENTS 256
#define MAX_FILE_SIZE (1 << 20)
#define WM_FLUSH WM_APP

struct event {
    int64_t qpc;
    SYSTEMTIME time;
    char text[200];
};

struct mp_d3d12_vrr_events {
    HANDLE thread, ready;
    DWORD thread_id;
    wchar_t *path;
    CRITICAL_SECTION lock;
    // --- Protected by lock
    struct event events[MAX_EVENTS];
    uint64_t num;
    // --- Thread only
    uint64_t num_written;
    HWND foreground;
};

// The callback has no parameter for it
static _Thread_local struct mp_d3d12_vrr_events *current;

static void add_event(struct mp_d3d12_vrr_events *ev, const char *text)
{
    EnterCriticalSection(&ev->lock);
    struct event *e = &ev->events[ev->num++ % MAX_EVENTS];
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    e->qpc = now.QuadPart;
    GetLocalTime(&e->time);
    snprintf(e->text, sizeof(e->text), "%s", text);
    LeaveCriticalSection(&ev->lock);
}

static void flush_events(struct mp_d3d12_vrr_events *ev)
{
    FILE *f = NULL;
    while (1) {
        EnterCriticalSection(&ev->lock);
        if (ev->num > ev->num_written + MAX_EVENTS)
            ev->num_written = ev->num - MAX_EVENTS;
        bool more = ev->num_written < ev->num;
        struct event e = ev->events[ev->num_written % MAX_EVENTS];
        LeaveCriticalSection(&ev->lock);
        if (!more)
            break;
        if (!f) {
            f = _wfopen(ev->path, L"ab");
            if (f && !fseek(f, 0, SEEK_END) && ftell(f) > MAX_FILE_SIZE) {
                fclose(f);
                f = _wfopen(ev->path, L"wb");
            }
            if (!f)
                break;
        }
        fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d.%03d [%lu] %s\r\n", e.time.wYear,
                e.time.wMonth, e.time.wDay, e.time.wHour, e.time.wMinute,
                e.time.wSecond, e.time.wMilliseconds, GetCurrentProcessId(), e.text);
        ev->num_written++;
    }
    if (f)
        fclose(f);
}

static void add_foreground(struct mp_d3d12_vrr_events *ev, HWND w)
{
    char text[200];
    if (!w) {
        add_event(ev, "foreground: none");
        return;
    }
    DWORD pid = 0;
    wchar_t cls[64] = L"", path[1024] = L"?";
    GetWindowThreadProcessId(w, &pid);
    GetClassNameW(w, cls, 64);
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) {
        DWORD size = 1024;
        if (!QueryFullProcessImageNameW(h, 0, path, &size))
            wcscpy(path, L"?");
        CloseHandle(h);
    }
    wchar_t *name = wcsrchr(path, L'\\');
    snprintf(text, sizeof(text), "foreground: %ls (%lu) class=%ls%s",
             name ? name + 1 : path, pid, cls,
             pid == GetCurrentProcessId() ? ", this mpv" : "");
    add_event(ev, text);
}

static void CALLBACK foreground_changed(HWINEVENTHOOK hook, DWORD event, HWND w,
                                        LONG object, LONG child, DWORD thread, DWORD time)
{
    add_foreground(current, w);
    flush_events(current);
}

static DWORD WINAPI events_thread(void *arg)
{
    struct mp_d3d12_vrr_events *ev = arg;
    current = ev;
    MSG msg;
    PeekMessageW(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE); // creates the queue
    HWINEVENTHOOK hook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                                         NULL, foreground_changed, 0, 0,
                                         WINEVENT_OUTOFCONTEXT);
    add_event(ev, hook ? "start" : "start, focus changes can't be recorded");
    add_foreground(ev, GetForegroundWindow());
    flush_events(ev);
    SetEvent(ev->ready);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!msg.hwnd && msg.message == WM_FLUSH)
            flush_events(ev);
        DispatchMessageW(&msg);
    }
    if (hook)
        UnhookWinEvent(hook);
    add_event(ev, "end");
    flush_events(ev);
    return 0;
}

struct mp_d3d12_vrr_events *mp_d3d12_vrr_events_create(const wchar_t *path)
{
    struct mp_d3d12_vrr_events *ev = calloc(1, sizeof(*ev));
    if (!ev)
        return NULL;
    InitializeCriticalSection(&ev->lock);
    ev->path = _wcsdup(path);
    ev->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ev->path && ev->ready)
        ev->thread = CreateThread(NULL, 0, events_thread, ev, 0, &ev->thread_id);
    if (!ev->thread) {
        mp_d3d12_vrr_events_destroy(ev);
        return NULL;
    }
    WaitForSingleObject(ev->ready, INFINITE);
    return ev;
}

void mp_d3d12_vrr_events_destroy(struct mp_d3d12_vrr_events *ev)
{
    if (!ev)
        return;
    if (ev->thread) {
        PostThreadMessageW(ev->thread_id, WM_QUIT, 0, 0);
        WaitForSingleObject(ev->thread, INFINITE);
        CloseHandle(ev->thread);
    }
    if (ev->ready)
        CloseHandle(ev->ready);
    DeleteCriticalSection(&ev->lock);
    free(ev->path);
    free(ev);
}

void mp_d3d12_vrr_events_add(struct mp_d3d12_vrr_events *ev, const char *text)
{
    if (!ev)
        return;
    add_event(ev, text);
    PostThreadMessageW(ev->thread_id, WM_FLUSH, 0, 0);
}

void mp_d3d12_vrr_events_write(struct mp_d3d12_vrr_events *ev, FILE *f, int64_t start)
{
    if (!ev)
        return;
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    EnterCriticalSection(&ev->lock);
    for (uint64_t i = ev->num > MAX_EVENTS ? ev->num - MAX_EVENTS : 0; i < ev->num; i++) {
        struct event *e = &ev->events[i % MAX_EVENTS];
        fprintf(f, "%.1f %s\n", (e->qpc - start) * 1e3 / freq.QuadPart, e->text);
    }
    LeaveCriticalSection(&ev->lock);
}
