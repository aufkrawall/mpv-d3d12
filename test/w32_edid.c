/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <string.h>

#include "video/out/win32/edid.h"
#include "test_utils.h"

#define BLOCK 128

// EDID blocks carry a checksum over the whole 128 bytes; the parser rejects a
// block whose checksum does not close, so every fixture has to be finished.
static void seal(uint8_t *block)
{
    uint8_t sum = 0;
    for (int i = 0; i < BLOCK - 1; i++)
        sum += block[i];
    block[BLOCK - 1] = (uint8_t) (256 - sum);
}

// A minimal EDID 1.4 base block whose first descriptor is a Display Range
// Limits descriptor (tag 0xfd) stating `min`..`max` vertical Hz.
static void base_block(uint8_t *edid, int min, int max, int offsets,
                       int extensions)
{
    static const uint8_t magic[8] =
        {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    memset(edid, 0, BLOCK);
    memcpy(edid, magic, sizeof(magic));
    edid[18] = 1;   // version
    edid[19] = 4;   // revision
    uint8_t *d = edid + 54;
    d[3] = 0xfd;
    d[4] = offsets;
    d[5] = min;
    d[6] = max;
    d[7] = 30;      // min horizontal kHz, not read
    d[8] = 200;     // max horizontal kHz, not read
    edid[126] = extensions;
    seal(edid);
}

// A CTA-861 extension block holding one vendor-specific data block.
static void cta_block(uint8_t *block, const uint8_t *payload, int len)
{
    memset(block, 0, BLOCK);
    block[0] = 0x02;            // CTA extension
    block[1] = 3;               // revision
    block[2] = 4 + 1 + len;     // start of the detailed timing descriptors
    block[4] = (3 << 5) | len;  // vendor specific data block
    memcpy(block + 5, payload, len);
    seal(block);
}

// Without any adaptive-sync block, the base block's range limits are the only
// thing to go on. It describes the mode range rather than the VRR range, which
// is why it is the fallback and not the first choice - but it is what the vast
// majority of displays state, and it beats guessing.
static void test_range_limits(void)
{
    uint8_t edid[BLOCK];
    double min_hz = 0, max_hz = 0;

    base_block(edid, 48, 144, 0, 0);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_float_equal(max_hz, 144.0, 0.001);

    // The narrow-range panel the half-the-maximum guess gets wrong.
    base_block(edid, 50, 75, 0, 0);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));
    assert_float_equal(min_hz, 50.0, 0.001);
    assert_float_equal(max_hz, 75.0, 0.001);

    // EDID 1.4 stores the rates in one byte each, so anything above 255 Hz
    // arrives as an offset flag. 0b10 offsets the maximum only.
    base_block(edid, 48, 105, 0x02, 0);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_float_equal(max_hz, 360.0, 0.001);

    // 0b11 offsets both ends.
    base_block(edid, 45, 105, 0x03, 0);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));
    assert_float_equal(min_hz, 300.0, 0.001);
    assert_float_equal(max_hz, 360.0, 0.001);
}

// An adaptive-sync vendor block states the variable-refresh range itself, so
// it wins over the base block's mode range. A display whose modes go down to
// 24 Hz but that only varies its refresh from 48 Hz up must be presented to
// above 48, not above 24.
static void test_vendor_blocks(void)
{
    uint8_t edid[BLOCK * 2];
    double min_hz = 0, max_hz = 0;

    // AMD FreeSync: OUI 00-00-1a, version, then the range in whole Hz.
    const uint8_t freesync[] = {0x1a, 0x00, 0x00, 0x01, 48, 144, 0x00};
    base_block(edid, 24, 144, 0, 1);
    cta_block(edid + BLOCK, freesync, sizeof(freesync));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_float_equal(max_hz, 144.0, 0.001);

    // HDMI Forum (HDMI 2.1 VRR): OUI d8-5d-c4, then a 6-bit minimum and a
    // 10-bit maximum split over two bytes. 40..120 Hz.
    const uint8_t hf[] = {0xd8, 0x5d, 0xc4, 0x01, 0x00, 0x00, 0x00, 40, 120};
    base_block(edid, 24, 120, 0, 1);
    cta_block(edid + BLOCK, hf, sizeof(hf));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));
    assert_float_equal(min_hz, 40.0, 0.001);
    assert_float_equal(max_hz, 120.0, 0.001);

    // The 10-bit maximum really does use the two spare bits: 48..288 Hz.
    const uint8_t hf_wide[] = {0xd8, 0x5d, 0xc4, 0x01, 0x00, 0x00, 0x00,
                               (uint8_t) (48 | ((288 >> 8) << 6)),
                               (uint8_t) (288 & 0xff)};
    base_block(edid, 24, 240, 0, 1);
    cta_block(edid + BLOCK, hf_wide, sizeof(hf_wide));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_float_equal(max_hz, 288.0, 0.001);

    // A truncated vendor block must not be read past its length; the base
    // block still answers.
    const uint8_t short_fs[] = {0x1a, 0x00, 0x00, 0x01};
    base_block(edid, 48, 144, 0, 1);
    cta_block(edid + BLOCK, short_fs, sizeof(short_fs));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));
    assert_float_equal(min_hz, 48.0, 0.001);
}

// Everything that is not a usable range has to read as "unknown", because the
// caller's fallback (guess the floor from the refresh rate) is strictly better
// than a wrong floor.
static void test_rejects(void)
{
    uint8_t edid[BLOCK];
    double min_hz = 1, max_hz = 1;

    // Too short.
    base_block(edid, 48, 144, 0, 0);
    assert_false(mp_edid_vrr_range(edid, 64, &min_hz, &max_hz));
    assert_float_equal(min_hz, 0.0, 0.001);

    // Wrong header.
    base_block(edid, 48, 144, 0, 0);
    edid[0] = 0xff;
    assert_false(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));

    // Checksum does not close: the blob is not what the monitor sent.
    base_block(edid, 48, 144, 0, 0);
    edid[127] ^= 0xff;
    assert_false(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));

    // No range limits descriptor at all.
    base_block(edid, 48, 144, 0, 0);
    edid[54 + 3] = 0xfc;  // a monitor name descriptor instead
    seal(edid);
    assert_false(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));

    // A range no display has: reading a descriptor that does not encode
    // refresh rates at all looks exactly like this.
    base_block(edid, 5, 12, 0, 0);
    assert_false(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));

    // Inverted range.
    base_block(edid, 144, 48, 0, 0);
    assert_false(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));

    // An extension count the buffer does not actually contain must not be
    // walked off the end.
    base_block(edid, 48, 144, 0, 4);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz));
    assert_float_equal(min_hz, 48.0, 0.001);

    assert_false(mp_edid_vrr_range(NULL, 0, &min_hz, &max_hz));
}

int main(void)
{
    test_range_limits();
    test_vendor_blocks();
    test_rejects();
    return 0;
}
