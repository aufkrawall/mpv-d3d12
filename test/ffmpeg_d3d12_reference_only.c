/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 aufkrawall
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Exercise the actual reference-only slot allocator of the maintained FFmpeg
// D3D12VA decoder with an AV1-like reference pattern and a recycling output
// pool, as on drivers that require REFERENCE_ONLY allocations. The fake device
// only records allocations; no device is created and no GPU work is submitted.
#undef COBJMACROS // FFmpeg's private headers define this without a value.
#include "../subprojects/ffmpeg/libavcodec/d3d12va_decode.c"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: frame %d: %s\n", __FILE__, __LINE__, frame_no, #cond); \
        exit(1); \
    } \
} while (0)

#define REF_SLOTS 8                 // AV1 ref_frame_map
#define MAX_NUM_REF (REF_SLOTS + 1) // as set by d3d12va_av1_decode_init()
#define OUTPUTS 32
#define DISPLAY_DELAY 3             // frames the presenter keeps after decode
#define FRAMES 600
#define KEYFRAME_INTERVAL 240

struct fake_resource {
    ID3D12Resource iface;
    int content; // decoded frame number held by the texture, -1 for none
    int released;
};

struct output {
    struct fake_resource tex;
    AVD3D12VAFrame surface;
    AVFrame frame;
    int map_refs;
    int displaying;
    int pooled;
};

static int frame_no = -1;
static int warnings;
static struct fake_resource ref_only[2 * MAX_NUM_REF];
static int ref_only_count;
static ID3D12ResourceVtbl resource_vtbl;
static ID3D12DeviceVtbl device_vtbl;

// Only the hwaccel frame-parameter path uses this; the test never reaches it.
int ff_decode_get_hw_frames_ctx(AVCodecContext *avctx, enum AVHWDeviceType dev_type)
{
    (void)avctx;
    (void)dev_type;
    return AVERROR(ENOSYS);
}

static void log_callback(void *ctx, int level, const char *fmt, va_list args)
{
    (void)ctx;
    if (level <= AV_LOG_WARNING) {
        warnings++;
        vfprintf(stderr, fmt, args);
    }
}

static D3D12_RESOURCE_DESC *STDMETHODCALLTYPE resource_get_desc(ID3D12Resource *This,
                                                                D3D12_RESOURCE_DESC *desc)
{
    (void)This;
    *desc = (D3D12_RESOURCE_DESC){
        .Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width            = 64,
        .Height           = 64,
        .DepthOrArraySize = 1,
        .MipLevels        = 1,
        .Format           = DXGI_FORMAT_P010,
        .SampleDesc       = { .Count = 1 },
    };
    return desc;
}

static ULONG STDMETHODCALLTYPE resource_release(ID3D12Resource *This)
{
    ((struct fake_resource *)This)->released = 1;
    return 0;
}

static HRESULT STDMETHODCALLTYPE device_create_committed_resource(
    ID3D12Device *This, const D3D12_HEAP_PROPERTIES *props, D3D12_HEAP_FLAGS flags,
    const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state,
    const D3D12_CLEAR_VALUE *clear, REFIID riid, void **out)
{
    (void)This;
    (void)props;
    (void)flags;
    (void)state;
    (void)clear;
    (void)riid;
    CHECK(desc->Flags & D3D12_RESOURCE_FLAG_VIDEO_DECODE_REFERENCE_ONLY);
    CHECK(ref_only_count < (int)FF_ARRAY_ELEMS(ref_only));
    struct fake_resource *r = &ref_only[ref_only_count++];
    r->iface.lpVtbl = &resource_vtbl;
    r->content = -1;
    *out = &r->iface;
    return S_OK;
}

static int pool_get(struct output *outputs, int *stack, int *depth)
{
    CHECK(*depth > 0);
    int idx = stack[--*depth];
    outputs[idx].pooled = 0;
    return idx;
}

static void pool_put_if_free(struct output *outputs, int idx, int *stack, int *depth)
{
    struct output *o = &outputs[idx];
    if (!o->pooled && !o->map_refs && !o->displaying) {
        o->pooled = 1;
        stack[(*depth)++] = idx; // AVBufferPool hands out the latest release first
    }
}

int main(void)
{
    static struct output outputs[OUTPUTS];
    static ID3D12Resource *ref_resources[MAX_NUM_REF];
    static ID3D12Resource *ref_only_resources[MAX_NUM_REF];
    AVCodecContext avctx = { 0 };
    AVCodecInternal internal = { 0 };
    D3D12VADecodeContext decode = { 0 };
    AVD3D12VADeviceContext device_ctx = { 0 };
    ID3D12Device device = { .lpVtbl = &device_vtbl };
    int map[REF_SLOTS], display[DISPLAY_DELAY], stack[OUTPUTS], depth = 0;

    av_log_set_callback(log_callback);
    resource_vtbl.GetDesc = resource_get_desc;
    resource_vtbl.Release = resource_release;
    device_vtbl.CreateCommittedResource = device_create_committed_resource;

    avctx.internal = &internal;
    internal.hwaccel_priv_data = &decode;
    device_ctx.device = &device;
    decode.device_ctx = &device_ctx;
    decode.max_num_ref = MAX_NUM_REF;
    decode.ref_resources = ref_resources;
    decode.ref_only_resources = ref_only_resources;
    // Same allocation as ff_d3d12va_decode_init() for this configuration.
    decode.reference_only_map = av_calloc(MAX_NUM_REF + 1, sizeof(ReferenceFrame));
    CHECK(decode.reference_only_map);

    for (int i = OUTPUTS - 1; i >= 0; i--) {
        struct output *o = &outputs[i];
        o->tex.iface.lpVtbl = &resource_vtbl;
        o->tex.content = -1;
        o->surface.texture = &o->tex.iface;
        o->frame.format = AV_PIX_FMT_D3D12;
        o->frame.data[0] = (uint8_t *)&o->surface;
        o->pooled = 1;
        stack[depth++] = i;
    }
    for (int i = 0; i < REF_SLOTS; i++)
        map[i] = -1;
    for (int i = 0; i < DISPLAY_DELAY; i++)
        display[i] = -1;

    for (frame_no = 0; frame_no < FRAMES; frame_no++) {
        int keyframe = frame_no % KEYFRAME_INTERVAL == 0;
        unsigned ref_slot[REF_SLOTS];

        // DXVA fills RefFrameMapTextureIndex from every ref_frame_map entry,
        // then the current picture takes the first slot not referenced.
        decode.used_mask = 0;
        for (int r = 0; r < REF_SLOTS; r++) {
            if (map[r] >= 0)
                ref_slot[r] = ff_d3d12va_get_surface_index(&avctx, &decode,
                                                           &outputs[map[r]].frame, 0);
        }
        int cur = pool_get(outputs, stack, &depth);
        unsigned cur_slot = ff_d3d12va_get_surface_index(&avctx, &decode,
                                                         &outputs[cur].frame, 1);

        // The reference-only part of ff_d3d12va_common_end_frame().
        ID3D12Resource *target = get_reference_only_resource(&avctx, &outputs[cur].tex.iface);
        CHECK(target);
        prepare_reference_only_resources(&avctx);
        CHECK(decode.ref_only_resources[cur_slot] == target);
        for (int r = 0; r < REF_SLOTS; r++) {
            if (map[r] < 0)
                continue;
            // The copy the decoder reads must hold the picture the slot refers to.
            struct fake_resource *copy =
                (struct fake_resource *)decode.ref_only_resources[ref_slot[r]];
            CHECK(copy);
            CHECK(&copy->iface != target);
            CHECK(copy->content == outputs[map[r]].tex.content);
        }
        ((struct fake_resource *)target)->content = frame_no;
        outputs[cur].tex.content = frame_no;

        // Low-delay AV1 refresh: one rotating slot per frame, all on keyframes.
        unsigned refresh = keyframe ? 0xffu : 1u << (frame_no % REF_SLOTS);
        for (int r = 0; r < REF_SLOTS; r++) {
            if (!(refresh & (1u << r)))
                continue;
            int old = map[r];
            map[r] = cur;
            outputs[cur].map_refs++;
            if (old >= 0) {
                outputs[old].map_refs--;
                pool_put_if_free(outputs, old, stack, &depth);
            }
        }
        int shown = display[frame_no % DISPLAY_DELAY];
        display[frame_no % DISPLAY_DELAY] = cur;
        outputs[cur].displaying = 1;
        if (shown >= 0) {
            outputs[shown].displaying = 0;
            pool_put_if_free(outputs, shown, stack, &depth);
        }
    }

    free_reference_only_resources(&avctx);
    CHECK(ref_only_count <= MAX_NUM_REF + 1);
    for (int i = 0; i < ref_only_count; i++)
        CHECK(ref_only[i].released);
    CHECK(!warnings);
    printf("ok: %d frames, %d reference-only allocations\n", FRAMES, ref_only_count);
    return 0;
}
