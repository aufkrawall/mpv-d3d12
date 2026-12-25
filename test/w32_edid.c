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

// A DisplayID 2.0 extension block holding one data block (tag + payload).
// Carries both checksums a real blob has: the DisplayID structure checksum
// (byte 5 + bytes, over offsets 1..5 + bytes) and the EDID extension block
// checksum (byte 127). Layout per VESA DisplayID 2.0: 0x70 tag, then a
// 4-byte header (revision, payload byte count, product id, extension count),
// then data blocks of tag/revision/length + payload from offset 5.
static void displayid_block(uint8_t *block, uint8_t tag,
                            const uint8_t *payload, int len)
{
    memset(block, 0, BLOCK);
    block[0] = 0x70;            // DisplayID extension
    block[1] = 0x20;            // structure revision 2.0
    block[3] = 0x21;            // product id / primary use, not read
    int bytes = 3 + len;        // one data block: tag, rev, length + payload
    block[2] = (uint8_t) bytes;
    block[5] = tag;
    block[6] = 0;               // data block revision
    block[7] = (uint8_t) len;
    memcpy(block + 8, payload, len);
    uint8_t sum = 0;
    for (int i = 1; i <= 5 + bytes; i++)
        sum += block[i];
    block[5 + bytes] = (uint8_t) (256 - sum);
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
    enum mp_edid_vrr_source source = MP_EDID_VRR_SOURCE_NONE;

    base_block(edid, 48, 144, 0, 0);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_float_equal(max_hz, 144.0, 0.001);
    // The base block's range limits are the mode range, not an adaptive-sync
    // statement: the source says so.
    assert_int_equal(source, MP_EDID_VRR_SOURCE_RANGE_LIMITS);

    // The narrow-range panel the half-the-maximum guess gets wrong.
    base_block(edid, 50, 75, 0, 0);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 50.0, 0.001);
    assert_float_equal(max_hz, 75.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_RANGE_LIMITS);

    // EDID 1.4 stores the rates in one byte each, so anything above 255 Hz
    // arrives as an offset flag. 0b10 offsets the maximum only.
    base_block(edid, 48, 105, 0x02, 0);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_float_equal(max_hz, 360.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_RANGE_LIMITS);

    // 0b11 offsets both ends.
    base_block(edid, 45, 105, 0x03, 0);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 300.0, 0.001);
    assert_float_equal(max_hz, 360.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_RANGE_LIMITS);

    // A lone minimum flag cannot occur in a valid range (min <= max forces
    // the maximum flag along), and honoring it would invert this one. The
    // parser treats it as a sloppy encoder and keeps the stored values.
    base_block(edid, 45, 60, 0x01, 0);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 45.0, 0.001);
    assert_float_equal(max_hz, 60.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_RANGE_LIMITS);
}

// An adaptive-sync vendor block states the variable-refresh range itself, so
// it wins over the base block's mode range. A display whose modes go down to
// 24 Hz but that only varies its refresh from 48 Hz up must be presented to
// above 48, not above 24.
static void test_vendor_blocks(void)
{
    uint8_t edid[BLOCK * 2];
    double min_hz = 0, max_hz = 0;
    enum mp_edid_vrr_source source = MP_EDID_VRR_SOURCE_NONE;

    // AMD FreeSync v1: OUI, version, capability flags, the range, and VCP.
    const uint8_t freesync[] =
        {0x1a, 0x00, 0x00, 0x01, 0x01, 48, 144, 0x00};
    base_block(edid, 24, 144, 0, 1);
    cta_block(edid + BLOCK, freesync, sizeof(freesync));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_float_equal(max_hz, 144.0, 0.001);
    // An adaptive-sync vendor block states the variable-refresh range itself.
    assert_int_equal(source, MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC);

    // v2 keeps the v1 prefix and appends color/luminance fields.
    const uint8_t freesync_v2[] = {
        0x1a, 0x00, 0x00, 0x02, 0x01, 40, 250, 0x00,
        0x80, 0x70, 0x01, 0x50, 0x01,
    };
    base_block(edid, 24, 240, 0, 1);
    cta_block(edid + BLOCK, freesync_v2, sizeof(freesync_v2));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 40.0, 0.001);
    assert_float_equal(max_hz, 250.0, 0.001);

    // Sanitized from the active ASUS PG32UCDP's AMD VSDB v3. The base range
    // is deliberately wider so this proves that the versioned vendor fields
    // are decoded, rather than accidentally falling back. v3 inserts feature
    // flags before the 92 Hz minimum and carries its 240 Hz maximum in the
    // extended field at bytes 13/14.
    const uint8_t pg32ucdp[] = {
        0x1a, 0x00, 0x00, 0x03, 0x03, 92, 240, 0x00,
        0xa0, 0x6b, 0x01, 0x4d, 0x01, 240, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x80,
    };
    base_block(edid, 48, 240, 0, 1);
    cta_block(edid + BLOCK, pg32ucdp, sizeof(pg32ucdp));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 92.0, 0.001);
    assert_float_equal(max_hz, 240.0, 0.001);

    // v3's extended field represents maxima above one byte. Keep this
    // independent from the real-panel fixture so the bit positions cannot
    // silently regress. The 21-byte form also exercises the optional tail;
    // its two additional high bits intentionally remain zero here.
    uint8_t freesync_wide[21] = {
        0x1a, 0x00, 0x00, 0x03, 0x01, 48, 0, 0,
    };
    freesync_wide[13] = (uint8_t) (288 & 0xff);
    freesync_wide[14] = (uint8_t) ((288 >> 8) & 0x03);
    freesync_wide[20] = 0;
    base_block(edid, 24, 240, 0, 1);
    cta_block(edid + BLOCK, freesync_wide, sizeof(freesync_wide));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_float_equal(max_hz, 288.0, 0.001);

    // HDMI Forum VSDB (HDMI 2.1 VRR): OUI d8-5d-c4 (bytes 0..2), version [3],
    // max TMDS [4], features [5..6], gaming flags [7] (non-zero here to verify
    // it is not misread as VRRmin), then VRRmin[5:0] | VRRmax[9:8]<<6 at [8]
    // and VRRmax[7:0] at [9]. 40..120 Hz.
    const uint8_t hf[] = {0xd8, 0x5d, 0xc4, 0x01, 0x00, 0x00, 0x00, 0x3e, 40, 120};
    base_block(edid, 24, 120, 0, 1);
    cta_block(edid + BLOCK, hf, sizeof(hf));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 40.0, 0.001);
    assert_float_equal(max_hz, 120.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC);

    // The 10-bit maximum really does use the two spare bits: 48..288 Hz.
    const uint8_t hf_wide[] = {0xd8, 0x5d, 0xc4, 0x01, 0x00, 0x00, 0x00, 0x1a,
                               (uint8_t) (48 | ((288 >> 8) << 6)),
                               (uint8_t) (288 & 0xff)};
    base_block(edid, 24, 240, 0, 1);
    cta_block(edid + BLOCK, hf_wide, sizeof(hf_wide));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_float_equal(max_hz, 288.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC);

    // A 9-byte HF-VSDB lacks the VRRmax LSB (payload[9]) and must be ignored
    // rather than misreading the gaming-flags byte at payload[7] as VRRmin.
    const uint8_t short_hf[] = {0xd8, 0x5d, 0xc4, 0x01, 0x00, 0x00, 0x00, 40, 120};
    base_block(edid, 48, 144, 0, 1);
    cta_block(edid + BLOCK, short_hf, sizeof(short_hf));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_float_equal(max_hz, 144.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_RANGE_LIMITS);

    // A truncated vendor block must not be read past its length; the base
    // block still answers, with the fallback source.
    const uint8_t short_fs[] = {0x1a, 0x00, 0x00, 0x01};
    base_block(edid, 48, 144, 0, 1);
    cta_block(edid + BLOCK, short_fs, sizeof(short_fs));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_RANGE_LIMITS);
}

// Everything that is not a usable range has to read as "unknown", because the
// caller's fallback (guess the floor from the refresh rate) is strictly better
// than a wrong floor.
static void test_rejects(void)
{
    uint8_t edid[BLOCK];
    double min_hz = 1, max_hz = 1;
    enum mp_edid_vrr_source source = MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC;

    // Too short.
    base_block(edid, 48, 144, 0, 0);
    assert_false(mp_edid_vrr_range(edid, 64, &min_hz, &max_hz, &source));
    assert_float_equal(min_hz, 0.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_NONE);

    // Wrong header.
    base_block(edid, 48, 144, 0, 0);
    edid[0] = 0xff;
    assert_false(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                   &source));

    // Checksum does not close: the blob is not what the monitor sent.
    base_block(edid, 48, 144, 0, 0);
    edid[127] ^= 0xff;
    assert_false(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                   &source));

    // No range limits descriptor at all.
    base_block(edid, 48, 144, 0, 0);
    edid[54 + 3] = 0xfc;  // a monitor name descriptor instead
    seal(edid);
    assert_false(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                   &source));

    // A range no display has: reading a descriptor that does not encode
    // refresh rates at all looks exactly like this.
    base_block(edid, 5, 12, 0, 0);
    assert_false(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                   &source));

    // Inverted range.
    base_block(edid, 144, 48, 0, 0);
    assert_false(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                   &source));

    // An extension count the buffer does not actually contain must not be
    // walked off the end.
    base_block(edid, 48, 144, 0, 4);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 48.0, 0.001);

    assert_false(mp_edid_vrr_range(NULL, 0, &min_hz, &max_hz, &source));
    assert_int_equal(source, MP_EDID_VRR_SOURCE_NONE);
}

// A DisplayID 2.0 Adaptive-Sync data block (tag 0x2b) states the panel's
// variable-refresh range, but the parser detects it without parsing it: the
// numeric answer still comes from the base block's range limits, flagged
// with the displayid source so auto refuses instead of mistaking the mode
// range for adaptive-sync proof (the refusal log directs to
// --d3d12-vrr=yes).
static void test_displayid_source(void)
{
    uint8_t edid[BLOCK * 3];
    double min_hz = 0, max_hz = 0;
    enum mp_edid_vrr_source source = MP_EDID_VRR_SOURCE_NONE;

    // Payload content is irrelevant: the block is detected, not parsed.
    const uint8_t as_payload[] = {0x00, 0x00, 48, 144};

    // Adaptive-Sync block plus a base-block range limits descriptor: the
    // numbers are the 0xfd fallback, the source flags the unparsed statement.
    base_block(edid, 48, 144, 0, 1);
    displayid_block(edid + BLOCK, 0x2b, as_payload, sizeof(as_payload));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_float_equal(max_hz, 144.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_DISPLAYID);

    // Without a base-block range limits descriptor there is no numeric range
    // at all, but the source still reports the unparsed DisplayID statement.
    base_block(edid, 48, 144, 0, 1);
    edid[54 + 3] = 0xfc;  // a monitor name descriptor instead
    seal(edid);
    displayid_block(edid + BLOCK, 0x2b, as_payload, sizeof(as_payload));
    assert_false(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                   &source));
    assert_float_equal(min_hz, 0.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_DISPLAYID);

    // A DisplayID block without an Adaptive-Sync data block says nothing
    // about VRR: the base range limits keep their plain fallback source.
    const uint8_t other_payload[] = {0x00, 0x00};
    base_block(edid, 48, 144, 0, 1);
    displayid_block(edid + BLOCK, 0x20, other_payload, sizeof(other_payload));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_int_equal(source, MP_EDID_VRR_SOURCE_RANGE_LIMITS);

    // A corrupt DisplayID structure checksum means the blob is not what the
    // monitor sent: no detection (the extension block checksum is re-sealed,
    // so only the internal checksum can reject it).
    base_block(edid, 48, 144, 0, 1);
    displayid_block(edid + BLOCK, 0x2b, as_payload, sizeof(as_payload));
    edid[BLOCK + 5 + 3 + (int) sizeof(as_payload)] ^= 0xff;
    seal(edid + BLOCK);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_int_equal(source, MP_EDID_VRR_SOURCE_RANGE_LIMITS);

    // A DisplayID block with a 1.x structure revision is not in the 2.x tag
    // space: no detection. The revision byte sits inside the structure
    // checksum, so re-seal both checksums to isolate the revision check.
    base_block(edid, 48, 144, 0, 1);
    displayid_block(edid + BLOCK, 0x2b, as_payload, sizeof(as_payload));
    edid[BLOCK + 1] = 0x12;
    int bytes = 3 + (int) sizeof(as_payload);
    uint8_t sum = 0;
    for (int i = 1; i <= 5 + bytes; i++)
        sum += edid[BLOCK + i];
    edid[BLOCK + 5 + bytes] = (uint8_t) (256 - sum);
    seal(edid + BLOCK);
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_int_equal(source, MP_EDID_VRR_SOURCE_RANGE_LIMITS);

    // A parsed CTA adaptive-sync block wins over a DisplayID one: the parsed
    // statement is the evidence auto needs.
    const uint8_t freesync[] =
        {0x1a, 0x00, 0x00, 0x01, 0x01, 48, 144, 0x00};
    base_block(edid, 24, 144, 0, 2);
    cta_block(edid + BLOCK, freesync, sizeof(freesync));
    displayid_block(edid + 2 * BLOCK, 0x2b, as_payload, sizeof(as_payload));
    assert_true(mp_edid_vrr_range(edid, sizeof(edid), &min_hz, &max_hz,
                                  &source));
    assert_float_equal(min_hz, 48.0, 0.001);
    assert_int_equal(source, MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC);
}

int main(void)
{
    test_range_limits();
    test_vendor_blocks();
    test_displayid_source();
    test_rejects();
    return 0;
}
