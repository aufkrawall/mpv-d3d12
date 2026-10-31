/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Exercise the actual patched start_frame and the linked FFmpeg reference
// allocator/picture-parameter helper. Fake COM pointers are only compared,
// never dereferenced: this test does not create a device or submit GPU work.
#undef COBJMACROS // FFmpeg's private headers define this without a value.
#include "../subprojects/ffmpeg/libavcodec/d3d12va_mpeg2.c"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

struct picture {
    int resource_token;
    AVD3D12VAFrame surface;
    AVFrame frame;
    MPVPicture picture;
    D3D12DecodePictureContext private;
};

struct fixture {
    AVCodecContext avctx;
    AVCodecInternal internal;
    MpegEncContext mpeg;
    D3D12VADecodeContext decode;
    ID3D12Resource *resources[3];
    struct picture pictures[5];
};

static int warnings;

static void log_callback(void *ctx, int level, const char *fmt, va_list args)
{
    (void)ctx;
    if (level <= AV_LOG_WARNING) {
        warnings++;
        vfprintf(stderr, fmt, args);
    }
}

static void init(struct fixture *f)
{
    memset(f, 0, sizeof(*f));
    f->avctx.internal = &f->internal;
    f->avctx.priv_data = &f->mpeg;
    f->avctx.pix_fmt = AV_PIX_FMT_D3D12;
    f->internal.hwaccel_priv_data = &f->decode;
    f->decode.ref_resources = f->resources;
    f->decode.max_num_ref = 3;
    f->mpeg.avctx = &f->avctx;
    f->mpeg.mb_width = 120;
    f->mpeg.mb_height = 68;
    f->mpeg.picture_structure = PICT_FRAME;
    f->mpeg.first_field = 1;
    for (int i = 0; i < 5; i++) {
        struct picture *p = &f->pictures[i];
        p->surface.texture = (ID3D12Resource *)&p->resource_token;
        p->frame.format = AV_PIX_FMT_D3D12;
        p->frame.data[0] = (uint8_t *)&p->surface;
        p->picture.f = &p->frame;
        p->picture.hwaccel_picture_private = &p->private;
    }
}

static DXVA_PictureParameters *start(struct fixture *f, int type, int current,
                                     int last, int next)
{
    f->mpeg.pict_type = type;
    f->mpeg.cur_pic.ptr = &f->pictures[current].picture;
    f->mpeg.last_pic.ptr = last < 0 ? NULL : &f->pictures[last].picture;
    f->mpeg.next_pic.ptr = next < 0 ? NULL : &f->pictures[next].picture;
    CHECK(d3d12va_mpeg2_start_frame(&f->avctx, NULL, NULL, 0) == 0);
    CHECK(warnings == 0);
    DXVA_PictureParameters *pp = &f->pictures[current].private.pp;
    CHECK(pp->wDecodedPictureIndex < 3);
    CHECK(f->resources[pp->wDecodedPictureIndex] == f->pictures[current].surface.texture);
    return pp;
}

static void check_b(struct fixture *f, int current, int last, int next)
{
    DXVA_PictureParameters *pp = start(f, AV_PICTURE_TYPE_B, current, last, next);
    CHECK(pp->wForwardRefPictureIndex < 3);
    CHECK(pp->wBackwardRefPictureIndex < 3);
    CHECK(f->resources[pp->wForwardRefPictureIndex] == f->pictures[last].surface.texture);
    CHECK(f->resources[pp->wBackwardRefPictureIndex] == f->pictures[next].surface.texture);
    CHECK(pp->wForwardRefPictureIndex != pp->wBackwardRefPictureIndex);
    CHECK(pp->wDecodedPictureIndex != pp->wForwardRefPictureIndex);
    CHECK(pp->wDecodedPictureIndex != pp->wBackwardRefPictureIndex);
}

static void test_open_gop(int slot, int field)
{
    struct fixture f;
    init(&f);
    f.resources[slot] = f.pictures[0].surface.texture;
    f.mpeg.picture_structure = field ? field : PICT_FRAME;
    DXVA_PictureParameters *pp = start(&f, AV_PICTURE_TYPE_I, 1, 0, 1);
    unsigned current_slot = pp->wDecodedPictureIndex;
    CHECK(pp->wForwardRefPictureIndex == 0xffff);
    CHECK(pp->wBackwardRefPictureIndex == 0xffff);
    CHECK(f.resources[slot] == f.pictures[0].surface.texture);
    CHECK(current_slot != slot);
    if (field) {
        f.mpeg.first_field = 0;
        f.mpeg.picture_structure = field == PICT_TOP_FIELD ? PICT_BOTTOM_FIELD : PICT_TOP_FIELD;
        pp = start(&f, AV_PICTURE_TYPE_I, 1, 0, 1);
        CHECK(pp->bSecondField);
        CHECK(pp->wDecodedPictureIndex == current_slot);
        CHECK(f.resources[slot] == f.pictures[0].surface.texture);
    }
    f.mpeg.picture_structure = PICT_FRAME;
    check_b(&f, 2, 0, 1);
    check_b(&f, 3, 0, 1);
    // A new P anchor can replace the old one once the cross-GOP B pictures end.
    pp = start(&f, AV_PICTURE_TYPE_P, 4, 1, 4);
    CHECK(f.resources[pp->wForwardRefPictureIndex] == f.pictures[1].surface.texture);
    start(&f, AV_PICTURE_TYPE_I, 0, 4, 0);
    check_b(&f, 2, 4, 0);
    check_b(&f, 3, 4, 0);
}

static void test_boundaries(void)
{
    struct fixture f;
    init(&f);
    start(&f, AV_PICTURE_TYPE_I, 0, -1, 0);
    start(&f, AV_PICTURE_TYPE_P, 1, 0, 1);
    // Flush/reset discards the decoder's picture references, but the resource
    // table can retain stale entries. The next I picture must stand alone.
    f.decode.used_mask = 7;
    start(&f, AV_PICTURE_TYPE_I, 2, -1, 2);
    CHECK(f.decode.used_mask == 0);
    start(&f, AV_PICTURE_TYPE_P, 3, 2, 3);
    // A dummy or non-D3D12 previous picture is not a live hardware anchor.
    init(&f);
    f.pictures[0].picture.dummy = 1;
    start(&f, AV_PICTURE_TYPE_I, 1, 0, 1);
    CHECK(f.decode.used_mask == 0);
    f.pictures[0].picture.dummy = 0;
    f.pictures[0].frame.format = AV_PIX_FMT_YUV420P;
    start(&f, AV_PICTURE_TYPE_I, 2, 0, 2);
    CHECK(f.decode.used_mask == 0);
    // Field prediction may reference the current resource itself; it must
    // reuse its existing index rather than consume a second slot.
    init(&f);
    start(&f, AV_PICTURE_TYPE_I, 0, -1, 0);
    f.mpeg.picture_structure = PICT_BOTTOM_FIELD;
    f.mpeg.first_field = 0;
    DXVA_PictureParameters *pp = start(&f, AV_PICTURE_TYPE_P, 0, 0, 0);
    CHECK(pp->bSecondField);
    CHECK(pp->wDecodedPictureIndex == pp->wForwardRefPictureIndex);
}

int main(void)
{
    av_log_set_callback(log_callback);
    for (int slot = 0; slot < 3; slot++) {
        test_open_gop(slot, 0);
        test_open_gop(slot, PICT_TOP_FIELD);
        test_open_gop(slot, PICT_BOTTOM_FIELD);
    }
    test_boundaries();
    CHECK(warnings == 0);
    puts("MPEG-2 D3D12VA reference regression passed (no GPU required).");
    return 0;
}
