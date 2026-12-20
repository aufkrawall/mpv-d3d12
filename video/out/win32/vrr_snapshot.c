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

// Packed VRR range snapshot and monitor identity table. See vrr_snapshot.h
// for the layout and the contracts; deliberately free of platform headers
// beyond wchar.h so it can be unit tested.

#include <math.h>
#include <string.h>

#include "vrr_snapshot.h"

unsigned long long mp_vrr_snapshot_pack(double min_hz, double max_hz,
                                        enum mp_edid_vrr_source source,
                                        unsigned monitor)
{
    // Validate before any integer cast: casting a NaN/Inf or an
    // out-of-range double to an integer type is undefined, and a negative
    // cast wraps. The range check also bounds the multiply below, so the
    // cast itself is always in range.
    bool valid = isfinite(min_hz) && isfinite(max_hz) &&
                 min_hz > 0 && max_hz > min_hz &&
                 min_hz <= MP_VRR_SNAPSHOT_MAX_HZ &&
                 max_hz <= MP_VRR_SNAPSHOT_MAX_HZ;
    unsigned long long lo = 0, hi = 0;
    if (valid) {
        lo = (unsigned long long) (min_hz * 1000 + 0.5);
        hi = (unsigned long long) (max_hz * 1000 + 0.5);
    }
    if (!valid) {
        // A source that describes the numeric range cannot stand without
        // it. DISPLAYID is different: it flags an unparsed DisplayID block,
        // not these numbers, and survives with no numeric range so the
        // refusal log stays accurate.
        if (source != MP_EDID_VRR_SOURCE_DISPLAYID)
            source = MP_EDID_VRR_SOURCE_NONE;
    }
    if ((int) source < 0 || (int) source > 0xf)
        source = MP_EDID_VRR_SOURCE_NONE;
    if (monitor >= (1u << 20))
        monitor = 0; // outside the 20-bit field: unknown, not an alias
    return lo | (hi << 20) | ((unsigned long long) source << 40) |
           ((unsigned long long) monitor << 44);
}

void mp_vrr_snapshot_unpack(unsigned long long packed, double *min_hz,
                            double *max_hz, enum mp_edid_vrr_source *source,
                            unsigned *monitor)
{
    *min_hz = (double) (packed & 0xfffff) / 1000;
    *max_hz = (double) ((packed >> 20) & 0xfffff) / 1000;
    *source = (enum mp_edid_vrr_source) ((packed >> 40) & 0xf);
    *monitor = (unsigned) (packed >> 44);
}

unsigned mp_vrr_monitor_identity(struct mp_vrr_monitor_table *table,
                                 const wchar_t *key)
{
    if (!key)
        return 0;
    // Bounded length: never read past the key field width, even for a
    // key that is not NUL-terminated within it.
    size_t len = 0;
    while (len < MP_VRR_SNAPSHOT_KEY_MAX - 1 && key[len])
        len++;
    if (len == 0)
        return 0;
    for (int i = 0; i < table->count; i++) {
        if (wcslen(table->keys[i]) == len &&
            !memcmp(table->keys[i], key, len * sizeof(wchar_t)))
            return i + 1;
    }
    if (table->count >= MP_VRR_SNAPSHOT_MAX_MONITORS)
        return 0;
    memcpy(table->keys[table->count], key, len * sizeof(wchar_t));
    table->keys[table->count][len] = L'\0';
    return ++table->count;
}
