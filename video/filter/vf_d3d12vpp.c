/*
 * This file is part of mpv.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include <libavutil/hwcontext.h>

#include "common/common.h"
#include "filters/filter_internal.h"
#include "filters/user_filters.h"
#include "options/m_option.h"
#include "video/fmt-conversion.h"
#include "video/hwdec.h"
#include "video/mp_image.h"
#include "d3d12_deinterlace.h"
#include "refqueue.h"

struct opts {
    bool interlaced_only;
    int parity;
    int method;
};

struct priv {
    struct opts *opts;
    struct mp_refqueue *queue;
    struct mp_d3d12_deint *gpu;
};

static void process(struct mp_filter *f)
{
    struct priv *p = f->priv;
    if (mp_refqueue_execute_reinit(p->queue)) {
        mp_d3d12_deint_destroy(&p->gpu);
        mp_refqueue_set_refs(p->queue, 1, 1);
    }
    if (!mp_refqueue_can_output(p->queue))
        return;
    struct mp_image *cur = mp_refqueue_get(p->queue, 0);
    if (!mp_refqueue_should_deint(p->queue)) {
        mp_d3d12_deint_reset(p->gpu);
        mp_refqueue_write_out_pin(p->queue, mp_image_new_ref(cur));
        return;
    }

    if (!p->gpu) {
        struct mp_hwdec_ctx *hw = mp_filter_load_hwdec_device(f,
            pixfmt2imgfmt(AV_PIX_FMT_D3D12), AV_HWDEVICE_TYPE_D3D12VA);
        AVHWFramesContext *frames = cur->hwctx ? (void *)cur->hwctx->data : NULL;
        if (!hw || !frames || !hw->av_device_ref ||
            frames->device_ref->data != hw->av_device_ref->data)
        {
            MP_ERR(f, "D3D12 deinterlacing requires the renderer's native decode device.\n");
            goto error;
        }
        p->gpu = mp_d3d12_deint_create(f->log, cur->hwctx, hw->d3d12_queue,
                                      cur, p->opts->method == 1);
        if (!p->gpu)
            goto error;
        int past, future;
        mp_d3d12_deint_refs(p->gpu, &past, &future);
        mp_refqueue_set_refs(p->queue, past, future);
        // A native processor may need more lookahead than shader BWDIF.
        if (!mp_refqueue_can_output(p->queue))
            return;
        cur = mp_refqueue_get(p->queue, 0);
    }

    struct mp_d3d12_deint_source src = {
        .cur = cur,
        .top_first = mp_refqueue_top_field_first(p->queue),
        .second_field = mp_refqueue_is_second_field(p->queue),
    };
    for (int i = 0; i < MP_D3D12_DEINT_MAX_REFS; i++) {
        src.past[i] = mp_refqueue_get(p->queue, -1 - i);
        src.future[i] = mp_refqueue_get(p->queue, 1 + i);
    }
    struct mp_image *out = mp_d3d12_deint_render(p->gpu, &src);
    if (!out)
        goto error;
    mp_refqueue_write_out_pin(p->queue, out);
    return;
error:
    MP_ERR(f, "D3D12 GPU deinterlacing failed; no CPU download fallback is allowed.\n");
    mp_filter_internal_mark_failed(f);
}

static void reset(struct mp_filter *f)
{
    struct priv *p = f->priv;
    mp_refqueue_flush(p->queue);
    mp_d3d12_deint_reset(p->gpu);
}

static void destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;
    mp_d3d12_deint_destroy(&p->gpu);
    talloc_free(p->queue);
}

static const struct mp_filter_info info = {
    .name = "d3d12vpp",
    .priv_size = sizeof(struct priv),
    .process = process,
    .reset = reset,
    .destroy = destroy,
};

static struct mp_filter *create(struct mp_filter *parent, void *options)
{
    struct mp_filter *f = mp_filter_create(parent, &info);
    if (!f) {
        talloc_free(options);
        return NULL;
    }
    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    struct priv *p = f->priv;
    p->opts = talloc_steal(f, options);
    p->queue = mp_refqueue_alloc(f);
    mp_refqueue_add_in_format(p->queue, pixfmt2imgfmt(AV_PIX_FMT_D3D12), 0);
    mp_refqueue_set_refs(p->queue, 1, 1);
    mp_refqueue_set_parity(p->queue, p->opts->parity);
    mp_refqueue_set_mode(p->queue, MP_MODE_DEINT | MP_MODE_OUTPUT_FIELDS |
        (p->opts->interlaced_only ? MP_MODE_INTERLACED_ONLY : 0));
    return f;
}

#define OPT_BASE_STRUCT struct opts
static const struct m_option options[] = {
    {"interlaced-only", OPT_BOOL(interlaced_only)},
    {"parity", OPT_CHOICE(parity, {"auto", MP_FIELD_PARITY_AUTO},
        {"tff", MP_FIELD_PARITY_TFF}, {"bff", MP_FIELD_PARITY_BFF})},
    {"method", OPT_CHOICE(method, {"auto", 0}, {"bwdif", 1})},
    {0}
};

const struct mp_user_filter_entry vf_d3d12vpp = {
    .desc = {
        .name = "d3d12vpp",
        .description = "D3D12 CUSTOM / GPU BWDIF field-rate deinterlacing",
        .priv_size = sizeof(struct opts),
        .priv_defaults = &(const struct opts) {
            .interlaced_only = true, .parity = MP_FIELD_PARITY_AUTO,
        },
        .options = options,
    },
    .create = create,
};
