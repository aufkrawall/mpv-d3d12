/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#include "common/common.h"
#include "common/global.h"
#include "demux/packet_pool.h"
#include "filters/f_autoconvert.h"
#include "filters/filter_internal.h"
#include "options/m_config.h"
#include "test_utils.h"
#include "video/hwdec.h"
#include "video/mp_image.h"

// Include the actual auto-filter implementation so the test can inspect its
// private state. Only the inserted hardware filter and unrelated services are
// mocked; the real filter runner and mp_subfilter drain code are used.
#include "../filters/f_auto_filters.c"

#define OPT_BASE_STRUCT struct filter_opts
const struct m_sub_options filter_conf = {
    .opts = (const struct m_option[]){
        {"deinterlace", OPT_CHOICE(deinterlace,
            {"no", 0}, {"yes", 1}, {"auto", -1})},
        {"deinterlace-field-parity", OPT_CHOICE(field_parity,
            {"tff", MP_FIELD_PARITY_TFF},
            {"bff", MP_FIELD_PARITY_BFF},
            {"auto", MP_FIELD_PARITY_AUTO})},
        {0}
    },
    .size = sizeof(OPT_BASE_STRUCT),
    .defaults = &(const struct filter_opts){
        .field_parity = MP_FIELD_PARITY_AUTO,
    },
    .change_flags = UPDATE_IMGPAR,
};
#undef OPT_BASE_STRUCT

static int mock_creates;
static int mock_eofs;
static bool mock_hold_eof;
static struct mp_filter *mock_current;

static void passthrough(struct mp_filter *f)
{
    mp_pin_transfer_data(f->ppins[1], f->ppins[0]);
}

struct mp_autoconvert *mp_autoconvert_create(struct mp_filter *parent)
{
    static const struct mp_filter_info info = {
        .name = "passthrough", .process = passthrough,
    };
    struct mp_autoconvert *c = talloc_zero(parent, struct mp_autoconvert);
    c->f = mp_filter_create(parent, &info);
    mp_filter_add_pin(c->f, MP_PIN_IN, "in");
    mp_filter_add_pin(c->f, MP_PIN_OUT, "out");
    return c;
}

void mp_autoconvert_add_imgfmt(struct mp_autoconvert *c, int fmt, int subfmt) {}
void mp_autoconvert_add_all_sw_imgfmts(struct mp_autoconvert *c) {}
bool mp_autoconvert_probe_input_video(struct mp_autoconvert *c,
                                      struct mp_image *img) { return true; }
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
bool mp_frame_is_signaling(struct mp_frame frame) { return frame.type == MP_FRAME_EOF; }
bool mp_sws_supports_input(int imgfmt) { return true; }

// Unused audio paths in f_auto_filters.c/f_utils.c still need link stubs.
int mp_aframe_get_format(struct mp_aframe *frame) { return 0; }
int mp_aframe_get_size(struct mp_aframe *frame) { return 0; }
struct mp_aframe *mp_aframe_create(void) { return NULL; }
void mp_aframe_config_copy(struct mp_aframe *dst, struct mp_aframe *src) {}
bool mp_aframe_config_equals(struct mp_aframe *a, struct mp_aframe *b) { return true; }
void mp_aframe_copy_attributes(struct mp_aframe *dst, struct mp_aframe *src) {}
struct mp_aframe_pool *mp_aframe_pool_create(void *ta_parent) { return NULL; }
int mp_aframe_pool_allocate(struct mp_aframe_pool *pool,
                            struct mp_aframe *frame, int samples) { return -1; }
bool mp_aframe_copy_samples(struct mp_aframe *dst, int dst_offset,
                            struct mp_aframe *src, int src_offset,
                            int samples) { return false; }
void mp_aframe_skip_samples(struct mp_aframe *frame, int samples) {}
bool mp_aframe_set_silence(struct mp_aframe *frame, int offset, int samples)
{
    return false;
}
bool mp_aframe_set_size(struct mp_aframe *frame, int samples) { return false; }

struct mock_priv {
    struct mp_frame pending;
};

static void mock_destroy(struct mp_filter *f)
{
    struct mock_priv *p = f->priv;
    mp_frame_unref(&p->pending);
    if (mock_current == f)
        mock_current = NULL;
}

static void mock_process(struct mp_filter *f)
{
    struct mock_priv *p = f->priv;
    if (p->pending.type) {
        if (mp_pin_in_needs_data(f->ppins[1])) {
            mp_pin_in_write(f->ppins[1], p->pending);
            p->pending = MP_NO_FRAME;
        }
        return;
    }
    if (!mp_pin_can_transfer_data(f->ppins[1], f->ppins[0]))
        return;

    struct mp_frame frame = mp_pin_out_read(f->ppins[0]);
    if (frame.type == MP_FRAME_EOF && mock_hold_eof) {
        mock_eofs++;
        p->pending = frame;
        return;
    }
    mp_pin_in_write(f->ppins[1], frame);
    if (frame.type != MP_FRAME_EOF)
        mp_pin_out_request_data_next(f->ppins[0]);
}

struct mp_filter *mp_create_user_filter(struct mp_filter *parent,
                                        enum mp_output_chain_type type,
                                        const char *name, char **args)
{
    assert_string_equal(name, "d3d11vpp");
    static const struct mp_filter_info info = {
        .name = "mock-d3d11vpp",
        .priv_size = sizeof(struct mock_priv),
        .process = mock_process,
        .destroy = mock_destroy,
    };
    struct mp_filter *f = mp_filter_create(parent, &info);
    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    mock_creates++;
    mock_current = f;
    return f;
}

struct harness {
    struct mpv_global global;
    struct mp_filter *root;
    struct mp_filter *deint;
    struct deint_priv *p;
    double next_pts;
};

static void harness_init(struct harness *h)
{
    *h = (struct harness){0};
    mock_creates = 0;
    mock_eofs = 0;
    mock_hold_eof = false;
    mock_current = NULL;

    h->global.config = m_config_shadow_new(&filter_conf);
    h->root = mp_filter_create_root(&h->global);
    h->deint = mp_deint_create(h->root);
    assert_true(h->deint != NULL);
    h->p = h->deint->priv;

    // Prime the external output request so the input side can accept frame 1.
    mp_pin_out_request_data(h->deint->pins[1]);
}

static void harness_destroy(struct harness *h)
{
    talloc_free(h->root);
    talloc_free(h->global.config);
    mock_current = NULL;
}

static void set_mode(struct harness *h, int mode)
{
    struct filter_opts *opts = h->p->opts->opts;
    opts->deinterlace = mode;
    m_config_cache_write_opt(h->p->opts, &opts->deinterlace);
}

static void set_parity(struct harness *h, int parity)
{
    struct filter_opts *opts = h->p->opts->opts;
    opts->field_parity = parity;
    m_config_cache_write_opt(h->p->opts, &opts->field_parity);
}

static void run_graph(struct harness *h, int rounds)
{
    for (int i = 0; i < rounds; i++)
        mp_filter_graph_run(h->root);
}

static void send_frame(struct harness *h, int fields)
{
    struct mp_image *img = mp_image_alloc(IMGFMT_420P, 16, 16);
    assert_true(img != NULL);
    // The auto filter only inspects the format and metadata. Keep real image
    // storage from the software allocation while presenting a D3D11 frame.
    img->imgfmt = IMGFMT_D3D11;
    img->params.imgfmt = IMGFMT_D3D11;
    img->fields = fields;
    img->pts = img->dts = h->next_pts;
    h->next_pts += 0.04;
    // Reset clears pin demand; restore it before each external input.
    mp_pin_out_request_data(h->deint->pins[1]);
    assert_true(mp_pin_in_needs_data(h->deint->pins[0]));
    assert_true(mp_pin_in_write(h->deint->pins[0],
                                MAKE_FRAME(MP_FRAME_VIDEO, img)));
    run_graph(h, 2);
}

static int read_outputs(struct harness *h)
{
    int count = 0;
    while (mp_pin_out_request_data(h->deint->pins[1])) {
        struct mp_frame frame = mp_pin_out_read(h->deint->pins[1]);
        if (!frame.type)
            break;
        assert_int_equal(frame.type, MP_FRAME_VIDEO);
        count++;
        mp_frame_unref(&frame);
    }
    return count;
}

static void send_and_drain(struct harness *h, int fields)
{
    send_frame(h, fields);
    read_outputs(h);
}

static void release_mock_eof(struct harness *h)
{
    mock_hold_eof = false;
    if (mock_current)
        mp_filter_wakeup(mock_current);
    run_graph(h, 3);
}

static void set_output_blocked(struct harness *h, bool blocked)
{
    if (blocked) {
        mp_pin_disconnect(h->deint->pins[1]);
    } else {
        mp_pin_set_manual_connection(h->deint->pins[1], true);
        mp_pin_out_request_data(h->deint->pins[1]);
    }
    mp_filter_wakeup(h->deint);
    if (mock_current)
        mp_filter_wakeup(mock_current);
    run_graph(h, 3);
}

static void test_parity_drain_and_backpressure(void)
{
    struct harness h;
    harness_init(&h);
    int tff = MP_IMGFIELD_INTERLACED | MP_IMGFIELD_TOP_FIRST;
    set_mode(&h, -1);
    send_and_drain(&h, tff);
    assert_int_equal(mock_creates, 1);
    assert_int_equal(h.p->progressive_run, 0);

    for (int i = 0; i < 3; i++)
        send_and_drain(&h, 0);
    assert_int_equal(h.p->progressive_run, 3);

    set_parity(&h, MP_FIELD_PARITY_TFF);
    mock_hold_eof = true;
    send_frame(&h, 0);
    assert_true(h.p->drain_pending);
    assert_int_equal(h.p->progressive_run, 4);
    assert_int_equal(mock_eofs, 1);
    assert_int_equal(mock_creates, 1);

    // Disconnecting the public output prevents the old filter's EOF from
    // being read, while the input frame and latched decision remain held.
    set_output_blocked(&h, true);
    run_graph(&h, 3);
    assert_int_equal(h.p->progressive_run, 4);
    release_mock_eof(&h);
    assert_true(h.p->drain_pending);
    assert_int_equal(h.p->progressive_run, 4);
    assert_int_equal(mock_creates, 1);

    // Reconnecting lets the drain finish exactly once and output the held
    // input through the recreated filter.
    set_output_blocked(&h, false);
    assert_int_equal(read_outputs(&h), 1);
    assert_false(h.p->drain_pending);
    assert_int_equal(h.p->progressive_run, 4);
    assert_int_equal(mock_creates, 2);
    assert_true(h.p->sub.filter != NULL);
    assert_int_equal(h.p->active_parity, MP_FIELD_PARITY_TFF);
    harness_destroy(&h);
}

static void test_mode_threshold_reset_and_reentry(void)
{
    struct harness h;
    harness_init(&h);
    int tff = MP_IMGFIELD_INTERLACED | MP_IMGFIELD_TOP_FIRST;
    set_mode(&h, 1);
    for (int i = 0; i < 5; i++)
        send_and_drain(&h, 0);
    assert_int_equal(mock_creates, 1);
    assert_int_equal(h.p->progressive_run, 5);

    // Yes -> auto below the threshold must recreate after the mode-change
    // drain, without counting the held frame a second time.
    set_mode(&h, -1);
    mock_hold_eof = true;
    send_frame(&h, 0);
    assert_true(h.p->drain_pending);
    assert_int_equal(h.p->progressive_run, 6);
    release_mock_eof(&h);
    assert_false(h.p->drain_pending);
    assert_int_equal(mock_creates, 2);
    assert_true(h.p->sub.filter != NULL);
    assert_int_equal(h.p->active_deinterlace, -1);
    assert_int_equal(h.p->progressive_run, 6);
    read_outputs(&h);

    while (h.p->progressive_run < MP_DEINT_AUTO_RELEASE_FRAMES - 1)
        send_and_drain(&h, 0);
    assert_int_equal(h.p->progressive_run, MP_DEINT_AUTO_RELEASE_FRAMES - 1);
    assert_true(h.p->sub.filter != NULL);

    // Frame 120 starts the release drain. Retries stay at 120, and the latched
    // false decision keeps the filter out after the drain completes.
    mock_hold_eof = true;
    send_frame(&h, 0);
    assert_true(h.p->drain_pending);
    assert_int_equal(h.p->progressive_run, MP_DEINT_AUTO_RELEASE_FRAMES);
    run_graph(&h, 3);
    assert_int_equal(h.p->progressive_run, MP_DEINT_AUTO_RELEASE_FRAMES);
    release_mock_eof(&h);
    assert_false(h.p->drain_pending);
    assert_true(h.p->sub.filter == NULL);
    assert_int_equal(mock_creates, 2);
    read_outputs(&h);

    // A newly flagged frame re-enters immediately.
    send_and_drain(&h, tff);
    assert_int_equal(mock_creates, 3);
    assert_true(h.p->sub.filter != NULL);
    assert_int_equal(h.p->progressive_run, 0);

    // Reset outside a drain keeps the actual filter but starts a fresh run.
    for (int i = 0; i < 5; i++)
        send_and_drain(&h, 0);
    assert_int_equal(h.p->progressive_run, 5);
    mp_filter_reset(h.deint);
    assert_int_equal(h.p->progressive_run, 0);
    assert_false(h.p->drain_pending);
    assert_true(h.p->sub.filter != NULL);
    send_and_drain(&h, 0);
    assert_int_equal(h.p->progressive_run, 1);
    assert_int_equal(mock_creates, 3);

    // Reset during a drain cancels the old decision and buffered input.
    set_parity(&h, MP_FIELD_PARITY_BFF);
    mock_hold_eof = true;
    send_frame(&h, 0);
    assert_true(h.p->drain_pending);
    assert_int_equal(h.p->progressive_run, 2);
    mp_filter_reset(h.deint);
    assert_false(h.p->drain_pending);
    assert_int_equal(h.p->progressive_run, 0);
    assert_true(h.p->sub.filter == NULL);
    assert_int_equal(h.p->sub.frame.type, MP_FRAME_NONE);
    mock_hold_eof = false;
    run_graph(&h, 3);

    // No stale recreation from the canceled drain; a new flag is required.
    send_and_drain(&h, 0);
    assert_int_equal(mock_creates, 3);
    assert_true(h.p->sub.filter == NULL);
    assert_int_equal(h.p->progressive_run, 1);
    send_and_drain(&h, tff);
    assert_int_equal(mock_creates, 4);
    assert_true(h.p->sub.filter != NULL);
    assert_int_equal(h.p->progressive_run, 0);
    harness_destroy(&h);
}

int main(void)
{
    test_parity_drain_and_backpressure();
    test_mode_threshold_reset_and_reentry();
    return 0;
}
