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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <windows.h>
#include <dwmapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <tlhelp32.h>

#include "vrr_events.h"
#include "vrr_report.h"

#define MAX_PROCS 2048
#define MAX_BLANKS 512
#define MEASURE_S 1

struct proc {
    DWORD pid;
    wchar_t name[64];
    uint64_t cpu; // 100 ns
    double gpu;   // percent, sum of all engines
};

struct mp_d3d12_vrr_report {
    HANDLE thread;
    wchar_t *path, *message;
    char *state;
    IDXGIOutput *output;
    struct mp_d3d12_vrr_events *events;
    int64_t start; // QPC
    void (*done)(void *ctx);
    void *done_ctx;
    FILE *f;
    struct proc before[MAX_PROCS], after[MAX_PROCS];
    int num_before, num_after;
};

static int get_procs(struct proc *procs)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return 0;
    int num = 0;
    PROCESSENTRY32W e = {.dwSize = sizeof(e)};
    for (BOOL ok = Process32FirstW(snap, &e); ok && num < MAX_PROCS;
         ok = Process32NextW(snap, &e))
    {
        struct proc *p = &procs[num++];
        *p = (struct proc){.pid = e.th32ProcessID};
        lstrcpynW(p->name, e.szExeFile, 64);
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p->pid);
        FILETIME created, exited, kernel, user;
        if (h && GetProcessTimes(h, &created, &exited, &kernel, &user)) {
            p->cpu = ((uint64_t) kernel.dwHighDateTime << 32 | kernel.dwLowDateTime) +
                     ((uint64_t) user.dwHighDateTime << 32 | user.dwLowDateTime);
        }
        if (h)
            CloseHandle(h);
    }
    CloseHandle(snap);
    return num;
}

static struct proc *find_proc(struct proc *procs, int num, DWORD pid)
{
    for (int i = 0; i < num; i++) {
        if (procs[i].pid == pid)
            return &procs[i];
    }
    return NULL;
}

// Loaded at runtime, as only this debug feature needs it.
struct gpu_usage {
    HMODULE dll;
    PDH_HQUERY query;
    PDH_HCOUNTER counter;
    PDH_STATUS (WINAPI *open)(LPCWSTR, DWORD_PTR, PDH_HQUERY *);
    PDH_STATUS (WINAPI *add)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER *);
    PDH_STATUS (WINAPI *collect)(PDH_HQUERY);
    PDH_STATUS (WINAPI *get)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD,
                             PPDH_FMT_COUNTERVALUE_ITEM_W);
    PDH_STATUS (WINAPI *close)(PDH_HQUERY);
};

static bool gpu_usage_start(struct gpu_usage *g)
{
    g->dll = LoadLibraryExW(L"pdh.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!g->dll)
        return false;
    g->open = (void *) GetProcAddress(g->dll, "PdhOpenQueryW");
    g->add = (void *) GetProcAddress(g->dll, "PdhAddEnglishCounterW");
    g->collect = (void *) GetProcAddress(g->dll, "PdhCollectQueryData");
    g->get = (void *) GetProcAddress(g->dll, "PdhGetFormattedCounterArrayW");
    g->close = (void *) GetProcAddress(g->dll, "PdhCloseQuery");
    return g->open && g->add && g->collect && g->get && g->close &&
           !g->open(NULL, 0, &g->query) &&
           !g->add(g->query, L"\\GPU Engine(*)\\Utilization Percentage", 0,
                   &g->counter) &&
           !g->collect(g->query);
}

static bool gpu_usage_finish(struct gpu_usage *g, struct proc *procs, int num)
{
    DWORD size = 0, count = 0;
    if (g->collect(g->query) ||
        g->get(g->counter, PDH_FMT_DOUBLE, &size, &count, NULL) !=
            (PDH_STATUS) PDH_MORE_DATA)
        return false;
    PDH_FMT_COUNTERVALUE_ITEM_W *items = malloc(size);
    bool ok = items && !g->get(g->counter, PDH_FMT_DOUBLE, &size, &count, items);
    for (DWORD i = 0; ok && i < count; i++) {
        unsigned long pid;
        if (items[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA &&
            items[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA)
            continue;
        if (swscanf(items[i].szName, L"pid_%lu_", &pid) != 1)
            continue;
        struct proc *p = find_proc(procs, num, pid);
        if (p)
            p->gpu += items[i].FmtValue.doubleValue;
    }
    free(items);
    return ok;
}

static void gpu_usage_close(struct gpu_usage *g)
{
    if (g->query)
        g->close(g->query);
    if (g->dll)
        FreeLibrary(g->dll);
}

static void write_dwm(struct mp_d3d12_vrr_report *r, const char *when)
{
    DWM_TIMING_INFO t = {.cbSize = sizeof(t)};
    HRESULT hr = DwmGetCompositionTimingInfo(NULL, &t);
    if (FAILED(hr)) {
        fprintf(r->f, "dwm %s: failed 0x%08lx\n", when, (unsigned long) hr);
        return;
    }
    fprintf(r->f, "dwm %s: refresh rate %u/%u, compose rate %u/%u, refresh %llu, "
            "frame %llu, dx refresh %u, dx present %u\n", when,
            t.rateRefresh.uiNumerator, t.rateRefresh.uiDenominator,
            t.rateCompose.uiNumerator, t.rateCompose.uiDenominator,
            (unsigned long long) t.cRefresh, (unsigned long long) t.cFrame,
            t.cDXRefresh, t.cDXPresent);
}

static int compare_float(const void *a, const void *b)
{
    float x = *(const float *) a, y = *(const float *) b;
    return (x > y) - (x < y);
}

// Also is the time that the usage of the processors is measured for.
static void measure_blanks(struct mp_d3d12_vrr_report *r)
{
    mp_d3d12_vrr_events_add(r->events, "report: measuring vertical blanks");
    float ms[MAX_BLANKS];
    int num = 0;
    HRESULT hr = E_FAIL;
    LARGE_INTEGER freq, start, last, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    last = start;
    if (r->output)
        hr = IDXGIOutput_WaitForVBlank(r->output);
    QueryPerformanceCounter(&last);
    while (SUCCEEDED(hr) && num < MAX_BLANKS &&
           last.QuadPart - start.QuadPart < MEASURE_S * freq.QuadPart)
    {
        hr = IDXGIOutput_WaitForVBlank(r->output);
        QueryPerformanceCounter(&now);
        ms[num++] = (now.QuadPart - last.QuadPart) * 1e3 / freq.QuadPart;
        last = now;
    }
    if (FAILED(hr) || num < 2) {
        fprintf(r->f, "not measured: 0x%08lx\n", (unsigned long) hr);
        Sleep(MEASURE_S * 1000);
        return;
    }
    fprintf(r->f, "intervals in ms:");
    for (int i = 0; i < num; i++)
        fprintf(r->f, " %.2f", ms[i]);
    qsort(ms, num, sizeof(ms[0]), compare_float);
    fprintf(r->f, "\ncount %d, p5 %.3f, p50 %.3f, p95 %.3f\n", num, ms[num / 20],
            ms[num / 2], ms[num * 19 / 20]);
}

static void write_displays(struct mp_d3d12_vrr_report *r)
{
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm))
        return;
    DISPLAYCONFIG_PATH_INFO *paths = calloc(np + 1, sizeof(*paths));
    DISPLAYCONFIG_MODE_INFO *modes = calloc(nm + 1, sizeof(*modes));
    if (paths && modes &&
        !QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths, &nm, modes, NULL))
    {
        for (UINT32 i = 0; i < np; i++) {
            DISPLAYCONFIG_PATH_TARGET_INFO *t = &paths[i].targetInfo;
            fprintf(r->f, "path %u: refresh %u/%u, scaling %d, technology %d, "
                    "status 0x%x, flags 0x%x\n", i, t->refreshRate.Numerator,
                    t->refreshRate.Denominator, t->scaling, t->outputTechnology,
                    t->statusFlags, paths[i].flags);
        }
        for (UINT32 i = 0; i < nm; i++) {
            if (modes[i].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
                continue;
            DISPLAYCONFIG_VIDEO_SIGNAL_INFO *s =
                &modes[i].targetMode.targetVideoSignalInfo;
            fprintf(r->f, "signal: vsync %u/%u, active %ux%u, total %ux%u\n",
                    s->vSyncFreq.Numerator, s->vSyncFreq.Denominator,
                    s->activeSize.cx, s->activeSize.cy, s->totalSize.cx,
                    s->totalSize.cy);
        }
    }
    free(paths);
    free(modes);
}

static void write_settings(struct mp_d3d12_vrr_report *r)
{
    wchar_t text[256];
    DWORD size = sizeof(text);
    if (!RegGetValueW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\DirectX\\UserGpuPreferences",
                      L"DirectXUserGlobalSettings", RRF_RT_REG_SZ, NULL, text, &size))
        fprintf(r->f, "DirectXUserGlobalSettings: %ls\n", text);
    static const wchar_t *const dwm[] = {L"OverlayTestMode", L"OverlayMinFPS",
                                         L"ForceEffectMode"};
    for (int i = 0; i < 3; i++) {
        DWORD value;
        size = sizeof(value);
        if (!RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\Dwm",
                          dwm[i], RRF_RT_REG_DWORD, NULL, &value, &size))
            fprintf(r->f, "Dwm %ls: %lu\n", dwm[i], value);
    }
    SYSTEM_POWER_STATUS power;
    if (GetSystemPowerStatus(&power)) {
        fprintf(r->f, "power: ac %d, saver %d\n", power.ACLineStatus,
                power.SystemStatusFlag);
    }
}

static BOOL CALLBACK write_window(HWND w, LPARAM param)
{
    struct mp_d3d12_vrr_report *r = (void *) param;
    RECT rc;
    if (!IsWindowVisible(w) || IsIconic(w) || !GetWindowRect(w, &rc))
        return TRUE;
    DWORD pid = 0, cloaked = 0, affinity = 0, key_flags = 0;
    BYTE alpha = 255;
    wchar_t cls[80] = L"";
    GetWindowThreadProcessId(w, &pid);
    GetClassNameW(w, cls, 80);
    DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    GetWindowDisplayAffinity(w, &affinity);
    GetLayeredWindowAttributes(w, NULL, &alpha, &key_flags);
    struct proc *p = find_proc(r->before, r->num_before, pid);
    fprintf(r->f, "%s%ls (%lu) class=%ls rect=%ld,%ld-%ld,%ld style=%08lx ex=%08lx "
            "cloaked=%lu alpha=%d affinity=%lu\n",
            w == GetForegroundWindow() ? "* " : "  ", p ? p->name : L"?", pid, cls,
            rc.left, rc.top, rc.right, rc.bottom,
            (unsigned long) GetWindowLongPtrW(w, GWL_STYLE),
            (unsigned long) GetWindowLongPtrW(w, GWL_EXSTYLE), cloaked, alpha,
            affinity);
    return TRUE;
}

static int compare_proc(const void *a, const void *b)
{
    const struct proc *x = a, *y = b;
    if (x->cpu != y->cpu)
        return x->cpu < y->cpu ? 1 : -1;
    return (x->gpu < y->gpu) - (x->gpu > y->gpu);
}

static void write_procs(struct mp_d3d12_vrr_report *r, bool have_gpu)
{
    for (int i = 0; i < r->num_after; i++) {
        struct proc *p = &r->after[i];
        struct proc *old = find_proc(r->before, r->num_before, p->pid);
        p->cpu = old && p->cpu >= old->cpu ? p->cpu - old->cpu : 0;
    }
    qsort(r->after, r->num_after, sizeof(r->after[0]), compare_proc);
    fprintf(r->f, "cpu: percent of one processor of %lu; gpu: %s\n",
            GetActiveProcessorCount(ALL_PROCESSOR_GROUPS),
            have_gpu ? "percent, sum of all engines" : "not available");
    int idle = 0;
    for (int i = 0; i < r->num_after; i++) {
        struct proc *p = &r->after[i];
        double cpu = p->cpu / (1e5 * MEASURE_S);
        if (!p->pid)
            continue;
        if (cpu >= 0.1 || p->gpu >= 0.1) {
            fprintf(r->f, "%6.1f %6.1f  %ls (%lu)\n", cpu, p->gpu, p->name, p->pid);
        } else {
            fprintf(r->f, "%s%ls", idle++ ? ", " : "idle: ", p->name);
        }
    }
    fprintf(r->f, "\n");
}

static DWORD WINAPI report_thread(void *arg)
{
    struct mp_d3d12_vrr_report *r = arg;
    r->f = _wfopen(r->path, L"wb");
    if (r->f) {
        fprintf(r->f, "[state]\n%s\n", r->state);
        fflush(r->f);
        r->num_before = get_procs(r->before);
        fprintf(r->f, "\n[windows, front to back, * has the focus]\n");
        EnumWindows(write_window, (LPARAM) r);
        fprintf(r->f, "\n[vertical blanks]\n");
        struct gpu_usage gpu = {0};
        bool have_gpu = gpu_usage_start(&gpu);
        write_dwm(r, "before");
        measure_blanks(r);
        mp_d3d12_vrr_events_add(r->events, "report: measured");
        write_dwm(r, "after");
        r->num_after = get_procs(r->after);
        have_gpu = have_gpu && gpu_usage_finish(&gpu, r->after, r->num_after);
        gpu_usage_close(&gpu);
        fprintf(r->f, "\n[processes]\n");
        write_procs(r, have_gpu);
        fprintf(r->f, "\n[displays]\n");
        write_displays(r);
        fprintf(r->f, "\n[settings]\n");
        write_settings(r);
        fprintf(r->f, "\n[events, ms since the start of the report]\n");
        mp_d3d12_vrr_events_write(r->events, r->f, r->start);
        fprintf(r->f, "\n[end]\n");
        fclose(r->f);
    }
    if (r->message) {
        MessageBoxW(NULL, r->message, L"mpv",
                    MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    }
    if (r->done)
        r->done(r->done_ctx);
    return 0;
}

static void report_free(struct mp_d3d12_vrr_report *r)
{
    if (r->output)
        IDXGIOutput_Release(r->output);
    free(r->path);
    free(r->message);
    free(r->state);
    free(r);
}

struct mp_d3d12_vrr_report *mp_d3d12_vrr_report_start(
    const struct mp_d3d12_vrr_report_info *info)
{
    struct mp_d3d12_vrr_report *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->path = _wcsdup(info->path);
    r->state = _strdup(info->state);
    r->message = info->message ? _wcsdup(info->message) : NULL;
    r->done = info->done;
    r->done_ctx = info->done_ctx;
    r->events = info->events;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    r->start = now.QuadPart;
    r->output = info->output;
    if (r->output)
        IDXGIOutput_AddRef(r->output);
    if (r->path && r->state)
        r->thread = CreateThread(NULL, 0, report_thread, r, 0, NULL);
    if (!r->thread) {
        report_free(r);
        return NULL;
    }
    return r;
}

bool mp_d3d12_vrr_report_running(struct mp_d3d12_vrr_report *r)
{
    return r && WaitForSingleObject(r->thread, 0) == WAIT_TIMEOUT;
}

void mp_d3d12_vrr_report_destroy(struct mp_d3d12_vrr_report *r)
{
    if (!r)
        return;
    WaitForSingleObject(r->thread, INFINITE);
    CloseHandle(r->thread);
    report_free(r);
}
