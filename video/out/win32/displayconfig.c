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
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "displayconfig.h"

#include "edid.h"
#include "mpv_talloc.h"
#include "osdep/io.h"

// DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2 and its reply, as
// documented for Windows 11 24H2. Defined here instead of using the SDK types
// because the toolchain's wingdi.h may predate them (mingw-w64, older Windows
// SDKs); the layout is part of the stable DisplayConfig ABI. Older Windows
// versions fail the request, which reads as MP_W32_COLOR_MODE_UNKNOWN.
#define MP_DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 15

struct mp_displayconfig_advanced_color_info_2 {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;                   // bit flags, unused here
    UINT32 color_encoding;          // DISPLAYCONFIG_COLOR_ENCODING
    UINT32 bits_per_color_channel;
    UINT32 active_color_mode;       // DISPLAYCONFIG_ADVANCED_COLOR_MODE
};

// Windows 11. Defined here for the same reason.
#define MP_QDC_VIRTUAL_REFRESH_RATE_AWARE 0x40
#define MP_DISPLAYCONFIG_PATH_BOOST_REFRESH_RATE 0x10

static bool is_valid_refresh_rate(DISPLAYCONFIG_RATIONAL rr)
{
    // DisplayConfig sometimes reports a rate of 1 when the rate is not known
    return rr.Denominator != 0 && rr.Numerator / rr.Denominator > 1;
}

static int get_config(void *ctx, UINT32 flags,
                      UINT32 *num_paths, DISPLAYCONFIG_PATH_INFO** paths,
                      UINT32 *num_modes, DISPLAYCONFIG_MODE_INFO** modes)
{
    LONG res;
    *paths = NULL;
    *modes = NULL;

    // The display configuration could change between the call to
    // GetDisplayConfigBufferSizes and the call to QueryDisplayConfig, so call
    // them in a loop until the correct buffer size is chosen
    do {
        res = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS | flags, num_paths,
                                          num_modes);
        if (res != ERROR_SUCCESS)
            goto fail;

        // Free old buffers if they exist and allocate new ones
        talloc_free(*paths);
        talloc_free(*modes);
        *paths = talloc_array(ctx, DISPLAYCONFIG_PATH_INFO, *num_paths);
        *modes = talloc_array(ctx, DISPLAYCONFIG_MODE_INFO, *num_modes);

        res = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS | flags, num_paths, *paths,
                                 num_modes, *modes, NULL);
    } while (res == ERROR_INSUFFICIENT_BUFFER);
    if (res != ERROR_SUCCESS)
        goto fail;

    return 0;
fail:
    talloc_free(*paths);
    talloc_free(*modes);
    return -1;
}

static DISPLAYCONFIG_PATH_INFO *get_path(UINT32 num_paths,
                                         DISPLAYCONFIG_PATH_INFO* paths,
                                         const wchar_t *device)
{
    // Search for a path with a matching device name
    for (UINT32 i = 0; i < num_paths; i++) {
        // Send a GET_SOURCE_NAME request
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {
            .header = {
                .size = sizeof source,
                .type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME,
                .adapterId = paths[i].sourceInfo.adapterId,
                .id = paths[i].sourceInfo.id,
            }
        };
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS)
            continue;

        // Check if the device name matches
        if (!wcscmp(device, source.viewGdiDeviceName))
            return &paths[i];
    }

    return NULL;
}

static double get_refresh_rate_from_mode(DISPLAYCONFIG_MODE_INFO *mode)
{
    if (mode->infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
        return 0.0;

    DISPLAYCONFIG_VIDEO_SIGNAL_INFO *info =
        &mode->targetMode.targetVideoSignalInfo;
    if (!is_valid_refresh_rate(info->vSyncFreq))
        return 0.0;

    return ((double)info->vSyncFreq.Numerator) /
           ((double)info->vSyncFreq.Denominator);
}

double mp_w32_displayconfig_get_refresh_rate(const wchar_t *device)
{
    void *ctx = talloc_new(NULL);
    double freq = 0.0;

    // Get the current display configuration
    UINT32 num_paths;
    DISPLAYCONFIG_PATH_INFO* paths;
    UINT32 num_modes;
    DISPLAYCONFIG_MODE_INFO* modes;
    if (get_config(ctx, 0, &num_paths, &paths, &num_modes, &modes))
        goto end;

    // Get the path for the specified monitor
    DISPLAYCONFIG_PATH_INFO* path;
    if (!(path = get_path(num_paths, paths, device)))
        goto end;

    // Try getting the refresh rate from the mode first. The value in the mode
    // overrides the value in the path.
    if (path->targetInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID)
        freq = get_refresh_rate_from_mode(&modes[path->targetInfo.modeInfoIdx]);

    // If the mode didn't contain a valid refresh rate, try the path
    if (freq == 0.0 && is_valid_refresh_rate(path->targetInfo.refreshRate)) {
        freq = ((double)path->targetInfo.refreshRate.Numerator) /
               ((double)path->targetInfo.refreshRate.Denominator);
    }

end:
    talloc_free(ctx);
    return freq;
}

bool mp_w32_displayconfig_get_dynamic_rate(const wchar_t *device, double *rate,
                                           double *max_rate)
{
    void *ctx = talloc_new(NULL);
    *rate = *max_rate = 0;

    UINT32 num_paths;
    DISPLAYCONFIG_PATH_INFO* paths;
    UINT32 num_modes;
    DISPLAYCONFIG_MODE_INFO* modes;
    // Without this flag, the rate of the signal is replaced by the reported one. Older
    // versions of Windows refuse it.
    if (get_config(ctx, MP_QDC_VIRTUAL_REFRESH_RATE_AWARE, &num_paths, &paths,
                   &num_modes, &modes))
        goto end;

    DISPLAYCONFIG_PATH_INFO* path = get_path(num_paths, paths, device);
    if (!path || !(path->flags & MP_DISPLAYCONFIG_PATH_BOOST_REFRESH_RATE) ||
        path->targetInfo.modeInfoIdx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID ||
        !is_valid_refresh_rate(path->targetInfo.refreshRate))
        goto end;
    double reported = (double) path->targetInfo.refreshRate.Numerator /
                      path->targetInfo.refreshRate.Denominator;
    double signal = get_refresh_rate_from_mode(&modes[path->targetInfo.modeInfoIdx]);
    if (signal > reported * 1.02) {
        *rate = reported;
        *max_rate = signal;
    }

end:
    talloc_free(ctx);
    return *max_rate > 0;
}

// The monitor's device interface path, which is what identifies its registry
// entry - and with it its EDID.
static wchar_t *get_monitor_device_path(void *ctx, DISPLAYCONFIG_PATH_INFO *path)
{
    DISPLAYCONFIG_TARGET_DEVICE_NAME target = {
        .header = {
            .size = sizeof target,
            .type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME,
            .adapterId = path->targetInfo.adapterId,
            .id = path->targetInfo.id,
        }
    };
    if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS)
        return NULL;
    if (!target.monitorDevicePath[0])
        return NULL;
    return talloc_memdup(ctx, target.monitorDevicePath,
                         sizeof target.monitorDevicePath);
}

// Read the monitor's EDID from the device's registry entry. Windows caches the
// blob the monitor reported at detection time there; there is no API that
// hands it out directly.
static uint8_t *read_monitor_edid(void *ctx, const wchar_t *device_path,
                                  size_t *out_size)
{
    // The device interface path
    //   \\?\DISPLAY#GSM5B09#5&2b8b0e4&0&UID4353#{e6f07b5f-...}
    // is the registry path with '#' for the separators, prefixed by the
    // namespace and suffixed by the device interface class GUID:
    //   SYSTEM\CurrentControlSet\Enum\DISPLAY\GSM5B09\5&2b8b0e4&0&UID4353
    //   \Device Parameters
    char *id = mp_to_utf8(ctx, device_path);
    if (!strncmp(id, "\\\\?\\", 4))
        id += 4;
    char *guid = strrchr(id, '#');
    if (guid && guid[1] == '{')
        *guid = '\0';
    for (char *c = id; *c; c++) {
        if (*c == '#')
            *c = '\\';
    }
    wchar_t *key_name = mp_from_utf8(ctx, talloc_asprintf(ctx,
        "SYSTEM\\CurrentControlSet\\Enum\\%s\\Device Parameters", id));

    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key_name, 0, KEY_READ, &key) !=
        ERROR_SUCCESS)
        return NULL;

    uint8_t *data = NULL;
    DWORD type = 0, size = 0;
    // An EDID is 128 bytes plus up to 254 extension blocks; anything outside
    // that is not an EDID, whatever the value is called.
    if (RegQueryValueExW(key, L"EDID", NULL, &type, NULL, &size) ==
            ERROR_SUCCESS &&
        type == REG_BINARY && size >= 128 && size <= 128 * 255)
    {
        data = talloc_array(ctx, uint8_t, size);
        if (RegQueryValueExW(key, L"EDID", NULL, NULL, data, &size) ==
            ERROR_SUCCESS)
        {
            *out_size = size;
        } else {
            data = NULL; // owned by ctx, freed with it
        }
    }
    RegCloseKey(key);
    return data;
}

bool mp_w32_displayconfig_get_vrr_range(const wchar_t *device,
                                        double *min_hz, double *max_hz,
                                        enum mp_edid_vrr_source *source)
{
    void *ctx = talloc_new(NULL);
    *min_hz = *max_hz = 0;
    *source = MP_EDID_VRR_SOURCE_NONE;

    UINT32 num_paths;
    DISPLAYCONFIG_PATH_INFO* paths;
    UINT32 num_modes;
    DISPLAYCONFIG_MODE_INFO* modes;
    DISPLAYCONFIG_PATH_INFO* path;
    wchar_t *device_path;
    uint8_t *edid;
    size_t size = 0;

    if (get_config(ctx, 0, &num_paths, &paths, &num_modes, &modes))
        goto end;
    if (!(path = get_path(num_paths, paths, device)))
        goto end;
    if (!(device_path = get_monitor_device_path(ctx, path)))
        goto end;
    if (!(edid = read_monitor_edid(ctx, device_path, &size)))
        goto end;

    mp_edid_vrr_range(edid, size, min_hz, max_hz, source);

end:
    talloc_free(ctx);
    return *min_hz > 0 && *max_hz > *min_hz;
}

bool mp_w32_displayconfig_get_monitor_path(const wchar_t *device,
                                           wchar_t *out, size_t out_count)
{
    void *ctx = talloc_new(NULL);
    bool ok = false;
    if (!out || out_count == 0)
        goto end;
    out[0] = L'\0';

    UINT32 num_paths;
    DISPLAYCONFIG_PATH_INFO* paths;
    UINT32 num_modes;
    DISPLAYCONFIG_MODE_INFO* modes;
    DISPLAYCONFIG_PATH_INFO* path;
    wchar_t *device_path;

    if (get_config(ctx, 0, &num_paths, &paths, &num_modes, &modes))
        goto end;
    if (!(path = get_path(num_paths, paths, device)))
        goto end;
    if (!(device_path = get_monitor_device_path(ctx, path)))
        goto end;

    size_t len = wcslen(device_path);
    if (len >= out_count)
        len = out_count - 1;
    memcpy(out, device_path, len * sizeof(wchar_t));
    out[len] = L'\0';
    ok = out[0] != L'\0';

end:
    talloc_free(ctx);
    return ok;
}

double mp_w32_displayconfig_get_sdr_white_level(const wchar_t *device)
{
    void *ctx = talloc_new(NULL);
    double white_level = 0.0;

    UINT32 num_paths;
    DISPLAYCONFIG_PATH_INFO* paths;
    UINT32 num_modes;
    DISPLAYCONFIG_MODE_INFO* modes;
    if (get_config(ctx, 0, &num_paths, &paths, &num_modes, &modes))
        goto end;

    DISPLAYCONFIG_PATH_INFO* path;
    if (!(path = get_path(num_paths, paths, device)))
        goto end;

    DISPLAYCONFIG_SDR_WHITE_LEVEL sdr_white_level = {
        .header = {
            .size = sizeof(sdr_white_level),
            .type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL,
            .adapterId = path->targetInfo.adapterId,
            .id = path->targetInfo.id,
        }
    };
    if (DisplayConfigGetDeviceInfo(&sdr_white_level.header) != ERROR_SUCCESS)
        goto end;

    // SDRWhiteLevel is a multiplier of the standard 80 nits SDR white level,
    // in units of 1/1000
    white_level = sdr_white_level.SDRWhiteLevel * 80 / 1000.0;

end:
    talloc_free(ctx);
    return white_level;
}

enum mp_w32_color_mode mp_w32_displayconfig_get_color_mode(const wchar_t *device)
{
    void *ctx = talloc_new(NULL);
    enum mp_w32_color_mode mode = MP_W32_COLOR_MODE_UNKNOWN;

    UINT32 num_paths;
    DISPLAYCONFIG_PATH_INFO* paths;
    UINT32 num_modes;
    DISPLAYCONFIG_MODE_INFO* modes;
    if (get_config(ctx, 0, &num_paths, &paths, &num_modes, &modes))
        goto end;

    DISPLAYCONFIG_PATH_INFO* path;
    if (!(path = get_path(num_paths, paths, device)))
        goto end;

    struct mp_displayconfig_advanced_color_info_2 info = {
        .header = {
            .size = sizeof(info),
            .type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)
                    MP_DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2,
            .adapterId = path->targetInfo.adapterId,
            .id = path->targetInfo.id,
        }
    };
    if (DisplayConfigGetDeviceInfo(&info.header) != ERROR_SUCCESS)
        goto end;

    switch (info.active_color_mode) {
    case 0: mode = MP_W32_COLOR_MODE_SDR; break;
    case 1: mode = MP_W32_COLOR_MODE_WCG; break;
    case 2: mode = MP_W32_COLOR_MODE_HDR; break;
    }

end:
    talloc_free(ctx);
    return mode;
}

const char *mp_w32_color_mode_name(enum mp_w32_color_mode mode)
{
    switch (mode) {
    case MP_W32_COLOR_MODE_SDR: return "SDR";
    case MP_W32_COLOR_MODE_WCG: return "WCG (automatic color management)";
    case MP_W32_COLOR_MODE_HDR: return "HDR";
    default: return "unknown";
    }
}
