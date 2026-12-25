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

// EDID parsing, limited to the one thing the VRR presentation path needs and
// no Windows API answers: the range over which the panel varies its refresh
// rate. See edid.h for why. Deliberately free of platform headers so the
// parser can be unit tested.

#include <string.h>

#include "edid.h"

#define EDID_BLOCK_SIZE 128

// Fixed header of an EDID 1.x base block.
static const uint8_t edid_magic[8] =
    {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};

// Refresh rates outside this range are a mis-parse, not a display: the byte
// we read may belong to a descriptor that does not encode refresh rates at
// all, and feeding a nonsense floor into the multiple rule is worse than
// having no floor.
#define EDID_RATE_MIN 20
#define EDID_RATE_MAX 1000

// AMD FreeSync VSDB payload sizes, including the three-byte OUI. Versions 1
// and 2 carry one-byte min/max rates. Version 3 retains the minimum but moves
// the maximum to an extended field, with another two high bits in byte 20
// when the optional tail is present.
#define AMD_VSDB_V1_LEN 8
#define AMD_VSDB_V2_LEN 13
#define AMD_VSDB_V3_MIN_LEN 15
#define AMD_VSDB_V3_MAX_EXT2_LEN 21

struct edid_range {
    double min_hz, max_hz;
};

static bool range_sane(struct edid_range r)
{
    return r.min_hz >= EDID_RATE_MIN && r.max_hz > r.min_hz &&
           r.max_hz <= EDID_RATE_MAX;
}

static bool block_checksum_ok(const uint8_t *block)
{
    uint8_t sum = 0;
    for (int i = 0; i < EDID_BLOCK_SIZE; i++)
        sum += block[i];
    return sum == 0;
}

// Display Range Limits descriptor (tag 0xfd), one of the four 18-byte
// descriptors in the base block. This is the *mode* range, which can be wider
// than the range the panel actually varies its refresh over - it is the
// fallback, used only when no adaptive-sync block states the real one.
static bool parse_range_limits(const uint8_t *edid, struct edid_range *out)
{
    // Rates are one byte each, so EDID 1.4 encodes anything above 255 Hz with
    // an offset flag; earlier revisions have a reserved 0 in that byte.
    bool edid_14 = edid[18] > 1 || (edid[18] == 1 && edid[19] >= 4);
    for (int i = 0; i < 4; i++) {
        const uint8_t *d = edid + 54 + i * 18;
        if (d[0] || d[1] || d[2] || d[3] != 0xfd)
            continue;
        struct edid_range r = { d[5], d[6] };
        if (edid_14) {
            // EDID 1.4 escapes the one-byte rate fields with two offset
            // flags in byte 4 (bit 0: minimum, bit 1: maximum), each worth
            // +255. The minimum flag is applied only when the pair is set:
            // a valid range never needs it alone (min <= max forces the
            // maximum flag along), so a lone minimum flag is a sloppy
            // encoder, and ignoring it keeps that descriptor usable instead
            // of producing an inverted range that fails the sanity check
            // below.
            if ((d[4] & 0x03) == 0x03)
                r.min_hz += 255;
            if ((d[4] & 0x03) >= 0x02)
                r.max_hz += 255;
        }
        if (!range_sane(r))
            continue;
        *out = r;
        return true;
    }
    return false;
}

static bool parse_amd_freesync(const uint8_t *payload, int len,
                               struct edid_range *out)
{
    if (len < 4)
        return false;

    int version = payload[3];
    int min_len = version == 1 ? AMD_VSDB_V1_LEN
                : version == 2 ? AMD_VSDB_V2_LEN
                : version >= 3 ? AMD_VSDB_V3_MIN_LEN : 0;
    if (!min_len || len < min_len)
        return false;

    // Bit 0 states that the panel supports FreeSync. Byte 5 is the minimum
    // for every known version; v1/v2 keep the maximum in byte 6.
    if (!(payload[4] & 0x01))
        return false;
    struct edid_range r = { payload[5], payload[6] };

    // In v3 the maximum is a 10-bit field in bytes 13/14. A 21-byte payload
    // extends it to 12 bits with the low two bits of byte 20. Versions newer
    // than v3 are parsed as its backwards-compatible prefix.
    if (version >= 3) {
        int max_hz = payload[13] | ((payload[14] & 0x03) << 8);
        if (len >= AMD_VSDB_V3_MAX_EXT2_LEN)
            max_hz |= (payload[20] & 0x03) << 10;
        r.max_hz = max_hz;
    }

    if (!range_sane(r))
        return false;
    *out = r;
    return true;
}

// Adaptive-sync ranges stated by a CTA-861 extension block. Two vendor blocks
// carry one: AMD's FreeSync block (DisplayPort and HDMI FreeSync displays) and
// the HDMI Forum block (HDMI 2.1 VRR). Unlike the base block's range limits
// these describe the variable-refresh range itself, so they win.
//
// The DisplayID 2.0 Adaptive-Sync data block is detected (see
// parse_displayid_adaptive_sync) but not parsed: a display that states its
// range only there reports MP_EDID_VRR_SOURCE_DISPLAYID, so auto refuses
// instead of mistaking the 0xfd mode range for adaptive-sync proof, and the
// refusal log directs to --d3d12-vrr=yes.
static bool parse_cta_block(const uint8_t *block, struct edid_range *out)
{
    if (block[0] != 0x02 || block[1] < 3)
        return false;
    // Byte 2 is where the detailed timing descriptors start, i.e. the end of
    // the data block collection.
    int dtd_start = block[2];
    if (dtd_start <= 4 || dtd_start > EDID_BLOCK_SIZE)
        return false;

    bool found = false;
    for (int i = 4; i < dtd_start;) {
        int tag = block[i] >> 5;
        int len = block[i] & 0x1f;
        const uint8_t *payload = block + i + 1;
        if (len < 1 || i + 1 + len > dtd_start)
            break;
        i += 1 + len;
        if (tag != 3 || len < 3) // vendor specific data block
            continue;

        struct edid_range r = {0};
        if (payload[0] == 0x1a && payload[1] == 0x00 && payload[2] == 0x00)
        {
            if (!parse_amd_freesync(payload, len, &r))
                continue;
        } else if (payload[0] == 0xd8 && payload[1] == 0x5d &&
                   payload[2] == 0xc4 && len >= 10)
        {
            // HDMI Forum VSDB (HDMI 2.1): payload[0..2] = OUI, [3] = version,
            // [4] = max TMDS, [5..6] = features, [7] = gaming flags (MDelta,
            // CinemaVRR, CNMVRR, FVA, ALLM), [8] = VRRmin[5:0] | VRRmax[9:8]<<6,
            // [9] = VRRmax[7:0].
            r = (struct edid_range){ payload[8] & 0x3f,
                                     ((payload[8] & 0xc0) << 2) | payload[9] };
        } else {
            continue;
        }
        // Several blocks can be present (a monitor with both DP and HDMI
        // inputs describes both, and EDID does not say which input is live).
        // Take the highest floor: presenting above the floor of an input we
        // are not on costs a slightly higher refresh rate, presenting below
        // the floor of the one we are on costs the declared cadence.
        if (range_sane(r) && (!found || r.min_hz > out->min_hz)) {
            *out = r;
            found = true;
        }
    }
    return found;
}

// Detect a DisplayID 2.0 extension block (tag 0x70) carrying an Adaptive-Sync
// data block (tag 0x2b). Detected but not parsed: the block states the
// panel's variable-refresh range, and until it is parsed a range reported
// from elsewhere must not be treated as that statement.
//
// Layout per VESA DisplayID 2.0, matching the Linux kernel's drm_displayid.c
// iterator: after the 0x70 tag a 4-byte header (structure revision, payload
// byte count, product id, extension count), then data blocks of
// tag/revision/length + payload starting at offset 5 and occupying
// [5, 5 + bytes); the structure ends with its own checksum byte at
// 5 + bytes, before the EDID extension block's checksum at byte 127.
static bool parse_displayid_adaptive_sync(const uint8_t *block)
{
    if (block[0] != 0x70)
        return false;
    // Structure revision 0x2x = DisplayID 2.x; the 0x2b tag is only defined
    // in that tag space.
    if ((block[1] & 0xf0) != 0x20)
        return false;
    int bytes = block[2];
    // The structure (header + payload + its checksum, from offset 1) must
    // fit before the extension block's own checksum byte.
    if (bytes < 1 || bytes > 121)
        return false;
    uint8_t sum = 0;
    for (int i = 1; i <= 5 + bytes; i++)
        sum += block[i];
    if (sum != 0)
        return false;
    int end = 5 + bytes;
    for (int i = 5; i + 3 <= end;) {
        int tag = block[i];
        int len = block[i + 2];
        if (i + 3 + len > end)
            break;
        if (tag == 0x2b)
            return true;
        i += 3 + len;
    }
    return false;
}

const char *mp_edid_vrr_source_name(enum mp_edid_vrr_source source)
{
    switch (source) {
    case MP_EDID_VRR_SOURCE_RANGE_LIMITS:      return "range-limits";
    case MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC: return "cta-adaptive-sync";
    case MP_EDID_VRR_SOURCE_DISPLAYID:         return "displayid";
    default:                                   return "none";
    }
}

bool mp_edid_vrr_range(const uint8_t *edid, size_t size,
                       double *min_hz, double *max_hz,
                       enum mp_edid_vrr_source *source)
{
    *min_hz = *max_hz = 0;
    *source = MP_EDID_VRR_SOURCE_NONE;
    if (!edid || size < EDID_BLOCK_SIZE)
        return false;
    if (memcmp(edid, edid_magic, sizeof(edid_magic)) || !block_checksum_ok(edid))
        return false;

    size_t blocks = size / EDID_BLOCK_SIZE - 1;
    if (blocks > edid[126])
        blocks = edid[126];

    struct edid_range r = {0};
    bool found = false;
    bool displayid_adaptive_sync = false;
    for (size_t i = 0; i < blocks; i++) {
        const uint8_t *block = edid + EDID_BLOCK_SIZE * (i + 1);
        if (!block_checksum_ok(block))
            continue;
        struct edid_range cta = {0};
        if (parse_cta_block(block, &cta) &&
            (!found || cta.min_hz > r.min_hz))
        {
            r = cta;
            found = true;
        }
        if (parse_displayid_adaptive_sync(block))
            displayid_adaptive_sync = true;
    }
    if (found) {
        *source = MP_EDID_VRR_SOURCE_CTA_ADAPTIVE_SYNC;
    } else {
        // No adaptive-sync vendor block: the base block's range limits are
        // the *mode* range, which fixed-refresh panels carry too. Report it
        // numerically (yes mode and paused refresh still use it) but flag
        // the source, so auto does not mistake it for adaptive-sync proof.
        // A DisplayID 2.0 Adaptive-Sync block means the real range is stated
        // in a block this parser does not read.
        found = parse_range_limits(edid, &r);
        *source = displayid_adaptive_sync ? MP_EDID_VRR_SOURCE_DISPLAYID
                : found ? MP_EDID_VRR_SOURCE_RANGE_LIMITS
                : MP_EDID_VRR_SOURCE_NONE;
    }
    if (!found)
        return false;

    *min_hz = r.min_hz;
    *max_hz = r.max_hz;
    return true;
}
