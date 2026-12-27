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

// The report of a VRR refusal is complete, and usable without a window or display.

#include <stdlib.h>
#include <string.h>

#include "test_utils.h"
#include "video/out/d3d12/vrr_events.h"
#include "video/out/d3d12/vrr_report.h"

static void done(void *ctx)
{
    ++*(int *) ctx;
}

static char text[1 << 20];

static size_t read_file(const wchar_t *path)
{
    FILE *f = _wfopen(path, L"rb");
    assert_true(f);
    size_t len = fread(text, 1, sizeof(text) - 1, f);
    text[len] = 0;
    fclose(f);
    return len;
}

int main(int argc, char **argv)
{
    assert_true(!MP_D3D12_VRR_REPORT); // only for debug builds, don't commit it

    wchar_t dir[MAX_PATH], path[MAX_PATH];
    assert_true(GetTempPathW(MAX_PATH, dir));
    assert_true(GetTempFileNameW(dir, L"vrr", 0, path));

    wchar_t events_path[MAX_PATH];
    assert_true(GetTempFileNameW(dir, L"vrr", 0, events_path));
    struct mp_d3d12_vrr_events *events = mp_d3d12_vrr_events_create(events_path);
    assert_true(events);
    mp_d3d12_vrr_events_add(events, "before the report");

    int calls = 0;
    struct mp_d3d12_vrr_report *r = mp_d3d12_vrr_report_start(
        &(struct mp_d3d12_vrr_report_info){
            .path = path,
            .state = "caller state",
            .events = events,
            .done = done,
            .done_ctx = &calls,
        });
    assert_true(r);
    mp_d3d12_vrr_report_destroy(r);
    assert_int_equal(calls, 1);

    assert_false(mp_d3d12_vrr_report_running(NULL));
    size_t len = read_file(path);
    if (argc > 1)
        printf("%s", text);
    DeleteFileW(path);
    assert_true(len > 0);

    static const char *const parts[] = {
        "[state]\ncaller state\n", "[windows", "[vertical blanks]\n", "[processes]\n",
        "vrr-report.exe", "[displays]\n", "[settings]\n", "[events", " start",
        " foreground: ", " before the report\n", " report: measuring", " report: measured",
        "[end]\n",
    };
    const char *pos = text;
    for (int i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        pos = strstr(pos, parts[i]);
        assert_true(pos);
    }

    // More than are kept, none may be written twice or in the wrong order. All of them
    // are in the file, unless the writer can't keep up, then the latest ones are.
    for (int i = 0; i < 1000; i++) {
        char num[32];
        snprintf(num, sizeof(num), "event %04d", i);
        mp_d3d12_vrr_events_add(events, num);
    }
    mp_d3d12_vrr_events_destroy(events);
    read_file(events_path);
    DeleteFileW(events_path);
    if (argc > 1)
        printf("%.1500s", text);
    int last = -1, count = 0;
    for (pos = text; (pos = strstr(pos, " event ")); pos++) {
        int num = atoi(pos + 7);
        assert_true(num > last);
        last = num;
        count++;
    }
    assert_int_equal(last, 999);
    assert_true(count >= 200);
    assert_true(strstr(text, " end\r\n"));
    return 0;
}
