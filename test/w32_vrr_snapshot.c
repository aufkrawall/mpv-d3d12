/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <math.h>
#include <string.h>
#include <wchar.h>

#include "video/out/win32/vrr_snapshot.h"
#include "test_utils.h"

// Round-trip helper: pack then unpack and compare every field.
static void roundtrip(double min_hz, double max_hz,
                      enum mp_edid_vrr_source source, unsigned monitor)
{
    unsigned long long packed = mp_vrr_snapshot_pack(min_hz, max_hz,
                                                     source, monitor);
    double out_min = -1, out_max = -1;
    enum mp_edid_vrr_source out_source = MP_EDID_VRR_SOURCE_NONE;
    unsigned out_monitor = 999;
    mp_vrr_snapshot_unpack(packed, &out_min, &out_max, &out_source,
                           &out_monitor);
    assert_float_equal(out_min, min_hz, 0.001);
    assert_float_equal(out_max, max_hz, 0.001);
    assert_int_equal(out_source, source);
    assert_int_equal(out_monitor, monitor);
}

static void test_roundtrip(void)
{
    roundtrip(48, 144, MP_EDID_VRR_SOURCE_RANGE_LIMITS, 1);
    roundtrip(48, 144, MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC, 2);
    roundtrip(92, 240, MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC, 16);
    roundtrip(20, 1000, MP_EDID_VRR_SOURCE_RANGE_LIMITS, 3);
    // Millihertz rounding: the pack rounds to the nearest mHz.
    roundtrip(48.0004, 144.0004, MP_EDID_VRR_SOURCE_RANGE_LIMITS, 1);
    roundtrip(48.0006, 144.0006, MP_EDID_VRR_SOURCE_RANGE_LIMITS, 1);
    // A displayid source with no numeric range (mis-detected 0xfd fallback):
    // the source survives without numbers.
    unsigned long long packed = mp_vrr_snapshot_pack(
        0, 0, MP_EDID_VRR_SOURCE_DISPLAYID, 7);
    double out_min = 1, out_max = 1;
    enum mp_edid_vrr_source out_source = MP_EDID_VRR_SOURCE_NONE;
    unsigned out_monitor = 0;
    mp_vrr_snapshot_unpack(packed, &out_min, &out_max, &out_source,
                           &out_monitor);
    assert_float_equal(out_min, 0, 0.001);
    assert_float_equal(out_max, 0, 0.001);
    assert_int_equal(out_source, MP_EDID_VRR_SOURCE_DISPLAYID);
    assert_int_equal(out_monitor, 7);
}

static void test_packed_zero_and_unknown(void)
{
    // The all-unknown snapshot is the zero word, and unpacks to all-unknown.
    assert_int_equal(mp_vrr_snapshot_pack(0, 0, MP_EDID_VRR_SOURCE_NONE, 0),
                     0);
    double out_min = 1, out_max = 1;
    enum mp_edid_vrr_source out_source = MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC;
    unsigned out_monitor = 5;
    mp_vrr_snapshot_unpack(0, &out_min, &out_max, &out_source, &out_monitor);
    assert_float_equal(out_min, 0, 0.001);
    assert_float_equal(out_max, 0, 0.001);
    assert_int_equal(out_source, MP_EDID_VRR_SOURCE_NONE);
    assert_int_equal(out_monitor, 0);

    // A source that describes the numbers is demoted when the numbers are
    // unusable; displayid is not (it flags an unparsed block).
    enum mp_edid_vrr_source out;
    unsigned mon;
    double mn, mx;
    mp_vrr_snapshot_unpack(mp_vrr_snapshot_pack(
        0, 0, MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC, 1),
        &mn, &mx, &out, &mon);
    assert_int_equal(out, MP_EDID_VRR_SOURCE_NONE);
    assert_int_equal(mon, 1); // identity survives the demotion
    mp_vrr_snapshot_unpack(mp_vrr_snapshot_pack(
        0, 0, MP_EDID_VRR_SOURCE_RANGE_LIMITS, 1),
        &mn, &mx, &out, &mon);
    assert_int_equal(out, MP_EDID_VRR_SOURCE_NONE);

    // An inverted range is unusable: zeroed ends, demoted source.
    mp_vrr_snapshot_unpack(mp_vrr_snapshot_pack(
        144, 48, MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC, 2),
        &mn, &mx, &out, &mon);
    assert_float_equal(mn, 0, 0.001);
    assert_float_equal(mx, 0, 0.001);
    assert_int_equal(out, MP_EDID_VRR_SOURCE_NONE);
    assert_int_equal(mon, 2);
}

static void test_rate_field_boundaries(void)
{
    double mn, mx;
    enum mp_edid_vrr_source out;
    unsigned mon;

    // The 20-bit millihertz fields hold up to 1048.575 Hz exactly.
    roundtrip(20, MP_VRR_SNAPSHOT_MAX_HZ, MP_EDID_VRR_SOURCE_RANGE_LIMITS, 1);
    // One step above overflows the field: the range is rejected, not wrapped.
    mp_vrr_snapshot_unpack(mp_vrr_snapshot_pack(
        20, MP_VRR_SNAPSHOT_MAX_HZ + 0.001,
        MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC, 1),
        &mn, &mx, &out, &mon);
    assert_float_equal(mn, 0, 0.001);
    assert_float_equal(mx, 0, 0.001);
    assert_int_equal(out, MP_EDID_VRR_SOURCE_NONE);

    // Validate-before-cast: none of these may reach the integer cast
    // (NaN/Inf casts are undefined, a huge finite value overflows it, a
    // negative cast wraps). All must pack as "no range".
    const double bad[][2] = {
        {NAN, 144}, {48, NAN}, {INFINITY, 144}, {48, INFINITY},
        {-INFINITY, 144}, {-48, 144}, {48, -144}, {0, 144}, {48, 0},
        {1e18, 1e18}, {48, 1e18}, {144, 48},
    };
    for (size_t i = 0; i < MP_ARRAY_SIZE(bad); i++) {
        unsigned long long packed = mp_vrr_snapshot_pack(
            bad[i][0], bad[i][1], MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC, 1);
        mp_vrr_snapshot_unpack(packed, &mn, &mx, &out, &mon);
        assert_float_equal(mn, 0, 0.001);
        assert_float_equal(mx, 0, 0.001);
        assert_int_equal(out, MP_EDID_VRR_SOURCE_NONE);
        assert_int_equal(mon, 1);
        // The packed word carries no rate bits at all.
        assert_int_equal(packed & 0xfffff, 0);
        assert_int_equal((packed >> 20) & 0xfffff, 0);
    }
}

static void test_source_and_monitor_fields(void)
{
    double mn, mx;
    enum mp_edid_vrr_source out;
    unsigned mon;

    // Every defined source value round-trips through the 4-bit field.
    roundtrip(48, 144, MP_EDID_VRR_SOURCE_NONE, 1);
    roundtrip(48, 144, MP_EDID_VRR_SOURCE_RANGE_LIMITS, 1);
    roundtrip(48, 144, MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC, 1);
    roundtrip(48, 144, MP_EDID_VRR_SOURCE_DISPLAYID, 1);
    // The field holds 4 bits; the top value still round-trips...
    roundtrip(48, 144, (enum mp_edid_vrr_source) 0xf, 1);
    // ...and anything beyond it is clamped to none instead of aliasing.
    mp_vrr_snapshot_unpack(mp_vrr_snapshot_pack(
        48, 144, (enum mp_edid_vrr_source) 0x10, 1), &mn, &mx, &out, &mon);
    assert_int_equal(out, MP_EDID_VRR_SOURCE_NONE);
    assert_float_equal(mn, 48, 0.001);
    mp_vrr_snapshot_unpack(mp_vrr_snapshot_pack(
        48, 144, (enum mp_edid_vrr_source) -1, 1), &mn, &mx, &out, &mon);
    assert_int_equal(out, MP_EDID_VRR_SOURCE_NONE);

    // The monitor field holds 20 bits.
    roundtrip(48, 144, MP_EDID_VRR_SOURCE_RANGE_LIMITS, 0);
    roundtrip(48, 144, MP_EDID_VRR_SOURCE_RANGE_LIMITS, 0xfffff);
    // Beyond the field the identity is reported unknown, not aliased onto
    // another monitor.
    mp_vrr_snapshot_unpack(mp_vrr_snapshot_pack(
        48, 144, MP_EDID_VRR_SOURCE_RANGE_LIMITS, 1u << 20),
        &mn, &mx, &out, &mon);
    assert_int_equal(mon, 0);
    assert_float_equal(mn, 48, 0.001);
    mp_vrr_snapshot_unpack(mp_vrr_snapshot_pack(
        48, 144, MP_EDID_VRR_SOURCE_RANGE_LIMITS, 0xffffffffu),
        &mn, &mx, &out, &mon);
    assert_int_equal(mon, 0);
}

static void test_monitor_table(void)
{
    struct mp_vrr_monitor_table table = {0};

    // Empty/NULL keys are unknown.
    assert_int_equal(mp_vrr_monitor_identity(&table, NULL), 0);
    assert_int_equal(mp_vrr_monitor_identity(&table, L""), 0);

    // Distinct keys get distinct stable indices; the same key always returns
    // the same index, however many other keys were seen in between
    // (hotplug-style churn must not renumber a monitor).
    const wchar_t *path_a = L"\\\\?\\DISPLAY#AAA#1#{guid-a}";
    const wchar_t *path_b = L"\\\\?\\DISPLAY#BBB#2#{guid-b}";
    assert_int_equal(mp_vrr_monitor_identity(&table, path_a), 1);
    assert_int_equal(mp_vrr_monitor_identity(&table, path_b), 2);
    assert_int_equal(mp_vrr_monitor_identity(&table, path_a), 1);
    assert_int_equal(mp_vrr_monitor_identity(&table, path_b), 2);
    assert_int_equal(mp_vrr_monitor_identity(&table, path_a), 1);

    // A reused GDI name is a different key from a device path: with path
    // keying, two physical monitors never share an identity even when Windows
    // reuses the \\.\DISPLAYn name.
    assert_int_equal(mp_vrr_monitor_identity(&table, L"\\\\.\\DISPLAY1"), 3);
    assert_int_equal(mp_vrr_monitor_identity(&table, path_a), 1);

    // Fill the table: 16 slots, the 17th distinct key is unknown, and known
    // keys keep their indices afterwards.
    wchar_t key[32];
    for (int i = 3; i < MP_VRR_SNAPSHOT_MAX_MONITORS; i++) {
        swprintf(key, MP_ARRAY_SIZE(key), L"\\\\?\\DISPLAY#X#%d#{g}", i);
        assert_int_equal(mp_vrr_monitor_identity(&table, key), i + 1);
    }
    assert_int_equal(table.count, MP_VRR_SNAPSHOT_MAX_MONITORS);
    assert_int_equal(mp_vrr_monitor_identity(&table,
                                             L"\\\\?\\DISPLAY#NEW#9#{g}"), 0);
    assert_int_equal(mp_vrr_monitor_identity(&table, path_a), 1);
    assert_int_equal(mp_vrr_monitor_identity(&table, path_b), 2);

    // A key longer than the field is truncated stably: the same long key
    // always maps to the same index (both real key sources are bounded below
    // the field width, so this only pins the degradation path).
    struct mp_vrr_monitor_table table2 = {0};
    wchar_t long_key[200];
    for (int i = 0; i < 199; i++)
        long_key[i] = L'x';
    long_key[199] = L'\0';
    unsigned first = mp_vrr_monitor_identity(&table2, long_key);
    assert_int_equal(first, 1);
    assert_int_equal(mp_vrr_monitor_identity(&table2, long_key), first);

    // Snapshot consistency across identity churn: the index packed for a key
    // still unpacks to the same monitor after other keys came and went.
    struct mp_vrr_monitor_table table3 = {0};
    unsigned id_a = mp_vrr_monitor_identity(&table3, path_a);
    unsigned long long packed = mp_vrr_snapshot_pack(
        48, 144, MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC, id_a);
    mp_vrr_monitor_identity(&table3, path_b);
    mp_vrr_monitor_identity(&table3, L"\\\\?\\DISPLAY#CCC#3#{guid-c}");
    double mn, mx;
    enum mp_edid_vrr_source out;
    unsigned mon;
    mp_vrr_snapshot_unpack(packed, &mn, &mx, &out, &mon);
    assert_int_equal(mon, id_a);
    assert_int_equal(mp_vrr_monitor_identity(&table3, path_a), id_a);
}

int main(void)
{
    test_roundtrip();
    test_packed_zero_and_unknown();
    test_rate_field_boundaries();
    test_source_and_monitor_fields();
    test_monitor_table();
    return 0;
}
