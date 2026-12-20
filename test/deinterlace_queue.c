/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#include "common/common.h"
#include "common/global.h"
#include "demux/packet_pool.h"
#include "filters/f_autoconvert.h"
#include "filters/filter_internal.h"
#include "test_utils.h"
#include "video/filter/refqueue.h"
#include "video/hwdec.h"
#include "video/mp_image.h"

// Include the real queue so the test can inspect its private high-water mark.
#include "../video/filter/refqueue.c"

// Only conversion and unrelated media/device services are stubbed. The real
// filter runner and reference queue perform input requests, backpressure,
// field scheduling, EOF/format drains, and reset.
static void passthrough(struct mp_filter *f)
{
    mp_pin_transfer_data(f->ppins[1], f->ppins[0]);
}

struct mp_autoconvert *mp_autoconvert_create(struct mp_filter *parent)
{
    static const struct mp_filter_info info = {.name = "passthrough", .process = passthrough};
    struct mp_autoconvert *c = talloc_zero(parent, struct mp_autoconvert);
    c->f = mp_filter_create(parent, &info);
    mp_filter_add_pin(c->f, MP_PIN_IN, "in");
    mp_filter_add_pin(c->f, MP_PIN_OUT, "out");
    return c;
}

void mp_autoconvert_add_imgfmt(struct mp_autoconvert *c, int fmt, int subfmt) {}
struct demux_packet_pool *demux_packet_pool_get(struct mpv_global *global) { return NULL; }
void hwdec_devices_request_for_img_fmt(struct mp_hwdec_devices *devs,
                                      struct hwdec_imgfmt_request *params) { abort(); }
struct mp_hwdec_ctx *hwdec_devices_get_by_imgfmt_and_type(struct mp_hwdec_devices *devs,
    int fmt, enum AVHWDeviceType type) { abort(); }

void mp_frame_unref(struct mp_frame *frame)
{
    assert_true(frame->type == MP_FRAME_NONE || frame->type == MP_FRAME_VIDEO ||
                frame->type == MP_FRAME_EOF);
    if (frame->type == MP_FRAME_VIDEO)
        talloc_free(frame->data);
    *frame = MP_NO_FRAME;
}

const char *mp_frame_type_str(enum mp_frame_type type) { return "test-video"; }

struct queue_priv {
    struct mp_refqueue *q;
    bool top[64];
    int count;
    bool deint[64];
    int max_queue;
};

static struct mp_filter *root_filter;

static void process(struct mp_filter *f)
{
    struct queue_priv *p = f->priv;
    mp_refqueue_execute_reinit(p->q);
    if (!mp_refqueue_can_output(p->q))
        return;
    if (p->q->num_queue > p->max_queue)
        p->max_queue = p->q->num_queue;
    struct mp_image *cur = mp_refqueue_get(p->q, 0);
    // The second field must never overwrite a temporal reference's source PTS.
    assert_float_equal(cur->pts, cur->dts, 1e-12);
    assert_true(p->count < MP_ARRAY_SIZE(p->top));
    p->top[p->count] = mp_refqueue_is_top_field(p->q);
    p->deint[p->count++] = mp_refqueue_should_deint(p->q);
    struct mp_image *out = mp_image_new_ref(cur);
    if (mp_refqueue_should_deint(p->q))
        out->fields = 0;
    mp_refqueue_write_out_pin(p->q, out);
}

static void reset(struct mp_filter *f)
{
    struct queue_priv *p = f->priv;
    mp_refqueue_flush(p->q);
    p->count = 0;
    p->max_queue = 0;
}

static void destroy(struct mp_filter *f)
{
    struct queue_priv *p = f->priv;
    talloc_free(p->q);
}

static struct mp_filter *create(struct mp_filter *root, int parity)
{
    static const struct mp_filter_info info = {
        .name = "refqueue-test", .priv_size = sizeof(struct queue_priv),
        .process = process, .reset = reset, .destroy = destroy,
    };
    struct mp_filter *f = mp_filter_create(root, &info);
    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    struct queue_priv *p = f->priv;
    p->q = mp_refqueue_alloc(f);
    mp_refqueue_set_refs(p->q, 1, 1);
    mp_refqueue_set_parity(p->q, parity);
    mp_refqueue_set_mode(p->q, MP_MODE_DEINT | MP_MODE_OUTPUT_FIELDS | MP_MODE_INTERLACED_ONLY);
    return f;
}

static int run_case(struct mp_filter *f, const int *fields, const int *widths,
                    int count, double duration, bool packet_duration,
                    int expected, const double *pts, const bool *top)
{
    struct queue_priv *p = f->priv;
    p->max_queue = 0;
    int sent = 0, received = 0;
    bool eof_sent = false, eof = false;
    for (int step = 0; step < 1000 && !eof; step++) {
        struct mp_frame out = mp_pin_out_read(f->pins[1]);
        if (out.type == MP_FRAME_VIDEO) {
            struct mp_image *img = out.data;
            assert_true(received < expected);
            assert_float_equal(img->pts, pts[received], 1e-12);
            if (p->deint[received]) {
                assert_float_equal(img->pkt_duration, duration / 2, 1e-12);
                assert_float_equal(img->nominal_fps, 2 / duration, 1e-9);
                assert_int_equal(img->fields, 0);
                assert_int_equal(p->top[received], top[received]);
            }
            received++;
            mp_frame_unref(&out);
        } else if (out.type == MP_FRAME_EOF) {
            eof = true;
        }
        if (!eof_sent && mp_pin_in_needs_data(f->pins[0])) {
            if (sent < count) {
                struct mp_image *img = mp_image_alloc(IMGFMT_420P, widths ? widths[sent] : 16, 16);
                assert_true(img != NULL);
                img->fields = fields[sent];
                img->pts = img->dts = sent * duration;
                img->pkt_duration = packet_duration ? duration : 0;
                assert_true(mp_pin_in_write(f->pins[0], MAKE_FRAME(MP_FRAME_VIDEO, img)));
                sent++;
            } else {
                assert_true(mp_pin_in_write(f->pins[0], MP_EOF_FRAME));
                eof_sent = true;
            }
        }
        mp_filter_graph_run(root_filter);
    }
    assert_true(eof);
    assert_int_equal(received, expected);
    assert_int_equal(p->count, expected);
    assert_false(mp_filter_has_failed(f));
    int max_queue = p->max_queue;
    mp_filter_reset(f);
    return max_queue;
}

int main(void)
{
    struct mpv_global global = {0};
    struct mp_filter *root = mp_filter_create_root(&global);
    root_filter = root;
    int tff = MP_IMGFIELD_INTERLACED | MP_IMGFIELD_TOP_FIRST;
    int bff = MP_IMGFIELD_INTERLACED;
    int fields[] = {tff, tff, tff};
    double pts[] = {0, 0.02, 0.04, 0.06, 0.08, 0.10};
    bool top[] = {true, false, true, false, true, false};
    struct mp_filter *f = create(root, MP_FIELD_PARITY_AUTO);
    run_case(f, fields, NULL, 3, 0.04, false, 6, pts, top);
    // A lone frame at EOF has only its packet duration to establish cadence.
    run_case(f, fields, NULL, 1, 0.04, true, 2, pts, top);
    talloc_free(f);

    int bottom[] = {bff, bff, bff};
    bool bottom_top[] = {false, true, false, true, false, true};
    f = create(root, MP_FIELD_PARITY_AUTO);
    run_case(f, bottom, NULL, 3, 0.04, true, 6, pts, bottom_top);
    talloc_free(f);
    f = create(root, MP_FIELD_PARITY_TFF);
    run_case(f, bottom, NULL, 3, 0.04, true, 6, pts, top);
    talloc_free(f);
    f = create(root, MP_FIELD_PARITY_BFF);
    run_case(f, fields, NULL, 3, 0.04, true, 6, pts, bottom_top);
    talloc_free(f);

    int mixed[] = {0, tff, bff, 0};
    int widths[] = {16, 16, 32, 32};
    double mixed_pts[] = {0, 0.04, 0.06, 0.08, 0.10, 0.12};
    bool mixed_top[] = {false, true, false, false, true, false};
    f = create(root, MP_FIELD_PARITY_AUTO);
    run_case(f, mixed, widths, 4, 0.04, true, 6, mixed_pts, mixed_top);
    // Reuse after reset with a different cadence; no stale 25 fps tail.
    double fps30[] = {0, 1.0 / 60, 1.0 / 30, 3.0 / 60, 2.0 / 30, 5.0 / 60};
    run_case(f, fields, NULL, 3, 1.0 / 30, false, 6, fps30, top);
    talloc_free(f);

    // Eight past + current + eight future is 17 real retained images. This
    // proves the queue high-water mark, not that a 16-surface decoder reserve
    // plus the existing extra-1 overlap is sufficient; that remains a hardware
    // pool-exhaustion gate.
    f = create(root, MP_FIELD_PARITY_AUTO);
    struct queue_priv *p = f->priv;
    mp_refqueue_set_refs(p->q, 8, 8);
    int many_fields[20];
    double many_pts[40];
    bool many_top[40];
    for (int i = 0; i < 20; i++)
        many_fields[i] = tff;
    for (int i = 0; i < 40; i++) {
        many_pts[i] = i * 0.02;
        many_top[i] = i % 2 == 0;
    }
    int max_hold = run_case(f, many_fields, NULL, 20, 0.04, true,
                            40, many_pts, many_top);
    assert_int_equal(max_hold, 17);
    talloc_free(f);
    talloc_free(root);
    return 0;
}
