/* Copyright (C) 2026 the mpv developers
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <string.h>

#include "test_utils.h"
#include "video/out/fg/model.h"

// A blob is data, not code, but it is also the shape a user-supplied model
// would arrive in, so every malformed variant below must be rejected rather
// than read out of bounds.

#define HEADER_SIZE 40
#define ENTRY_SIZE  40

static void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xFF;
    p[1] = (v >> 8) & 0xFF;
    p[2] = (v >> 16) & 0xFF;
    p[3] = (v >> 24) & 0xFF;
}

static void wr_u64(uint8_t *p, uint64_t v)
{
    wr_u32(p, (uint32_t) v);
    wr_u32(p + 4, (uint32_t) (v >> 32));
}

// One conv tensor [2,1,1,3] plus one bias [2], fp32.
#define N_TENSORS 2
#define CONV_ELEMS 6
#define BIAS_ELEMS 2

static size_t build_blob(uint8_t *out, size_t cap)
{
    const char *names = "w\0b\0";
    size_t names_len = 4;
    uint32_t table_off = HEADER_SIZE;
    uint32_t names_off = table_off + ENTRY_SIZE * N_TENSORS;
    uint32_t data_off = (names_off + names_len + 15) / 16 * 16;
    uint32_t conv_bytes = CONV_ELEMS * 4;
    uint32_t bias_off = (conv_bytes + 15) / 16 * 16;
    uint32_t data_size = bias_off + BIAS_ELEMS * 4;
    size_t total = data_off + data_size;
    assert_true(total <= cap);
    memset(out, 0, total);

    memcpy(out, FG_MODEL_MAGIC, 8);
    wr_u32(out + 8, FG_MODEL_VERSION);
    wr_u32(out + 12, FG_ARCH_RIFE_IFNET_425);
    wr_u32(out + 16, FG_DTYPE_F32);
    wr_u32(out + 20, N_TENSORS);
    wr_u32(out + 24, table_off);
    wr_u32(out + 28, names_off);
    wr_u32(out + 32, data_off);
    wr_u32(out + 36, data_size);

    uint8_t *e = out + table_off;
    wr_u32(e + 0, 0);                       // name "w"
    wr_u32(e + 4, FG_TENSOR_CONV);
    wr_u32(e + 8, 2); wr_u32(e + 12, 1); wr_u32(e + 16, 1); wr_u32(e + 20, 3);
    wr_u64(e + 24, 0);
    wr_u64(e + 32, conv_bytes);

    e += ENTRY_SIZE;
    wr_u32(e + 0, 2);                       // name "b"
    wr_u32(e + 4, FG_TENSOR_BIAS);
    wr_u32(e + 8, 2); wr_u32(e + 12, 1); wr_u32(e + 16, 1); wr_u32(e + 20, 1);
    wr_u64(e + 24, bias_off);
    wr_u64(e + 32, BIAS_ELEMS * 4);

    memcpy(out + names_off, names, names_len);
    return total;
}

static void check_rejects(const uint8_t *blob, size_t size, const char *what)
{
    const char *error = NULL;
    struct fg_model *m = fg_model_parse(NULL, blob, size, &error);
    if (m) {
        printf("FAIL: accepted a blob with %s\n", what);
        fg_model_free(&m);
        assert_true(false);
    }
    assert_true(error != NULL);
}

int main(void)
{
    uint8_t good[512];
    size_t size = build_blob(good, sizeof(good));

    // Valid blob parses, and the table round-trips.
    const char *error = NULL;
    struct fg_model *m = fg_model_parse(NULL, good, size, &error);
    assert_true(m != NULL);
    assert_true(error == NULL);
    assert_int_equal(m->num_tensors, N_TENSORS);
    assert_int_equal(m->arch, FG_ARCH_RIFE_IFNET_425);
    assert_int_equal(m->dtype, FG_DTYPE_F32);

    const struct fg_tensor *w = fg_model_find(m, "w");
    assert_true(w != NULL);
    assert_int_equal(w->kind, FG_TENSOR_CONV);
    assert_int_equal(w->dims[0], 2);
    assert_int_equal(w->dims[3], 3);
    assert_int_equal((int) fg_tensor_elems(w), CONV_ELEMS);

    const struct fg_tensor *b = fg_model_find(m, "b");
    assert_true(b != NULL);
    assert_int_equal(b->kind, FG_TENSOR_BIAS);
    assert_int_equal((int) fg_tensor_elems(b), BIAS_ELEMS);

    assert_true(fg_model_find(m, "nope") == NULL);
    fg_model_free(&m);
    assert_true(m == NULL);

    // Rejections. Each corrupts exactly one field of an otherwise valid blob.
    uint8_t bad[512];

    check_rejects(good, HEADER_SIZE - 1, "a truncated header");

    memcpy(bad, good, size);
    bad[0] = 'X';
    check_rejects(bad, size, "bad magic");

    memcpy(bad, good, size);
    wr_u32(bad + 8, FG_MODEL_VERSION + 1);
    check_rejects(bad, size, "an unsupported version");

    memcpy(bad, good, size);
    wr_u32(bad + 12, 0xBEEF);
    check_rejects(bad, size, "an unknown architecture");

    memcpy(bad, good, size);
    wr_u32(bad + 16, 99);
    check_rejects(bad, size, "an unknown dtype");

    memcpy(bad, good, size);
    wr_u32(bad + 20, 0);
    check_rejects(bad, size, "zero tensors");

    memcpy(bad, good, size);
    wr_u32(bad + 20, 1u << 24);
    check_rejects(bad, size, "an implausible tensor count");

    // Data region claims to extend past the end of the blob.
    memcpy(bad, good, size);
    wr_u32(bad + 36, (uint32_t) size);
    check_rejects(bad, size, "an oversized data region");

    // A tensor whose data runs past the data region.
    memcpy(bad, good, size);
    wr_u64(bad + HEADER_SIZE + 32, 1u << 20);
    check_rejects(bad, size, "a tensor extending past the data region");

    // A tensor whose declared size contradicts its dimensions: the mismatch
    // that would make a GPU upload read the wrong number of weights.
    memcpy(bad, good, size);
    wr_u32(bad + HEADER_SIZE + 8, 4);
    check_rejects(bad, size, "dims that disagree with the data size");

    // Offset and size that only fit because their sum wraps around. Accepting
    // it would point the tensor in front of the data region.
    memcpy(bad, good, size);
    wr_u64(bad + HEADER_SIZE + 24, UINT64_MAX - CONV_ELEMS * 4 + 1);
    check_rejects(bad, size, "an offset that wraps around");
    wr_u64(bad + HEADER_SIZE + 24, UINT64_MAX - 63);
    check_rejects(bad, size, "an offset close to the wraparound");

    // Dims whose product is 2^64, which truncates to 0 elements.
    memcpy(bad, good, size);
    for (int d = 0; d < 4; d++)
        wr_u32(bad + HEADER_SIZE + 8 + 4 * d, 1u << 16);
    wr_u64(bad + HEADER_SIZE + 32, 0);
    check_rejects(bad, size, "dims whose product overflows");

    // Dimensions of zero, and a multi-dimensional bias.
    memcpy(bad, good, size);
    wr_u32(bad + HEADER_SIZE + 8, 0);
    wr_u64(bad + HEADER_SIZE + 32, 0);
    check_rejects(bad, size, "an empty tensor");
    memcpy(bad, good, size);
    wr_u32(bad + HEADER_SIZE + ENTRY_SIZE + 12, 2);
    check_rejects(bad, size, "a bias with more than one dimension");

    // Unknown tensor kind.
    memcpy(bad, good, size);
    wr_u32(bad + HEADER_SIZE + 4, 7);
    check_rejects(bad, size, "an unknown tensor kind");

    // Name offset pointing outside the string blob.
    memcpy(bad, good, size);
    wr_u32(bad + HEADER_SIZE, 1u << 20);
    check_rejects(bad, size, "a name offset out of range");

    return 0;
}
