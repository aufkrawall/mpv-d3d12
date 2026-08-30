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
// Not covered: the DisplayID 2.0 Adaptive-Sync data block. Displays that state
// their range *only* there fall back to the range-limits descriptor, and from
// there to the half-the-maximum guess - i.e. to the behaviour that predates
// this parser, never to something worse.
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
                   payload[2] == 0xc4 && len >= 9)
        {
            // HDMI Forum: 6-bit minimum, 10-bit maximum split over two bytes.
            r = (struct edid_range){ payload[7] & 0x3f,
                                     ((payload[7] & 0xc0) << 2) | payload[8] };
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

bool mp_edid_vrr_range(const uint8_t *edid, size_t size,
                       double *min_hz, double *max_hz)
{
    *min_hz = *max_hz = 0;
    if (!edid || size < EDID_BLOCK_SIZE)
        return false;
    if (memcmp(edid, edid_magic, sizeof(edid_magic)) || !block_checksum_ok(edid))
        return false;

    size_t blocks = size / EDID_BLOCK_SIZE - 1;
    if (blocks > edid[126])
        blocks = edid[126];

    struct edid_range r = {0};
    bool found = false;
    for (size_t i = 0; i < blocks; i++) {
        const uint8_t *block = edid + EDID_BLOCK_SIZE * (i + 1);
        struct edid_range cta = {0};
        if (block_checksum_ok(block) && parse_cta_block(block, &cta) &&
            (!found || cta.min_hz > r.min_hz))
        {
            r = cta;
            found = true;
        }
    }
    if (!found)
        found = parse_range_limits(edid, &r);
    if (!found)
        return false;

    *min_hz = r.min_hz;
    *max_hz = r.max_hz;
    return true;
}
