/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

// Presents a tiny window on each refresh with the software renderer, and does
// nothing else. If this misses refreshes, then a player on the same machine is
// allowed to do that as well. Runs until stdin is closed.

#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>

#include <stdio.h>

static volatile LONG stop;

static DWORD WINAPI wait_for_stdin(void *arg)
{
    char buf[16];
    DWORD num;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    while (ReadFile(in, buf, sizeof(buf), &num, NULL) && num) {}
    InterlockedExchange(&stop, 1);
    return 0;
}

#define CHECK(x) do {                                                   \
        HRESULT hr_ = (x);                                              \
        if (FAILED(hr_)) {                                              \
            printf("present-control: line %d failed: 0x%08lx\n",        \
                   __LINE__, (unsigned long) hr_);                      \
            return 1;                                                   \
        }                                                               \
    } while (0)

int main(void)
{
    const int size = 64;
    WNDCLASSW wc = {
        .lpfnWndProc = DefWindowProcW,
        .hInstance = GetModuleHandleW(NULL),
        .lpszClassName = L"mpv-present-control",
    };
    RegisterClassW(&wc);
    // On top so that it stays visible, but it never takes the focus.
    HWND window = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName,
        L"", WS_POPUP, 0, 0, size, size, NULL, NULL, wc.hInstance, NULL);
    if (!window)
        return 1;
    ShowWindow(window, SW_SHOWNOACTIVATE);

    ID3D11Device *device;
    ID3D11DeviceContext *context;
    CHECK(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0,
                            D3D11_SDK_VERSION, &device, NULL, &context));
    IDXGIFactory2 *factory;
    CHECK(CreateDXGIFactory2(0, &IID_IDXGIFactory2, (void **) &factory));
    DXGI_SWAP_CHAIN_DESC1 desc = {
        .Width = size,
        .Height = size,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc = {.Count = 1},
        .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
        .BufferCount = 3,
        .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
        .Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT,
    };
    IDXGISwapChain1 *swapchain;
    CHECK(IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *) device,
                                               window, &desc, NULL, NULL,
                                               &swapchain));

    // Signaled on each refresh that has taken a present. Unlike the present itself
    // this also works on a desktop that is not shown (DXGI_STATUS_OCCLUDED).
    IDXGISwapChain2 *swapchain2;
    CHECK(IDXGISwapChain1_QueryInterface(swapchain, &IID_IDXGISwapChain2,
                                         (void **) &swapchain2));
    CHECK(IDXGISwapChain2_SetMaximumFrameLatency(swapchain2, 2));
    HANDLE latency = IDXGISwapChain2_GetFrameLatencyWaitableObject(swapchain2);
    if (!latency)
        return 1;

    if (!CreateThread(NULL, 0, wait_for_stdin, NULL, 0, NULL))
        return 1;

    LARGE_INTEGER freq, now, start = {0}, last = {0};
    QueryPerformanceFrequency(&freq);
    LONGLONG gap = 0;
    // The first ones only fill the queue.
    int num = -10;
    while (!stop) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);

        WaitForSingleObject(latency, 1000);

        ID3D11Texture2D *buffer;
        ID3D11RenderTargetView *view;
        CHECK(IDXGISwapChain1_GetBuffer(swapchain, 0, &IID_ID3D11Texture2D,
                                        (void **) &buffer));
        CHECK(ID3D11Device_CreateRenderTargetView(
            device, (ID3D11Resource *) buffer, NULL, &view));
        float color[4] = {(num & 63) / 63.0f, 0.5f, 0.5f, 1.0f};
        ID3D11DeviceContext_ClearRenderTargetView(context, view, color);
        ID3D11RenderTargetView_Release(view);
        ID3D11Texture2D_Release(buffer);
        CHECK(IDXGISwapChain1_Present(swapchain, 1, 0));

        QueryPerformanceCounter(&now);
        if (num >= 0) {
            if (num == 0) {
                start = now;
            } else if (now.QuadPart - last.QuadPart > gap) {
                gap = now.QuadPart - last.QuadPart;
            }
            last = now;
        }
        num++;
    }

    double seconds = (double) (last.QuadPart - start.QuadPart) / freq.QuadPart;
    if (num < 2 || seconds <= 0) {
        printf("present-control: stopped too early\n");
        return 1;
    }
    printf("present-control: %d presents in %.3f s (%.3f Hz, longest gap "
           "%.3f ms)\n", num, seconds, (num - 1) / seconds,
           gap * 1000.0 / freq.QuadPart);
    return 0;
}
