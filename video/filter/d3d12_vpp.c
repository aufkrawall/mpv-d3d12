/*
 * This file is part of mpv.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include <math.h>
#include <libavutil/rational.h>

#include "common/common.h"
#include "d3d12_deinterlace_internal.h"

#define NUM_SLOTS 8
#define MAX_FRAMES (2 * MP_D3D12_DEINT_MAX_REFS + 2)

struct processor {
    ID3D12VideoProcessor *processor;
    UINT past, future;
};

struct command_slot {
    ID3D12CommandAllocator *allocator;
    ID3D12VideoProcessCommandList1 *list;
    uint64_t completion;
    IUnknown *keep[MAX_FRAMES * 2];
    int num_keep;
};

struct mp_d3d12_vpp {
    struct mp_log *log;
    ID3D12CommandQueue *queue;
    ID3D12Fence *fence;
    ID3D12Fence *retire_fence;
    uint64_t retire_value;
    HANDLE event;
    uint64_t submitted;
    struct command_slot slots[NUM_SLOTS];
    struct processor processors[2]; // top-first, bottom-first
    DXGI_COLOR_SPACE_TYPE color;
    int width, height;
    bool logged;
    bool discontinuity;
    bool last_top_first;
    uint32_t last_field_index;
};

// Native processing must describe the actual encoding. Unsupported DXGI color
// tuples go through BWDIF instead of substituting a different range or matrix.
static DXGI_COLOR_SPACE_TYPE native_color(const struct mp_image_params *p)
{
    bool full = p->repr.levels == PL_COLOR_LEVELS_FULL;
    bool left = p->chroma_location == PL_CHROMA_LEFT;
    bool top = p->chroma_location == PL_CHROMA_TOP_LEFT;
    if (!left && !top)
        return DXGI_COLOR_SPACE_CUSTOM;
    if (p->repr.sys == PL_COLOR_SYSTEM_BT_2020_NC) {
        if (p->color.transfer == PL_COLOR_TRC_PQ) {
            if (full)
                return DXGI_COLOR_SPACE_CUSTOM;
            return top ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020
                       : DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
        }
        if (p->color.transfer == PL_COLOR_TRC_HLG) {
            if (!top)
                return DXGI_COLOR_SPACE_CUSTOM;
            return full ? DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020
                        : DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020;
        }
        if (top)
            return full ? DXGI_COLOR_SPACE_CUSTOM
                        : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_TOPLEFT_P2020;
        return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020
                    : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020;
    }
    if (!left || p->color.transfer == PL_COLOR_TRC_PQ ||
        p->color.transfer == PL_COLOR_TRC_HLG)
        return DXGI_COLOR_SPACE_CUSTOM;
    if (p->repr.sys == PL_COLOR_SYSTEM_BT_601)
        return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601
                    : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
    if (p->repr.sys == PL_COLOR_SYSTEM_BT_709)
        return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709
                    : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    return DXGI_COLOR_SPACE_CUSTOM;
}

static bool configure_processor(struct mp_d3d12_deint *p,
    struct mp_d3d12_vpp *v, ID3D12VideoDevice *device, bool bottom_first)
{
    AVRational fps = av_d2q(p->fps, 1000000);
    DXGI_RATIONAL input_rate = {fps.num, fps.den};
    DXGI_RATIONAL output_rate = {fps.num * 2, fps.den};
    D3D12_VIDEO_FIELD_TYPE field = bottom_first
        ? D3D12_VIDEO_FIELD_TYPE_INTERLACED_BOTTOM_FIELD_FIRST
        : D3D12_VIDEO_FIELD_TYPE_INTERLACED_TOP_FIELD_FIRST;
    D3D12_FEATURE_DATA_VIDEO_PROCESS_SUPPORT caps = {
        .InputSample = {.Width = v->width, .Height = v->height,
            .Format = {p->resource_format, v->color}},
        .InputFieldType = field,
        .InputFrameRate = input_rate,
        .OutputFormat = {p->resource_format, v->color},
        .OutputFrameRate = output_rate,
    };
    HRESULT hr = ID3D12VideoDevice_CheckFeatureSupport(device,
        D3D12_FEATURE_VIDEO_PROCESS_SUPPORT, &caps, sizeof(caps));
    if (FAILED(hr) || !(caps.SupportFlags & D3D12_VIDEO_PROCESS_SUPPORT_FLAG_SUPPORTED) ||
        !(caps.DeinterlaceSupport & D3D12_VIDEO_PROCESS_DEINTERLACE_FLAG_CUSTOM))
        return false;

    D3D12_FEATURE_DATA_VIDEO_PROCESS_REFERENCE_INFO refs = {
        .DeinterlaceMode = D3D12_VIDEO_PROCESS_DEINTERLACE_FLAG_CUSTOM,
        .InputFrameRate = input_rate, .OutputFrameRate = output_rate,
    };
    hr = ID3D12VideoDevice_CheckFeatureSupport(device,
        D3D12_FEATURE_VIDEO_PROCESS_REFERENCE_INFO, &refs, sizeof(refs));
    if (FAILED(hr)) {
        MP_VERBOSE(p, "D3D12 CUSTOM reference query failed (0x%08lx); using GPU BWDIF.\n",
                   (unsigned long)hr);
        return false;
    }
    if (!refs.PastFrames && !refs.FutureFrames) {
        // CUSTOM alone does not establish a temporal algorithm. Prefer BWDIF
        // over a spatial-only native path, including drivers which advertise
        // CUSTOM but repeat the first field for both output indices.
        MP_VERBOSE(p, "D3D12 CUSTOM %s has no temporal references; using GPU BWDIF.\n",
                   bottom_first ? "bff" : "tff");
        return false;
    }
    if (refs.PastFrames > MP_D3D12_DEINT_MAX_REFS ||
        refs.FutureFrames > MP_D3D12_DEINT_MAX_REFS)
    {
        MP_VERBOSE(p, "D3D12 CUSTOM needs %u/%u references (limit %d); using GPU BWDIF.\n",
                   refs.PastFrames, refs.FutureFrames, MP_D3D12_DEINT_MAX_REFS);
        return false;
    }
    D3D12_VIDEO_PROCESS_OUTPUT_STREAM_DESC output = {
        .Format = p->resource_format, .ColorSpace = v->color,
        .AlphaFillMode = D3D12_VIDEO_PROCESS_ALPHA_FILL_MODE_OPAQUE,
        .BackgroundColor = {0, 0, 0, 1}, .FrameRate = output_rate,
    };
    D3D12_VIDEO_PROCESS_INPUT_STREAM_DESC input = {
        .Format = p->resource_format, .ColorSpace = v->color,
        .SourceAspectRatio = {v->width, v->height},
        .DestinationAspectRatio = {v->width, v->height},
        .FrameRate = input_rate, .FieldType = field,
        .DeinterlaceMode = D3D12_VIDEO_PROCESS_DEINTERLACE_FLAG_CUSTOM,
        .SourceSizeRange = {v->width, v->height, v->width, v->height},
        .DestinationSizeRange = {v->width, v->height, v->width, v->height},
        .NumPastFrames = refs.PastFrames, .NumFutureFrames = refs.FutureFrames,
    };
    struct processor *proc = &v->processors[bottom_first];
    hr = ID3D12VideoDevice_CreateVideoProcessor(device, 0, &output, 1, &input,
        &IID_ID3D12VideoProcessor, (void **)&proc->processor);
    if (FAILED(hr)) {
        MP_VERBOSE(p, "D3D12 CUSTOM processor creation failed (0x%08lx); using GPU BWDIF.\n",
                   (unsigned long)hr);
        return false;
    }
    proc->past = refs.PastFrames;
    proc->future = refs.FutureFrames;
    p->past = MPMAX(p->past, proc->past);
    p->future = MPMAX(p->future, proc->future);
    MP_VERBOSE(p, "D3D12 CUSTOM %s: %.6f -> %.6f fps, references past=%u future=%u.\n",
               bottom_first ? "bff" : "tff", p->fps, p->fps * 2,
               proc->past, proc->future);
    return true;
}

static bool create_slot(struct mp_d3d12_deint *p, struct command_slot *slot)
{
    HRESULT hr = ID3D12Device_CreateCommandAllocator(p->device->device,
        D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS, &IID_ID3D12CommandAllocator,
        (void **)&slot->allocator);
    if (SUCCEEDED(hr)) {
        hr = ID3D12Device_CreateCommandList(p->device->device, 0,
            D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS, slot->allocator, NULL,
            &IID_ID3D12VideoProcessCommandList1, (void **)&slot->list);
    }
    if (SUCCEEDED(hr))
        hr = ID3D12VideoProcessCommandList1_Close(slot->list);
    if (FAILED(hr)) {
        MP_VERBOSE(p, "D3D12 CUSTOM command-list creation failed: 0x%08lx.\n",
                   (unsigned long)hr);
    }
    return SUCCEEDED(hr);
}

struct mp_d3d12_vpp *mp_d3d12_vpp_create(struct mp_d3d12_deint *p,
    const struct mp_image *format)
{
    if (!p->fps || p->d3d12->software)
        return NULL;
    struct mp_d3d12_vpp *v = talloc_zero(NULL, struct mp_d3d12_vpp);
    v->log = p->log;
    v->discontinuity = true;
    v->color = native_color(&format->params);
    v->width = format->w;
    v->height = format->h;
    if (v->color == DXGI_COLOR_SPACE_CUSTOM)
        goto error;
    ID3D12VideoDevice *device = p->device->video_device;
    bool top = configure_processor(p, v, device, false);
    bool bottom = configure_processor(p, v, device, true);
    if (!top && !bottom)
        goto error;
    D3D12_COMMAND_QUEUE_DESC desc = {.Type = D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS};
    HRESULT hr = ID3D12Device_CreateCommandQueue(p->device->device, &desc,
        &IID_ID3D12CommandQueue, (void **)&v->queue);
    if (SUCCEEDED(hr)) {
        hr = ID3D12Device_CreateFence(p->device->device, 0, D3D12_FENCE_FLAG_NONE,
            &IID_ID3D12Fence, (void **)&v->fence);
    }
    v->event = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (FAILED(hr) || !v->event || !create_slot(p, &v->slots[0]))
        goto error;
    return v;
error:
    mp_d3d12_vpp_destroy(&v);
    return NULL;
}

static void clear_slot(struct command_slot *slot)
{
    for (int i = 0; i < slot->num_keep; i++)
        IUnknown_Release(slot->keep[i]);
    slot->num_keep = 0;
    slot->completion = 0;
}

void mp_d3d12_vpp_reset(struct mp_d3d12_vpp *v)
{
    if (v)
        v->discontinuity = true;
}

static bool wait_fence(struct mp_d3d12_vpp *v, ID3D12Fence *fence, uint64_t value)
{
    uint64_t completed = ID3D12Fence_GetCompletedValue(fence);
    if (completed == UINT64_MAX)
        return false; // device removal must not turn into an infinite wait
    if (completed >= value)
        return true;
    HRESULT hr = ID3D12Fence_SetEventOnCompletion(fence, value, v->event);
    return SUCCEEDED(hr) && WaitForSingleObject(v->event, INFINITE) == WAIT_OBJECT_0 &&
           ID3D12Fence_GetCompletedValue(fence) != UINT64_MAX;
}

static struct command_slot *get_slot(struct mp_d3d12_deint *p)
{
    struct mp_d3d12_vpp *v = p->vpp;
    uint64_t completed = ID3D12Fence_GetCompletedValue(v->fence);
    if (completed == UINT64_MAX)
        return NULL;
    struct command_slot *slot = NULL, *oldest = &v->slots[0];
    for (int i = 0; i < NUM_SLOTS; i++) {
        struct command_slot *s = &v->slots[i];
        if (!s->completion || s->completion <= completed) {
            slot = s;
            break;
        }
        if (s->completion < oldest->completion)
            oldest = s;
    }
    if (!slot) {
        // Allocator reuse is governed by actual fence completion, never time.
        if (!wait_fence(v, v->fence, oldest->completion))
            return NULL;
        slot = oldest;
    }
    clear_slot(slot);
    if (!slot->allocator && !create_slot(p, slot))
        return NULL;
    HRESULT hr = ID3D12CommandAllocator_Reset(slot->allocator);
    if (SUCCEEDED(hr))
        hr = ID3D12VideoProcessCommandList1_Reset(slot->list, slot->allocator);
    return SUCCEEDED(hr) ? slot : NULL;
}

static void keep_frame(struct command_slot *slot, AVD3D12VAFrame *frame)
{
    IUnknown *objects[] = {(IUnknown *)frame->texture, (IUnknown *)frame->sync_ctx.fence};
    for (int i = 0; i < 2; i++) {
        IUnknown_AddRef(objects[i]);
        slot->keep[slot->num_keep++] = objects[i];
    }
}

static void barrier_frame(D3D12_RESOURCE_BARRIER *barriers, int *num,
    AVD3D12VAFrame *frame, D3D12_RESOURCE_STATES state)
{
    D3D12_RESOURCE_DESC desc;
    ID3D12Resource_GetDesc(frame->texture, &desc);
    for (int plane = 0; plane < 2; plane++) {
        barriers[(*num)++] = (D3D12_RESOURCE_BARRIER) {
            .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {.pResource = frame->texture,
                .Subresource = mp_d3d12_deint_slice(frame) * desc.MipLevels +
                               plane * desc.MipLevels * desc.DepthOrArraySize,
                .StateBefore = D3D12_RESOURCE_STATE_COMMON,
                .StateAfter = state},
        };
    }
}

int mp_d3d12_vpp_render(struct mp_d3d12_deint *p,
    const struct mp_d3d12_deint_source *src, struct mp_image *out)
{
    struct mp_d3d12_vpp *v = p->vpp;
    struct processor *proc = &v->processors[!src->top_first];
    if (!proc->processor || native_color(&src->cur->params) != v->color)
        return 0;
    for (int i = 0; i < proc->past; i++) {
        if (!src->past[i])
            goto boundary;
    }
    for (int i = 0; i < proc->future; i++) {
        if (!src->future[i])
            goto boundary;
    }
    struct command_slot *slot = get_slot(p);
    if (!slot)
        return -1;

    AVD3D12VAFrame *frames[MAX_FRAMES] = {mp_d3d12_deint_frame(src->cur)};
    int num_frames = 1;
    ID3D12Resource *past[MP_D3D12_DEINT_MAX_REFS], *future[MP_D3D12_DEINT_MAX_REFS];
    UINT past_sub[MP_D3D12_DEINT_MAX_REFS], future_sub[MP_D3D12_DEINT_MAX_REFS];
    for (int direction = 0; direction < 2; direction++) {
        UINT count = direction ? proc->future : proc->past;
        for (int i = 0; i < count; i++) {
            AVD3D12VAFrame *frame = mp_d3d12_deint_frame(
                direction ? src->future[i] : src->past[i]);
            if (direction) {
                future[i] = frame->texture;
                future_sub[i] = mp_d3d12_deint_slice(frame);
            } else {
                past[i] = frame->texture;
                past_sub[i] = mp_d3d12_deint_slice(frame);
            }
            frames[num_frames++] = frame;
        }
    }
    frames[num_frames++] = mp_d3d12_deint_frame(out);
    D3D12_RESOURCE_BARRIER barriers[MAX_FRAMES * 2];
    int num_barriers = 0;
    for (int i = 0; i < num_frames; i++) {
        HRESULT hr = ID3D12CommandQueue_Wait(v->queue, frames[i]->sync_ctx.fence,
                                             frames[i]->sync_ctx.fence_value);
        if (FAILED(hr))
            return -1;
        keep_frame(slot, frames[i]);
        bool alias = false;
        for (int j = 0; j < i; j++) {
            alias |= frames[j]->texture == frames[i]->texture &&
                     mp_d3d12_deint_slice(frames[j]) == mp_d3d12_deint_slice(frames[i]);
        }
        if (!alias) {
            barrier_frame(barriers, &num_barriers, frames[i], i == num_frames - 1
                ? D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE : D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ);
        }
    }
    ID3D12VideoProcessCommandList1_ResourceBarrier(slot->list, num_barriers, barriers);
    bool discontinuity = v->discontinuity || v->last_top_first != src->top_first ||
                         p->field_index != v->last_field_index + 1;
    D3D12_VIDEO_PROCESS_INPUT_STREAM_ARGUMENTS1 input = {
        .InputStream[0] = {.pTexture2D = frames[0]->texture,
            .Subresource = mp_d3d12_deint_slice(frames[0]),
            .ReferenceSet = {.NumPastFrames = proc->past,
                .ppPastFrames = proc->past ? past : NULL,
                .pPastSubresources = proc->past ? past_sub : NULL,
                .NumFutureFrames = proc->future,
                .ppFutureFrames = proc->future ? future : NULL,
                .pFutureSubresources = proc->future ? future_sub : NULL}},
        .Transform = {.SourceRectangle = {0, 0, v->width, v->height},
            .DestinationRectangle = {0, 0, v->width, v->height}},
        .Flags = discontinuity ? D3D12_VIDEO_PROCESS_INPUT_STREAM_FLAG_FRAME_DISCONTINUITY
                 : src->second_field ? D3D12_VIDEO_PROCESS_INPUT_STREAM_FLAG_FRAME_REPEAT : 0,
        .RateInfo = {.OutputIndex = src->second_field,
            .InputFrameOrField = p->field_index},
        .AlphaBlending = {.Alpha = 1.0f},
        .FieldType = src->top_first ? D3D12_VIDEO_FIELD_TYPE_INTERLACED_TOP_FIELD_FIRST
                                   : D3D12_VIDEO_FIELD_TYPE_INTERLACED_BOTTOM_FIELD_FIRST,
    };
    D3D12_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS output = {
        .OutputStream[0].pTexture2D = frames[num_frames - 1]->texture,
        .TargetRectangle = {0, 0, v->width, v->height},
    };
    ID3D12VideoProcessCommandList1_ProcessFrames1(slot->list, proc->processor, &output, 1, &input);
    for (int i = 0; i < num_barriers; i++) {
        D3D12_RESOURCE_STATES state = barriers[i].Transition.StateAfter;
        barriers[i].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        barriers[i].Transition.StateBefore = state;
    }
    ID3D12VideoProcessCommandList1_ResourceBarrier(slot->list, num_barriers, barriers);
    HRESULT hr = ID3D12VideoProcessCommandList1_Close(slot->list);
    if (FAILED(hr))
        return -1;
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)slot->list};
    ID3D12CommandQueue_ExecuteCommandLists(v->queue, 1, lists);
    HRESULT signal_error = S_OK;
    ID3D12Fence *last_signal = NULL;
    uint64_t last_value = 0;
    for (int i = 0; i < num_frames; i++) {
        uint64_t value = frames[i]->sync_ctx.fence_value + 1;
        hr = ID3D12CommandQueue_Signal(v->queue, frames[i]->sync_ctx.fence, value);
        if (FAILED(hr)) {
            signal_error = hr;
        } else {
            frames[i]->sync_ctx.fence_value = value;
            last_signal = frames[i]->sync_ctx.fence;
            last_value = value;
        }
    }
    uint64_t completion = v->submitted + 1;
    hr = ID3D12CommandQueue_Signal(v->queue, v->fence, completion);
    if (SUCCEEDED(hr)) {
        slot->completion = completion;
        v->submitted = completion;
    } else if (last_signal) {
        // Even on failure, retain submitted resources until a successfully
        // queued completion point retires the work.
        v->retire_fence = last_signal;
        ID3D12Fence_AddRef(v->retire_fence);
        v->retire_value = last_value;
    }
    if (FAILED(hr) || FAILED(signal_error)) {
        MP_ERR(v, "D3D12 CUSTOM queue signal failed: 0x%08lx (device 0x%08lx).\n",
               (unsigned long)(FAILED(hr) ? hr : signal_error),
               (unsigned long)ID3D12Device_GetDeviceRemovedReason(p->device->device));
        return -1;
    }
    v->discontinuity = false;
    v->last_field_index = p->field_index;
    v->last_top_first = src->top_first;
    if (!v->logged) {
        MP_VERBOSE(v, "D3D12 deinterlace: native CUSTOM, %d-bit, field-rate, no download.\n",
                   p->depth);
        v->logged = true;
    }
    return 1;
boundary:
    if (!p->boundary_logged) {
        MP_DBG(p, "D3D12 CUSTOM references incomplete at stream boundary; using GPU BWDIF.\n");
        p->boundary_logged = true;
    }
    return 0;
}

void mp_d3d12_vpp_destroy(struct mp_d3d12_vpp **ptr)
{
    struct mp_d3d12_vpp *v = *ptr;
    if (!v)
        return;
    if (v->retire_fence)
        wait_fence(v, v->retire_fence, v->retire_value);
    if (v->submitted && v->fence)
        wait_fence(v, v->fence, v->submitted);
    for (int i = 0; i < NUM_SLOTS; i++) {
        struct command_slot *slot = &v->slots[i];
        clear_slot(slot);
        if (slot->list)
            ID3D12VideoProcessCommandList1_Release(slot->list);
        if (slot->allocator)
            ID3D12CommandAllocator_Release(slot->allocator);
    }
    for (int i = 0; i < 2; i++) {
        if (v->processors[i].processor)
            ID3D12VideoProcessor_Release(v->processors[i].processor);
    }
    if (v->queue)
        ID3D12CommandQueue_Release(v->queue);
    if (v->fence)
        ID3D12Fence_Release(v->fence);
    if (v->retire_fence)
        ID3D12Fence_Release(v->retire_fence);
    if (v->event)
        CloseHandle(v->event);
    talloc_free(v);
    *ptr = NULL;
}
