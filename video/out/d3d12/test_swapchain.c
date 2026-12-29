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

#include <windows.h>
#include <dxgi1_6.h>

#include "common/common.h"
#include "osdep/threads.h"
#include "osdep/windows_utils.h"

#include "display_sim.h"
#include "test_swapchain.h"

#define MAX_QUEUED 16

struct present {
    UINT count;         // as counted by GetLastPresentCount()
    int interval;
};

struct test_swapchain {
    IDXGISwapChain4 iface; // must be first
    LONG refs;

    ID3D12Device *dev;
    ID3D12CommandQueue *queue;
    ID3D12Resource *buffers[DXGI_MAX_SWAP_CHAIN_BUFFERS];
    DXGI_SWAP_CHAIN_DESC1 desc;
    DXGI_COLOR_SPACE_TYPE color_space;
    UINT index;                 // current back buffer
    UINT max_latency;
    HANDLE latency;             // semaphore, one for each present that may be queued

    // Reaches the present count when the GPU is done with the frame.
    ID3D12Fence *fence;
    HANDLE fence_event;
    HANDLE timer;
    HANDLE quit;
    mp_thread thread;
    bool have_thread;

    mp_mutex lock;
    mp_cond wakeup;
    // --- protected by lock
    struct mp_display_sim sim;
    struct present queued[MAX_QUEUED];
    int num_queued;             // including the one that is about to be shown
    bool terminate;
    UINT submitted;
    UINT shown;
    int shown_interval;         // sync interval of that present
    DXGI_FRAME_STATISTICS stats; // latest ones
};

static struct test_swapchain *get(IDXGISwapChain4 *iface)
{
    return (struct test_swapchain *) iface;
}

static int64_t qpc_now(void)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

static int64_t qpc_frequency(void)
{
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return frequency.QuadPart;
}

// Both return false if the swapchain is being destroyed.
static bool wait_handle(struct test_swapchain *s, HANDLE handle)
{
    HANDLE handles[] = {s->quit, handle};
    return WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0 + 1;
}

static bool wait_until(struct test_swapchain *s, int64_t time)
{
    for (;;) {
        int64_t left = time - qpc_now();
        if (left <= 0)
            return true;
        LARGE_INTEGER due = {
            .QuadPart = -MPMAX(left * 10000000 / qpc_frequency(), 1),
        };
        if (!SetWaitableTimer(s->timer, &due, 0, NULL, NULL, FALSE) ||
            !wait_handle(s, s->timer))
            return false;
    }
}

// Shows the queued presents one after another, once the GPU has finished them.
static MP_THREAD_VOID display_thread(void *arg)
{
    struct test_swapchain *s = arg;
    mp_thread_set_name("test display");

    mp_mutex_lock(&s->lock);
    for (;;) {
        while (!s->num_queued && !s->terminate)
            mp_cond_wait(&s->wakeup, &s->lock);
        if (s->terminate)
            break;
        struct present present = s->queued[0];
        mp_mutex_unlock(&s->lock);

        bool ok = SUCCEEDED(ID3D12Fence_SetEventOnCompletion(s->fence,
                                present.count, s->fence_event)) &&
                  wait_handle(s, s->fence_event);

        mp_mutex_lock(&s->lock);
        while (ok) {
            struct mp_display_flip flip =
                mp_display_sim_plan(&s->sim, qpc_now(), present.interval);
            mp_mutex_unlock(&s->lock);
            ok = wait_until(s, flip.time);
            mp_mutex_lock(&s->lock);
            if (ok && mp_display_sim_flip(&s->sim, &flip, qpc_now()))
                break;
        }
        if (!ok)
            break;
        s->shown = present.count;
        s->shown_interval = present.interval;
        MP_TARRAY_REMOVE_AT(s->queued, s->num_queued, 0);
        ReleaseSemaphore(s->latency, 1, NULL);
        mp_cond_broadcast(&s->wakeup);
    }
    mp_mutex_unlock(&s->lock);
    MP_THREAD_RETURN();
}

static HRESULT create_buffers(struct test_swapchain *s)
{
    D3D12_HEAP_PROPERTIES heap = {
        .Type = D3D12_HEAP_TYPE_DEFAULT,
    };
    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = s->desc.Width,
        .Height = s->desc.Height,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = s->desc.Format,
        .SampleDesc = { .Count = 1 },
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
    };
    for (int n = 0; n < s->desc.BufferCount; n++) {
        HRESULT hr = ID3D12Device_CreateCommittedResource(s->dev, &heap,
            D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PRESENT, NULL,
            &IID_ID3D12Resource, (void **) &s->buffers[n]);
        if (FAILED(hr))
            return hr;
    }
    s->index = 0;
    return S_OK;
}

static void destroy(struct test_swapchain *s)
{
    if (s->have_thread) {
        mp_mutex_lock(&s->lock);
        s->terminate = true;
        mp_cond_broadcast(&s->wakeup);
        mp_mutex_unlock(&s->lock);
        SetEvent(s->quit);
        mp_thread_join(s->thread);
    }
    for (int n = 0; n < MP_ARRAY_SIZE(s->buffers); n++)
        SAFE_RELEASE(s->buffers[n]);
    SAFE_RELEASE(s->fence);
    SAFE_RELEASE(s->queue);
    SAFE_RELEASE(s->dev);
    HANDLE handles[] = {s->latency, s->fence_event, s->timer, s->quit};
    for (int n = 0; n < MP_ARRAY_SIZE(handles); n++) {
        if (handles[n])
            CloseHandle(handles[n]);
    }
    mp_cond_destroy(&s->wakeup);
    mp_mutex_destroy(&s->lock);
    talloc_free(s);
}

static ULONG STDMETHODCALLTYPE sc_AddRef(IDXGISwapChain4 *iface)
{
    return InterlockedIncrement(&get(iface)->refs);
}

static ULONG STDMETHODCALLTYPE sc_Release(IDXGISwapChain4 *iface)
{
    ULONG refs = InterlockedDecrement(&get(iface)->refs);
    if (!refs)
        destroy(get(iface));
    return refs;
}

static HRESULT STDMETHODCALLTYPE sc_QueryInterface(IDXGISwapChain4 *iface,
                                                   REFIID riid, void **out)
{
    const IID *const known[] = {
        &IID_IUnknown, &IID_IDXGIObject, &IID_IDXGIDeviceSubObject,
        &IID_IDXGISwapChain, &IID_IDXGISwapChain1, &IID_IDXGISwapChain2,
        &IID_IDXGISwapChain3, &IID_IDXGISwapChain4,
    };
    for (int n = 0; n < MP_ARRAY_SIZE(known); n++) {
        if (IsEqualIID(riid, known[n])) {
            sc_AddRef(iface);
            *out = iface;
            return S_OK;
        }
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static HRESULT STDMETHODCALLTYPE sc_SetPrivateData(IDXGISwapChain4 *iface,
    REFGUID name, UINT size, const void *data)
{
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE sc_SetPrivateDataInterface(
    IDXGISwapChain4 *iface, REFGUID name, const IUnknown *unknown)
{
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE sc_GetPrivateData(IDXGISwapChain4 *iface,
    REFGUID name, UINT *size, void *data)
{
    return DXGI_ERROR_NOT_FOUND;
}

static HRESULT STDMETHODCALLTYPE sc_GetParent(IDXGISwapChain4 *iface,
                                              REFIID riid, void **out)
{
    *out = NULL;
    return E_NOINTERFACE;
}

static HRESULT STDMETHODCALLTYPE sc_GetDevice(IDXGISwapChain4 *iface,
                                              REFIID riid, void **out)
{
    return ID3D12CommandQueue_QueryInterface(get(iface)->queue, riid, out);
}

static HRESULT STDMETHODCALLTYPE sc_Present(IDXGISwapChain4 *iface,
                                            UINT interval, UINT flags)
{
    struct test_swapchain *s = get(iface);
    if (interval > 4 || (flags & ~DXGI_PRESENT_ALLOW_TEARING))
        return DXGI_ERROR_INVALID_CALL;
    if ((flags & DXGI_PRESENT_ALLOW_TEARING) &&
        (interval || !(s->desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)))
        return DXGI_ERROR_INVALID_CALL;
    // Without tearing, 0 only means not to wait for older presents.
    if (!interval && !(flags & DXGI_PRESENT_ALLOW_TEARING))
        interval = 1;

    HRESULT hr = ID3D12CommandQueue_Signal(s->queue, s->fence, s->submitted + 1);
    if (FAILED(hr))
        return hr;
    mp_mutex_lock(&s->lock);
    // This is where a real one blocks if the application ignores the latency object.
    while (s->num_queued >= s->desc.BufferCount)
        mp_cond_wait(&s->wakeup, &s->lock);
    s->queued[s->num_queued++] = (struct present) {
        .count = ++s->submitted,
        .interval = interval,
    };
    mp_cond_broadcast(&s->wakeup);
    mp_mutex_unlock(&s->lock);
    s->index = (s->index + 1) % s->desc.BufferCount;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_Present1(IDXGISwapChain4 *iface,
    UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS *params)
{
    return sc_Present(iface, interval, flags);
}

static HRESULT STDMETHODCALLTYPE sc_GetBuffer(IDXGISwapChain4 *iface, UINT index,
                                              REFIID riid, void **out)
{
    struct test_swapchain *s = get(iface);
    if (index >= s->desc.BufferCount || !s->buffers[index])
        return DXGI_ERROR_INVALID_CALL;
    return ID3D12Resource_QueryInterface(s->buffers[index], riid, out);
}

static HRESULT STDMETHODCALLTYPE sc_ResizeBuffers(IDXGISwapChain4 *iface,
    UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
    struct test_swapchain *s = get(iface);
    if ((count && count != s->desc.BufferCount) || flags != s->desc.Flags ||
        !width || !height)
        return DXGI_ERROR_INVALID_CALL;
    // As with a real one, nobody else may still use the old buffers.
    for (int n = 0; n < s->desc.BufferCount; n++) {
        if (!s->buffers[n])
            continue;
        ID3D12Resource_AddRef(s->buffers[n]);
        if (ID3D12Resource_Release(s->buffers[n]) != 1)
            return DXGI_ERROR_INVALID_CALL;
    }
    mp_mutex_lock(&s->lock);
    while (s->num_queued)
        mp_cond_wait(&s->wakeup, &s->lock);
    mp_mutex_unlock(&s->lock);

    for (int n = 0; n < s->desc.BufferCount; n++)
        SAFE_RELEASE(s->buffers[n]);
    s->desc.Width = width;
    s->desc.Height = height;
    if (format != DXGI_FORMAT_UNKNOWN)
        s->desc.Format = format;
    return create_buffers(s);
}

static HRESULT STDMETHODCALLTYPE sc_ResizeBuffers1(IDXGISwapChain4 *iface,
    UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
    const UINT *node_masks, IUnknown *const *queues)
{
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE sc_ResizeTarget(IDXGISwapChain4 *iface,
                                                 const DXGI_MODE_DESC *mode)
{
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE sc_SetFullscreenState(IDXGISwapChain4 *iface,
    BOOL fullscreen, IDXGIOutput *target)
{
    return fullscreen ? DXGI_ERROR_NOT_CURRENTLY_AVAILABLE : S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_GetFullscreenState(IDXGISwapChain4 *iface,
    BOOL *fullscreen, IDXGIOutput **target)
{
    if (fullscreen)
        *fullscreen = FALSE;
    if (target)
        *target = NULL;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_GetContainingOutput(IDXGISwapChain4 *iface,
                                                        IDXGIOutput **output)
{
    *output = NULL;
    return DXGI_ERROR_UNSUPPORTED;
}

static HRESULT STDMETHODCALLTYPE sc_GetDesc(IDXGISwapChain4 *iface,
                                            DXGI_SWAP_CHAIN_DESC *desc)
{
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE sc_GetDesc1(IDXGISwapChain4 *iface,
                                             DXGI_SWAP_CHAIN_DESC1 *desc)
{
    *desc = get(iface)->desc;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_GetFullscreenDesc(IDXGISwapChain4 *iface,
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC *desc)
{
    *desc = (DXGI_SWAP_CHAIN_FULLSCREEN_DESC) { .Windowed = TRUE };
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_GetHwnd(IDXGISwapChain4 *iface, HWND *window)
{
    *window = NULL;
    return DXGI_ERROR_INVALID_CALL;
}

static HRESULT STDMETHODCALLTYPE sc_GetCoreWindow(IDXGISwapChain4 *iface,
                                                  REFIID riid, void **out)
{
    *out = NULL;
    return DXGI_ERROR_INVALID_CALL;
}

static BOOL STDMETHODCALLTYPE sc_IsTemporaryMonoSupported(IDXGISwapChain4 *iface)
{
    return FALSE;
}

static HRESULT STDMETHODCALLTYPE sc_GetRestrictToOutput(IDXGISwapChain4 *iface,
                                                        IDXGIOutput **output)
{
    *output = NULL;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_SetBackgroundColor(IDXGISwapChain4 *iface,
                                                       const DXGI_RGBA *color)
{
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_GetBackgroundColor(IDXGISwapChain4 *iface,
                                                       DXGI_RGBA *color)
{
    *color = (DXGI_RGBA) {0};
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_SetRotation(IDXGISwapChain4 *iface,
                                                DXGI_MODE_ROTATION rotation)
{
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_GetRotation(IDXGISwapChain4 *iface,
                                                DXGI_MODE_ROTATION *rotation)
{
    *rotation = DXGI_MODE_ROTATION_IDENTITY;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_SetSourceSize(IDXGISwapChain4 *iface,
                                                  UINT width, UINT height)
{
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE sc_GetSourceSize(IDXGISwapChain4 *iface,
                                                  UINT *width, UINT *height)
{
    *width = get(iface)->desc.Width;
    *height = get(iface)->desc.Height;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_SetMaximumFrameLatency(IDXGISwapChain4 *iface,
                                                           UINT latency)
{
    struct test_swapchain *s = get(iface);
    if (!latency || latency > MAX_QUEUED)
        return DXGI_ERROR_INVALID_CALL;
    for (; s->max_latency < latency; s->max_latency++)
        ReleaseSemaphore(s->latency, 1, NULL);
    for (; s->max_latency > latency; s->max_latency--)
        WaitForSingleObject(s->latency, INFINITE);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_GetMaximumFrameLatency(IDXGISwapChain4 *iface,
                                                           UINT *latency)
{
    *latency = get(iface)->max_latency;
    return S_OK;
}

static HANDLE STDMETHODCALLTYPE sc_GetFrameLatencyWaitableObject(
    IDXGISwapChain4 *iface)
{
    // The caller has to close it.
    HANDLE handle = NULL;
    DuplicateHandle(GetCurrentProcess(), get(iface)->latency, GetCurrentProcess(),
                    &handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return handle;
}

static HRESULT STDMETHODCALLTYPE sc_SetMatrixTransform(IDXGISwapChain4 *iface,
    const DXGI_MATRIX_3X2_F *matrix)
{
    return DXGI_ERROR_INVALID_CALL;
}

static HRESULT STDMETHODCALLTYPE sc_GetMatrixTransform(IDXGISwapChain4 *iface,
                                                       DXGI_MATRIX_3X2_F *matrix)
{
    return DXGI_ERROR_INVALID_CALL;
}

static UINT STDMETHODCALLTYPE sc_GetCurrentBackBufferIndex(IDXGISwapChain4 *iface)
{
    return get(iface)->index;
}

static HRESULT STDMETHODCALLTYPE sc_CheckColorSpaceSupport(IDXGISwapChain4 *iface,
    DXGI_COLOR_SPACE_TYPE color_space, UINT *support)
{
    switch (color_space) {
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
    case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
    case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:
        *support = DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT;
        return S_OK;
    default:
        *support = 0;
        return S_OK;
    }
}

static HRESULT STDMETHODCALLTYPE sc_SetColorSpace1(IDXGISwapChain4 *iface,
    DXGI_COLOR_SPACE_TYPE color_space)
{
    UINT support;
    sc_CheckColorSpaceSupport(iface, color_space, &support);
    if (!support)
        return DXGI_ERROR_INVALID_CALL;
    get(iface)->color_space = color_space;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_SetHDRMetaData(IDXGISwapChain4 *iface,
    DXGI_HDR_METADATA_TYPE type, UINT size, void *data)
{
    bool ok = type == DXGI_HDR_METADATA_TYPE_NONE ? !size :
              type == DXGI_HDR_METADATA_TYPE_HDR10 && data &&
              size == sizeof(DXGI_HDR_METADATA_HDR10);
    return ok ? S_OK : DXGI_ERROR_INVALID_CALL;
}

static HRESULT STDMETHODCALLTYPE sc_GetFrameStatistics(IDXGISwapChain4 *iface,
                                                       DXGI_FRAME_STATISTICS *stats)
{
    struct test_swapchain *s = get(iface);
    mp_mutex_lock(&s->lock);
    struct mp_display_refresh last = mp_display_sim_refresh(&s->sim, qpc_now());
    // They stop if synchronized presents drive a dynamic refresh rate.
    if (s->sim.dynamic && s->shown_interval > 0 && s->stats.PresentCount) {
        *stats = s->stats;
        mp_mutex_unlock(&s->lock);
        return S_OK;
    }
    s->stats = *stats = (DXGI_FRAME_STATISTICS) {
        .PresentCount = s->shown,
        .PresentRefreshCount = s->shown ? s->sim.shown : 0,
        .SyncRefreshCount = last.count,
        .SyncQPCTime = { .QuadPart = last.time },
    };
    mp_mutex_unlock(&s->lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sc_GetLastPresentCount(IDXGISwapChain4 *iface,
                                                        UINT *count)
{
    struct test_swapchain *s = get(iface);
    mp_mutex_lock(&s->lock);
    *count = s->submitted;
    mp_mutex_unlock(&s->lock);
    return S_OK;
}

#define METHOD(name) .name = sc_##name
static IDXGISwapChain4Vtbl vtable = {
    METHOD(QueryInterface),
    METHOD(AddRef),
    METHOD(Release),
    METHOD(SetPrivateData),
    METHOD(SetPrivateDataInterface),
    METHOD(GetPrivateData),
    METHOD(GetParent),
    METHOD(GetDevice),
    METHOD(Present),
    METHOD(GetBuffer),
    METHOD(SetFullscreenState),
    METHOD(GetFullscreenState),
    METHOD(GetDesc),
    METHOD(ResizeBuffers),
    METHOD(ResizeTarget),
    METHOD(GetContainingOutput),
    METHOD(GetFrameStatistics),
    METHOD(GetLastPresentCount),
    METHOD(GetDesc1),
    METHOD(GetFullscreenDesc),
    METHOD(GetHwnd),
    METHOD(GetCoreWindow),
    METHOD(Present1),
    METHOD(IsTemporaryMonoSupported),
    METHOD(GetRestrictToOutput),
    METHOD(SetBackgroundColor),
    METHOD(GetBackgroundColor),
    METHOD(SetRotation),
    METHOD(GetRotation),
    METHOD(SetSourceSize),
    METHOD(GetSourceSize),
    METHOD(SetMaximumFrameLatency),
    METHOD(GetMaximumFrameLatency),
    METHOD(GetFrameLatencyWaitableObject),
    METHOD(SetMatrixTransform),
    METHOD(GetMatrixTransform),
    METHOD(GetCurrentBackBufferIndex),
    METHOD(CheckColorSpaceSupport),
    METHOD(SetColorSpace1),
    METHOD(ResizeBuffers1),
    METHOD(SetHDRMetaData),
};

IDXGISwapChain3 *mp_test_swapchain_create(pl_d3d12 d3d12,
    const struct mp_test_swapchain_params *params)
{
    struct test_swapchain *s = talloc_zero(NULL, struct test_swapchain);
    s->iface.lpVtbl = &vtable;
    s->refs = 1;
    s->dev = d3d12->device;
    ID3D12Device_AddRef(s->dev);
    s->queue = d3d12->queue;
    ID3D12CommandQueue_AddRef(s->queue);
    s->color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    s->desc = (DXGI_SWAP_CHAIN_DESC1) {
        .Width = params->width,
        .Height = params->height,
        .Format = params->format != DXGI_FORMAT_UNKNOWN
                ? params->format : DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc = { .Count = 1 },
        .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
        .BufferCount = MPCLAMP(params->buffer_count, 2, DXGI_MAX_SWAP_CHAIN_BUFFERS),
        .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
        .Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                 (params->allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0),
    };
    mp_mutex_init(&s->lock);
    mp_cond_init(&s->wakeup);
    mp_display_sim_init(&s->sim, qpc_frequency(), params->min_hz, params->max_hz,
                        params->follows, qpc_now());
    s->sim.dynamic = params->dynamic;

    s->max_latency = 1;
    s->latency = CreateSemaphoreW(NULL, 1, LONG_MAX, NULL);
    s->fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    s->quit = CreateEventW(NULL, TRUE, FALSE, NULL);
    s->timer = CreateWaitableTimerExW(NULL, NULL,
                                      CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                      TIMER_ALL_ACCESS);
    if (!s->timer)
        s->timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    if (!s->latency || !s->fence_event || !s->quit || !s->timer)
        goto error;
    if (FAILED(ID3D12Device_CreateFence(s->dev, 0, D3D12_FENCE_FLAG_NONE,
                                        &IID_ID3D12Fence, (void **) &s->fence)) ||
        FAILED(create_buffers(s)))
        goto error;
    if (mp_thread_create(&s->thread, display_thread, s))
        goto error;
    s->have_thread = true;
    return (IDXGISwapChain3 *) &s->iface;

error:
    destroy(s);
    return NULL;
}
