/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#include <math.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d12va.h>
#include <libavutil/mem.h>
#include <libplacebo/d3d12.h>

#include "common/common.h"
#include "test_utils.h"
#include "video/filter/d3d12_deinterlace.h"
#include "video/fmt-conversion.h"
#include "video/mp_image.h"

static int width = 64, height = 32;
static CRITICAL_SECTION device_lock;

static void lock_device(void *ctx) { EnterCriticalSection(ctx); }
static void unlock_device(void *ctx) { LeaveCriticalSection(ctx); }

static void check_debug_messages(pl_d3d12 gpu)
{
    ID3D12InfoQueue *queue = NULL;
    if (FAILED(ID3D12Device_QueryInterface(gpu->device, &IID_ID3D12InfoQueue, (void **)&queue)))
        return;
    UINT64 count = ID3D12InfoQueue_GetNumStoredMessagesAllowedByRetrievalFilter(queue);
    int errors = 0;
    for (UINT64 i = 0; i < count; i++) {
        SIZE_T size = 0;
        ID3D12InfoQueue_GetMessage(queue, i, NULL, &size);
        D3D12_MESSAGE *message = av_malloc(size);
        assert_true(message != NULL);
        if (SUCCEEDED(ID3D12InfoQueue_GetMessage(queue, i, message, &size)) &&
            message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING)
        {
            printf("D3D12 severity=%d: %s\n", message->Severity, message->pDescription);
            errors += message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR;
        }
        av_free(message);
    }
    ID3D12InfoQueue_ClearStoredMessages(queue);
    ID3D12InfoQueue_Release(queue);
    fflush(stdout);
    assert_int_equal(errors, 0);
}

static unsigned sample(int depth, int plane, int x, int y, int c)
{
    unsigned base = 72 + (x * 3 + y * y * 11 + c * 7 + plane * 13) % 96;
    int shift = depth - 8;
    return (base << shift) + ((x + y + c) & ((1 << shift) - 1));
}

static pl_tex wrap(pl_d3d12 gpu, AVD3D12VAFrame *frame, int depth, int plane)
{
    DXGI_FORMAT fmt = depth == 8
        ? (plane ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8_UNORM)
        : (plane ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R16_UNORM);
    pl_tex tex = pl_d3d12_wrap(gpu->gpu, pl_d3d12_wrap_params(
        .resource = frame->texture, .format = fmt,
        .width = width >> plane, .height = height >> plane, .plane_slice = plane));
    assert_true(tex != NULL);
    pl_d3d12_release_ex(gpu->gpu, pl_d3d12_release_params(
        .tex = tex, .state = D3D12_RESOURCE_STATE_COMMON,
        .wait = {.fence = frame->sync_ctx.fence, .value = frame->sync_ctx.fence_value}));
    return tex;
}

static void hold(pl_d3d12 gpu, AVD3D12VAFrame *frame, pl_tex *tex)
{
    uint64_t value = frame->sync_ctx.fence_value + 1;
    assert_true(pl_d3d12_hold_ex(gpu->gpu, pl_d3d12_hold_params(
        .tex = *tex, .state = D3D12_RESOURCE_STATE_COMMON,
        .signal = {.fence = frame->sync_ctx.fence, .value = value})));
    frame->sync_ctx.fence_value = value;
    pl_tex_destroy(gpu->gpu, tex);
}

// Transfers only belong to this offscreen readback test, not the GPU filter.
static void transfer(pl_d3d12 gpu, pl_tex external, void *data, bool upload)
{
    pl_tex staging = pl_tex_create(gpu->gpu, pl_tex_params(
        .w = external->params.w, .h = external->params.h,
        .format = external->params.format, .blit_src = true, .blit_dst = true,
        .host_writable = upload, .host_readable = !upload));
    assert_true(staging != NULL);
    if (upload)
        assert_true(pl_tex_upload(gpu->gpu, pl_tex_transfer_params(.tex = staging, .ptr = data)));
    pl_tex_blit(gpu->gpu, pl_tex_blit_params(
        .src = upload ? staging : external, .dst = upload ? external : staging));
    if (!upload)
        assert_true(pl_tex_download(gpu->gpu, pl_tex_transfer_params(.tex = staging, .ptr = data)));
    pl_tex_destroy(gpu->gpu, &staging);
}

static void free_frame(void *ctx, uint8_t *data)
{
    AVD3D12VAFrame *frame = (void *)data;
    ID3D12Resource_Release(frame->texture);
    ID3D12Fence_Release(frame->sync_ctx.fence);
    av_free(frame);
}

static struct mp_image *make_image(pl_d3d12 gpu, AVBufferRef *hwframes, int depth)
{
    AVD3D12VAFrame *frame = av_mallocz(sizeof(*frame));
    assert_true(frame != NULL);
    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = width, .Height = height, .DepthOrArraySize = 1, .MipLevels = 1,
        .Format = depth == 8 ? DXGI_FORMAT_NV12 : depth == 10 ? DXGI_FORMAT_P010 : DXGI_FORMAT_P016,
        .SampleDesc.Count = 1,
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                 D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
    };
    D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    assert_true(SUCCEEDED(ID3D12Device_CreateCommittedResource(gpu->device, &heap,
        D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, NULL,
        &IID_ID3D12Resource, (void **)&frame->texture)));
    assert_true(SUCCEEDED(ID3D12Device_CreateFence(gpu->device, 0, D3D12_FENCE_FLAG_NONE,
        &IID_ID3D12Fence, (void **)&frame->sync_ctx.fence)));
    AVFrame *av = av_frame_alloc();
    av->format = AV_PIX_FMT_D3D12;
    av->width = width;
    av->height = height;
    av->hw_frames_ctx = av_buffer_ref(hwframes);
    av->buf[0] = av_buffer_create((uint8_t *)frame, sizeof(*frame), free_frame, NULL, 0);
    assert_true(av->buf[0] != NULL);
    av->data[0] = av->buf[0]->data;
    struct mp_image *image = mp_image_from_av_frame(av);
    av_frame_free(&av);
    assert_true(image != NULL);
    image->fields = MP_IMGFIELD_INTERLACED | MP_IMGFIELD_TOP_FIRST;
    image->nominal_fps = 25;
    image->pkt_duration = 0.04;
    image->params.repr.sys = PL_COLOR_SYSTEM_BT_709;
    image->params.repr.levels = PL_COLOR_LEVELS_LIMITED;
    image->params.color.primaries = PL_COLOR_PRIM_BT_709;
    image->params.color.transfer = PL_COLOR_TRC_BT_1886;
    image->params.chroma_location = PL_CHROMA_LEFT;
    for (int plane = 0; plane < 2; plane++) {
        int w = width >> plane, h = height >> plane, comps = plane ? 2 : 1;
        size_t count = w * h * comps;
        uint8_t *bytes = av_malloc(count * (depth == 8 ? 1 : 2));
        assert_true(bytes != NULL);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                for (int c = 0; c < comps; c++) {
                    int i = (y * w + x) * comps + c;
                    unsigned value = sample(depth, plane, x, y, c);
                    if (depth == 8)
                        bytes[i] = value;
                    else
                        ((uint16_t *)bytes)[i] = value << (16 - depth);
                }
            }
        }
        pl_tex tex = wrap(gpu, frame, depth, plane);
        transfer(gpu, tex, bytes, true);
        hold(gpu, frame, &tex);
        av_free(bytes);
    }
    return image;
}

static void check_output(pl_d3d12 gpu, struct mp_image *image, int depth,
                         bool top, bool weave, bool native)
{
    assert_int_equal(image->imgfmt, pixfmt2imgfmt(AV_PIX_FMT_D3D12));
    assert_int_equal(image->fields, 0);
    AVD3D12VAFrame *frame = (void *)image->planes[0];
    for (int plane = 0; plane < 2; plane++) {
        int w = width >> plane, h = height >> plane, comps = plane ? 2 : 1;
        uint8_t *bytes = av_malloc(w * h * comps * (depth == 8 ? 1 : 2));
        pl_tex tex = wrap(gpu, frame, depth, plane);
        transfer(gpu, tex, bytes, false);
        hold(gpu, frame, &tex);
        for (int y = 0; y < h; y++) {
            bool primary = (y % 2 == 0) == top;
            if (!primary && (native || y < 4 || y >= h - 4))
                continue;
            for (int x = 0; x < w; x++) {
                for (int c = 0; c < comps; c++) {
                    int i = (y * w + x) * comps + c;
                    unsigned stored = depth == 8 ? bytes[i] : ((uint16_t *)bytes)[i];
                    int step = depth == 8 ? 1 : 1 << (16 - depth);
                    if (!native)
                        assert_int_equal(stored % step, 0);
                    double expected = sample(depth, plane, x, y, c);
                    if (!primary && !weave) {
                        expected = (5077.0 * (sample(depth, plane, x, y - 1, c) +
                                             sample(depth, plane, x, y + 1, c)) -
                                     981.0 * (sample(depth, plane, x, y - 3, c) +
                                             sample(depth, plane, x, y + 3, c))) / 8192;
                    }
                    expected = MPMIN((1 << depth) - 1, MPMAX(0, round(expected)));
                    if (fabs((double)stored / step - expected) > (native ? 2 : 1)) {
                        printf("depth=%d plane=%d x=%d y=%d c=%d top=%d native=%d\n",
                               depth, plane, x, y, c, top, native);
                        fflush(stdout);
                        check_debug_messages(gpu);
                    }
                    assert_float_equal((double)stored / step, expected, native ? 2 : 1);
                }
            }
        }
        av_free(bytes);
    }
}

static struct mp_d3d12_deint_source make_source(struct mp_image **images,
    bool temporal, bool first, bool second)
{
    int center = MP_D3D12_DEINT_MAX_REFS;
    struct mp_d3d12_deint_source source = {
        .cur = images[center], .top_first = first, .second_field = second,
    };
    if (temporal) {
        for (int i = 0; i < center; i++) {
            source.past[i] = images[center - i - 1];
            source.future[i] = images[center + i + 1];
        }
    }
    return source;
}

static void test_format(pl_d3d12 renderer, AVBufferRef *device, int depth,
                        bool hardware, bool force_bwdif)
{
    AVBufferRef *hwframes = av_hwframe_ctx_alloc(device);
    assert_true(hwframes != NULL);
    AVHWFramesContext *frames = (void *)hwframes->data;
    frames->format = AV_PIX_FMT_D3D12;
    frames->sw_format = depth == 8 ? AV_PIX_FMT_NV12 : depth == 10 ? AV_PIX_FMT_P010 : AV_PIX_FMT_P012;
    frames->width = width;
    frames->height = height;
    enum {CENTER = MP_D3D12_DEINT_MAX_REFS, COUNT = 2 * CENTER + 1};
    struct mp_image *images[COUNT] = {0};
    images[CENTER] = make_image(renderer, hwframes, depth);
    struct mp_d3d12_deint *filter = mp_d3d12_deint_create(mp_null_log,
        hwframes, renderer->queue, images[CENTER], force_bwdif);
    assert_true(filter != NULL);
    int past, future;
    mp_d3d12_deint_refs(filter, &past, &future);
    assert_true(past >= 1 && past <= CENTER && future >= 1 && future <= CENTER);
    for (int i = CENTER - past; i <= CENTER + future; i++) {
        if (i != CENTER)
            images[i] = make_image(renderer, hwframes, depth);
    }
    int iterations = hardware ? 8 : 24;
    for (int i = 0; i < iterations; i++) {
        bool first = !(i & 2), second = i & 1;
        bool temporal = i >= 4;
        struct mp_d3d12_deint_source source = make_source(images, temporal, first, second);
        uint64_t before = mp_d3d12_deint_get_stats(filter).native_fields;
        struct mp_image *out = mp_d3d12_deint_render(filter, &source);
        assert_true(out != NULL);
        assert_true(out->hwctx->data == images[CENTER]->hwctx->data);
        bool native = mp_d3d12_deint_get_stats(filter).native_fields > before;
        check_output(renderer, out, depth, first != second, temporal, native);
        talloc_free(out);
    }
    // Submit a batch without readback in between. Allocators, descriptors,
    // input fences, and output surfaces must survive real work in flight.
    enum {BATCH = 20};
    struct mp_image *batch[BATCH];
    bool native_batch[BATCH];
    for (int i = 0; i < BATCH; i++) {
        struct mp_d3d12_deint_source source = make_source(images, true, true, i & 1);
        uint64_t before = mp_d3d12_deint_get_stats(filter).native_fields;
        batch[i] = mp_d3d12_deint_render(filter, &source);
        assert_true(batch[i] != NULL);
        native_batch[i] = mp_d3d12_deint_get_stats(filter).native_fields > before;
    }
    for (int i = 0; i < BATCH; i++) {
        check_output(renderer, batch[i], depth, !(i & 1), true, native_batch[i]);
        talloc_free(batch[i]);
    }
    mp_d3d12_deint_reset(filter);
    for (int i = 0; i < 4; i++) {
        bool first = !(i & 2), second = i & 1;
        struct mp_d3d12_deint_source source = make_source(images, true, first, second);
        uint64_t before = mp_d3d12_deint_get_stats(filter).native_fields;
        struct mp_image *out = mp_d3d12_deint_render(filter, &source);
        assert_true(out != NULL);
        bool native = mp_d3d12_deint_get_stats(filter).native_fields > before;
        check_output(renderer, out, depth, first != second, true, native);
        talloc_free(out);
    }
    // A repeated decoded surface can occupy several temporal positions.
    for (int i = 0; i < 2; i++) {
        struct mp_d3d12_deint_source source = make_source(images, true, true, i);
        for (int j = 0; j < CENTER; j++)
            source.past[j] = source.future[j] = images[CENTER];
        uint64_t before = mp_d3d12_deint_get_stats(filter).native_fields;
        struct mp_image *out = mp_d3d12_deint_render(filter, &source);
        assert_true(out != NULL);
        bool native = mp_d3d12_deint_get_stats(filter).native_fields > before;
        check_output(renderer, out, depth, !i, true, native);
        talloc_free(out);
    }
    struct mp_d3d12_deint_stats stats = mp_d3d12_deint_get_stats(filter);
    assert_int_equal(stats.native_fields + stats.bwdif_fields, iterations + BATCH + 6);
    if (!hardware || force_bwdif)
        assert_int_equal(stats.native_fields, 0);
    printf("%d-bit %s: native=%llu BWDIF=%llu fields\n", depth,
           force_bwdif ? "forced BWDIF" : "auto",
           (unsigned long long)stats.native_fields, (unsigned long long)stats.bwdif_fields);
    mp_d3d12_deint_destroy(&filter);
    for (int i = 0; i < COUNT; i++)
        talloc_free(images[i]);
    pl_gpu_finish(renderer->gpu);
    check_debug_messages(renderer);
    av_buffer_unref(&hwframes);
}

int main(int argc, char **argv)
{
    bool hardware = argc > 1 && !strcmp(argv[1], "--hardware");
    if (hardware) {
        width = 1920;
        height = 1080;
    }
    InitializeCriticalSection(&device_lock);
    pl_d3d12 renderer = pl_d3d12_create(NULL, pl_d3d12_params(
        .force_software = !hardware, .allow_software = !hardware, .debug = true));
    assert_true(renderer != NULL);
    AVBufferRef *device = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D12VA);
    assert_true(device != NULL);
    AVHWDeviceContext *ctx = (void *)device->data;
    AVD3D12VADeviceContext *hw = ctx->hwctx;
    hw->device = renderer->device;
    ID3D12Device_AddRef(hw->device);
    hw->lock = lock_device;
    hw->unlock = unlock_device;
    hw->lock_ctx = &device_lock;
    // WARP has no decoder/video device; raw GPU surfaces still exercise the
    // complete BWDIF producer/renderer interop without a playback process.
    if (hardware)
        assert_true(av_hwdevice_ctx_init(device) >= 0);
    for (int depth = 8; depth <= (hardware ? 10 : 12); depth += 2) {
        test_format(renderer, device, depth, hardware, false);
        if (hardware)
            test_format(renderer, device, depth, hardware, true);
    }
    av_buffer_unref(&device);
    pl_d3d12_destroy(&renderer);
    DeleteCriticalSection(&device_lock);
    return 0;
}
