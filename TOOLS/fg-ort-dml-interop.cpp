/*
 * Native ONNX Runtime DirectML interop probe for the RIFE research backend.
 *
 * This deliberately lives outside mpv.  It proves the two properties that
 * the Python benchmark cannot prove: ORT can consume caller-owned D3D12
 * resources without a copy, and it can execute on the exact DIRECT queue
 * supplied by the renderer.  The ORT and DirectML DLLs are loaded by absolute
 * path, so an unpacked NuGet/wheel is sufficient and nothing is installed.
 *
 * Build (from a VS developer prompt):
 *   cl /nologo /std:c++20 /EHsc /O2 /I<ORT include> \
 *      TOOLS\fg-ort-dml-interop.cpp /Fe:fg-ort-dml-interop.exe \
 *      d3d12.lib dxgi.lib
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define DML_TARGET_VERSION 0x6400

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <DirectML.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <numeric>
#include <string>
#include <vector>

#include <onnxruntime_c_api.h>
#include <dml_provider_factory.h>

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

namespace {

using OrtGetApiBaseFn = const OrtApiBase *(ORT_API_CALL *)(void);
using DMLCreateDevice1Fn = HRESULT (WINAPI *)(
    ID3D12Device *, DML_CREATE_DEVICE_FLAGS, DML_FEATURE_LEVEL, REFIID, void **);

struct Args {
    std::wstring ort_dll;
    std::wstring directml_dll;
    std::wstring model;
    int width = 1920;
    int height = 1088;
    int warmup = 20;
    int runs = 100;
    bool warp = false;
};

static std::string narrow(const std::wstring& value)
{
    if (value.empty())
        return {};
    int size = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1,
                                   nullptr, 0, nullptr, nullptr);
    std::string out(size > 0 ? size : 0, '\0');
    if (size > 0) {
        WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1,
                            out.data(), size, nullptr, nullptr);
        out.resize(size - 1);
    }
    return out;
}

static void usage()
{
    std::fputs(
        "usage: fg-ort-dml-interop --ort-dll PATH --directml-dll PATH "
        "--model PATH [--width N --height N --warmup N --runs N --warp]\n",
        stderr);
}

static bool parse_int(const wchar_t *text, int& out)
{
    wchar_t *end = nullptr;
    long value = std::wcstol(text, &end, 10);
    if (!text[0] || !end || *end || value <= 0 || value > INT_MAX)
        return false;
    out = static_cast<int>(value);
    return true;
}

static bool parse_args(int argc, wchar_t **argv, Args& args)
{
    for (int i = 1; i < argc; i++) {
        std::wstring arg = argv[i];
        auto value = [&](std::wstring& dst) {
            if (++i >= argc)
                return false;
            dst = argv[i];
            return true;
        };
        if (arg == L"--ort-dll") {
            if (!value(args.ort_dll)) return false;
        } else if (arg == L"--directml-dll") {
            if (!value(args.directml_dll)) return false;
        } else if (arg == L"--model") {
            if (!value(args.model)) return false;
        } else if (arg == L"--width") {
            if (++i >= argc || !parse_int(argv[i], args.width)) return false;
        } else if (arg == L"--height") {
            if (++i >= argc || !parse_int(argv[i], args.height)) return false;
        } else if (arg == L"--warmup") {
            if (++i >= argc || !parse_int(argv[i], args.warmup)) return false;
        } else if (arg == L"--runs") {
            if (++i >= argc || !parse_int(argv[i], args.runs)) return false;
        } else if (arg == L"--warp") {
            args.warp = true;
        } else {
            return false;
        }
    }
    return !args.ort_dll.empty() && !args.directml_dll.empty() &&
           !args.model.empty();
}

static bool hr_ok(HRESULT hr, const char *what)
{
    if (SUCCEEDED(hr))
        return true;
    std::fprintf(stderr, "%s failed: HRESULT 0x%08lx\n", what,
                 static_cast<unsigned long>(hr));
    return false;
}

struct OrtObjects {
    HMODULE ort_module = nullptr;
    HMODULE dml_module = nullptr;
    const OrtApi *api = nullptr;
    const OrtDmlApi *dml_api = nullptr;
    OrtEnv *env = nullptr;
    OrtSessionOptions *options = nullptr;
    OrtSession *session = nullptr;
    OrtMemoryInfo *memory_info = nullptr;
    OrtIoBinding *binding = nullptr;

    ~OrtObjects()
    {
        if (api) {
            if (binding) api->ReleaseIoBinding(binding);
            if (memory_info) api->ReleaseMemoryInfo(memory_info);
            if (session) api->ReleaseSession(session);
            if (options) api->ReleaseSessionOptions(options);
            if (env) api->ReleaseEnv(env);
        }
        if (ort_module) FreeLibrary(ort_module);
        if (dml_module) FreeLibrary(dml_module);
    }

    bool status(OrtStatus *s, const char *what) const
    {
        if (!s)
            return true;
        std::fprintf(stderr, "%s failed: %s\n", what, api->GetErrorMessage(s));
        api->ReleaseStatus(s);
        return false;
    }
};

struct DeviceObjects {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDMLDevice> dml_device;
};

static bool create_device(const Args& args, OrtObjects& ort,
                          DeviceObjects& out, std::string& adapter_name)
{
    ComPtr<IDXGIFactory6> factory;
    if (!hr_ok(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)),
               "CreateDXGIFactory2"))
        return false;

    if (args.warp) {
        if (!hr_ok(factory->EnumWarpAdapter(IID_PPV_ARGS(&out.adapter)),
                   "EnumWarpAdapter"))
            return false;
    } else {
        for (UINT i = 0;; i++) {
            ComPtr<IDXGIAdapter1> candidate;
            HRESULT hr = factory->EnumAdapterByGpuPreference(
                i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                IID_PPV_ARGS(&candidate));
            if (hr == DXGI_ERROR_NOT_FOUND)
                break;
            if (FAILED(hr))
                continue;
            DXGI_ADAPTER_DESC1 desc{};
            candidate->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                continue;
            if (SUCCEEDED(D3D12CreateDevice(candidate.Get(),
                    D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&out.device)))) {
                out.adapter = candidate;
                break;
            }
        }
        if (!out.device) {
            std::fputs("no hardware D3D12 adapter found\n", stderr);
            return false;
        }
    }
    if (!out.device && !hr_ok(D3D12CreateDevice(out.adapter.Get(),
            D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&out.device)),
            "D3D12CreateDevice"))
        return false;

    DXGI_ADAPTER_DESC1 desc{};
    out.adapter->GetDesc1(&desc);
    adapter_name = narrow(desc.Description);

    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!hr_ok(out.device->CreateCommandQueue(&queue_desc,
            IID_PPV_ARGS(&out.queue)), "CreateCommandQueue(DIRECT)"))
        return false;

    auto create_dml = reinterpret_cast<DMLCreateDevice1Fn>(
        GetProcAddress(ort.dml_module, "DMLCreateDevice1"));
    if (!create_dml) {
        std::fputs("DirectML.dll has no DMLCreateDevice1 export\n", stderr);
        return false;
    }
    if (!hr_ok(create_dml(out.device.Get(), DML_CREATE_DEVICE_FLAG_NONE,
            DML_FEATURE_LEVEL_1_0, IID_PPV_ARGS(&out.dml_device)),
            "DMLCreateDevice1"))
        return false;
    return true;
}

static D3D12_HEAP_PROPERTIES heap_props(D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES props{};
    props.Type = type;
    props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    props.CreationNodeMask = 1;
    props.VisibleNodeMask = 1;
    return props;
}

static D3D12_RESOURCE_DESC buffer_desc(uint64_t bytes,
                                       D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = 0;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return desc;
}

struct ExternalTensor {
    ComPtr<ID3D12Resource> resource;
    void *allocation = nullptr;
    OrtValue *value = nullptr;
    std::vector<int64_t> shape;
    size_t bytes = 0;
};

static bool create_default_buffer(ID3D12Device *device, size_t bytes,
                                  D3D12_RESOURCE_STATES initial,
                                  ComPtr<ID3D12Resource>& out)
{
    auto heap = heap_props(D3D12_HEAP_TYPE_DEFAULT);
    auto desc = buffer_desc(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    return hr_ok(device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, initial, nullptr,
        IID_PPV_ARGS(&out)), "CreateCommittedResource(DEFAULT)");
}

static bool create_upload(ID3D12Device *device, size_t bytes,
                          ComPtr<ID3D12Resource>& out)
{
    auto heap = heap_props(D3D12_HEAP_TYPE_UPLOAD);
    auto desc = buffer_desc(bytes, D3D12_RESOURCE_FLAG_NONE);
    return hr_ok(device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&out)),
        "CreateCommittedResource(UPLOAD)");
}

static bool execute_and_wait(ID3D12Device *device, ID3D12CommandQueue *queue,
                             ID3D12GraphicsCommandList *list)
{
    if (!hr_ok(list->Close(), "command list Close"))
        return false;
    ID3D12CommandList *lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    if (!hr_ok(device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                   IID_PPV_ARGS(&fence)), "CreateFence") ||
        !hr_ok(queue->Signal(fence.Get(), 1), "queue Signal"))
        return false;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event)
        return false;
    bool ok = hr_ok(fence->SetEventOnCompletion(1, event),
                    "SetEventOnCompletion");
    if (ok)
        WaitForSingleObject(event, INFINITE);
    CloseHandle(event);
    return ok;
}

static bool upload_inputs(const Args& args, DeviceObjects& d3d,
                          std::vector<ExternalTensor *>& tensors)
{
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (!hr_ok(d3d.device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
            "CreateCommandAllocator") ||
        !hr_ok(d3d.device->CreateCommandList(0,
            D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            IID_PPV_ARGS(&list)), "CreateCommandList"))
        return false;

    std::vector<ComPtr<ID3D12Resource>> uploads;
    uploads.reserve(tensors.size());
    for (size_t index = 0; index < tensors.size(); index++) {
        ExternalTensor& tensor = *tensors[index];
        if (!create_default_buffer(d3d.device.Get(), tensor.bytes,
                                   D3D12_RESOURCE_STATE_COPY_DEST,
                                   tensor.resource))
            return false;
        ComPtr<ID3D12Resource> upload;
        if (!create_upload(d3d.device.Get(), tensor.bytes, upload))
            return false;
        void *mapped = nullptr;
        D3D12_RANGE empty{0, 0};
        if (!hr_ok(upload->Map(0, &empty, &mapped), "upload Map"))
            return false;
        std::memset(mapped, 0, tensor.bytes);

        const int64_t pixels = static_cast<int64_t>(args.width) * args.height;
        if (index == 2) {
            float *time = static_cast<float *>(mapped);
            std::fill(time, time + pixels, 0.5f);
        } else if (index == 3) {
            float *grid = static_cast<float *>(mapped);
            for (int y = 0; y < args.height; y++) {
                float gy = args.height > 1
                    ? -1.0f + 2.0f * y / (args.height - 1) : 0.0f;
                for (int x = 0; x < args.width; x++) {
                    float gx = args.width > 1
                        ? -1.0f + 2.0f * x / (args.width - 1) : 0.0f;
                    size_t p = (static_cast<size_t>(y) * args.width + x) * 2;
                    grid[p + 0] = gx;
                    grid[p + 1] = gy;
                }
            }
        }
        upload->Unmap(0, nullptr);
        list->CopyBufferRegion(tensor.resource.Get(), 0, upload.Get(), 0,
                               tensor.bytes);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = tensor.resource.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        list->ResourceBarrier(1, &barrier);
        uploads.push_back(upload);
    }
    return execute_and_wait(d3d.device.Get(), d3d.queue.Get(), list.Get());
}

static bool init_ort(const Args& args, OrtObjects& ort, DeviceObjects& d3d,
                     double& session_ms)
{
    ort.dml_module = LoadLibraryExW(args.directml_dll.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ort.dml_module) {
        std::fprintf(stderr, "cannot load DirectML DLL %s (error %lu)\n",
                     narrow(args.directml_dll).c_str(), GetLastError());
        return false;
    }
    ort.ort_module = LoadLibraryExW(args.ort_dll.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ort.ort_module) {
        std::fprintf(stderr, "cannot load ORT DLL %s (error %lu)\n",
                     narrow(args.ort_dll).c_str(), GetLastError());
        return false;
    }
    auto get_base = reinterpret_cast<OrtGetApiBaseFn>(
        GetProcAddress(ort.ort_module, "OrtGetApiBase"));
    if (!get_base || !(ort.api = get_base()->GetApi(ORT_API_VERSION))) {
        std::fputs("onnxruntime.dll does not expose C API version 24\n", stderr);
        return false;
    }

    const void *provider_api = nullptr;
    if (!ort.status(ort.api->GetExecutionProviderApi(
            "DML", ORT_API_VERSION, &provider_api),
            "GetExecutionProviderApi(DML)"))
        return false;
    ort.dml_api = static_cast<const OrtDmlApi *>(provider_api);

    std::string adapter;
    if (!create_device(args, ort, d3d, adapter))
        return false;

    auto begin = Clock::now();
    if (!ort.status(ort.api->CreateEnv(ORT_LOGGING_LEVEL_WARNING,
            "fg-ort-dml-interop", &ort.env), "CreateEnv") ||
        !ort.status(ort.api->CreateSessionOptions(&ort.options),
                    "CreateSessionOptions") ||
        !ort.status(ort.api->SetSessionExecutionMode(
            ort.options, ORT_SEQUENTIAL), "SetSessionExecutionMode") ||
        !ort.status(ort.api->DisableMemPattern(ort.options),
                    "DisableMemPattern") ||
        !ort.status(ort.api->SetSessionGraphOptimizationLevel(
            ort.options, ORT_ENABLE_ALL), "SetSessionGraphOptimizationLevel") ||
        !ort.status(ort.dml_api->SessionOptionsAppendExecutionProvider_DML1(
            ort.options, d3d.dml_device.Get(), d3d.queue.Get()),
            "SessionOptionsAppendExecutionProvider_DML1") ||
        !ort.status(ort.api->CreateSession(ort.env, args.model.c_str(),
            ort.options, &ort.session), "CreateSession") ||
        !ort.status(ort.api->CreateMemoryInfo("DML", OrtDeviceAllocator, 0,
            OrtMemTypeDefault, &ort.memory_info), "CreateMemoryInfo(DML)") ||
        !ort.status(ort.api->CreateIoBinding(ort.session, &ort.binding),
                    "CreateIoBinding"))
        return false;
    session_ms = std::chrono::duration<double, std::milli>(
        Clock::now() - begin).count();
    std::printf("adapter=%s queue=DIRECT same_device=true session_ms=%.3f\n",
                adapter.c_str(), session_ms);
    return true;
}

static bool bind_tensor(OrtObjects& ort, ExternalTensor& tensor,
                        const char *name, bool output)
{
    if (!ort.status(ort.dml_api->CreateGPUAllocationFromD3DResource(
            tensor.resource.Get(), &tensor.allocation),
            "CreateGPUAllocationFromD3DResource") ||
        !ort.status(ort.api->CreateTensorWithDataAsOrtValue(
            ort.memory_info, tensor.allocation, tensor.bytes,
            tensor.shape.data(), tensor.shape.size(),
            ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &tensor.value),
            "CreateTensorWithDataAsOrtValue"))
        return false;
    return output
        ? ort.status(ort.api->BindOutput(ort.binding, name, tensor.value),
                     "BindOutput")
        : ort.status(ort.api->BindInput(ort.binding, name, tensor.value),
                     "BindInput");
}

static void release_tensor(OrtObjects& ort, ExternalTensor& tensor)
{
    if (tensor.value)
        ort.api->ReleaseValue(tensor.value);
    if (tensor.allocation)
        ort.status(ort.dml_api->FreeGPUAllocation(tensor.allocation),
                   "FreeGPUAllocation");
    tensor.value = nullptr;
    tensor.allocation = nullptr;
}

struct TimestampProbe {
    ComPtr<ID3D12CommandAllocator> before_allocator;
    ComPtr<ID3D12CommandAllocator> after_allocator;
    ComPtr<ID3D12GraphicsCommandList> before;
    ComPtr<ID3D12GraphicsCommandList> after;
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    uint64_t fence_value = 0;
    uint64_t frequency = 0;

    ~TimestampProbe() { if (event) CloseHandle(event); }

    bool init(DeviceObjects& d3d)
    {
        D3D12_QUERY_HEAP_DESC query{};
        query.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        query.Count = 2;
        auto rb_heap = heap_props(D3D12_HEAP_TYPE_READBACK);
        auto rb_desc = buffer_desc(2 * sizeof(uint64_t),
                                   D3D12_RESOURCE_FLAG_NONE);
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return event &&
            hr_ok(d3d.queue->GetTimestampFrequency(&frequency),
                  "GetTimestampFrequency") &&
            hr_ok(d3d.device->CreateQueryHeap(&query, IID_PPV_ARGS(&heap)),
                  "CreateQueryHeap") &&
            hr_ok(d3d.device->CreateCommittedResource(&rb_heap,
                D3D12_HEAP_FLAG_NONE, &rb_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(&readback)), "Create readback") &&
            hr_ok(d3d.device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                IID_PPV_ARGS(&fence)), "Create timestamp fence") &&
            hr_ok(d3d.device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(&before_allocator)), "Create before allocator") &&
            hr_ok(d3d.device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(&after_allocator)), "Create after allocator") &&
            hr_ok(d3d.device->CreateCommandList(0,
                D3D12_COMMAND_LIST_TYPE_DIRECT, before_allocator.Get(), nullptr,
                IID_PPV_ARGS(&before)), "Create before list") &&
            hr_ok(before->Close(), "Close before list") &&
            hr_ok(d3d.device->CreateCommandList(0,
                D3D12_COMMAND_LIST_TYPE_DIRECT, after_allocator.Get(), nullptr,
                IID_PPV_ARGS(&after)), "Create after list") &&
            hr_ok(after->Close(), "Close after list");
    }

    bool begin_run(DeviceObjects& d3d)
    {
        if (!hr_ok(before_allocator->Reset(), "Reset before allocator") ||
            !hr_ok(before->Reset(before_allocator.Get(), nullptr),
                   "Reset before list"))
            return false;
        before->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        if (!hr_ok(before->Close(), "Close before timestamp"))
            return false;
        ID3D12CommandList *lists[] = {before.Get()};
        d3d.queue->ExecuteCommandLists(1, lists);
        return true;
    }

    bool end_run(DeviceObjects& d3d, double& gpu_ms)
    {
        if (!hr_ok(after_allocator->Reset(), "Reset after allocator") ||
            !hr_ok(after->Reset(after_allocator.Get(), nullptr),
                   "Reset after list"))
            return false;
        after->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        after->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                0, 2, readback.Get(), 0);
        if (!hr_ok(after->Close(), "Close after timestamp"))
            return false;
        ID3D12CommandList *lists[] = {after.Get()};
        d3d.queue->ExecuteCommandLists(1, lists);
        fence_value++;
        if (!hr_ok(d3d.queue->Signal(fence.Get(), fence_value),
                   "Signal timestamp fence") ||
            !hr_ok(fence->SetEventOnCompletion(fence_value, event),
                   "timestamp SetEventOnCompletion"))
            return false;
        WaitForSingleObject(event, INFINITE);
        uint64_t *ticks = nullptr;
        D3D12_RANGE range{0, 2 * sizeof(uint64_t)};
        if (!hr_ok(readback->Map(0, &range,
                                 reinterpret_cast<void **>(&ticks)),
                   "timestamp Map"))
            return false;
        gpu_ms = (ticks[1] - ticks[0]) * 1000.0 / frequency;
        D3D12_RANGE empty{0, 0};
        readback->Unmap(0, &empty);
        return true;
    }
};

static double percentile(std::vector<double> values, double p)
{
    std::sort(values.begin(), values.end());
    double pos = (values.size() - 1) * p / 100.0;
    size_t lo = static_cast<size_t>(std::floor(pos));
    size_t hi = static_cast<size_t>(std::ceil(pos));
    double f = pos - lo;
    return values[lo] * (1.0 - f) + values[hi] * f;
}

static void print_stats(const char *name, const std::vector<double>& samples)
{
    double mean = std::accumulate(samples.begin(), samples.end(), 0.0) /
                  samples.size();
    std::printf("%s best_ms=%.6f median_ms=%.6f p95_ms=%.6f "
                "p99_ms=%.6f mean_ms=%.6f samples=%zu\n",
                name, *std::min_element(samples.begin(), samples.end()),
                percentile(samples, 50), percentile(samples, 95),
                percentile(samples, 99), mean, samples.size());
}

} // namespace

int wmain(int argc, wchar_t **argv)
{
    Args args;
    if (!parse_args(argc, argv, args)) {
        usage();
        return 2;
    }
    if (!std::filesystem::is_regular_file(args.ort_dll) ||
        !std::filesystem::is_regular_file(args.directml_dll) ||
        !std::filesystem::is_regular_file(args.model)) {
        std::fputs("one or more input paths do not exist\n", stderr);
        return 2;
    }

    OrtObjects ort;
    DeviceObjects d3d;
    double session_ms = 0.0;
    if (!init_ort(args, ort, d3d, session_ms))
        return 1;

    const int64_t h = args.height, w = args.width;
    ExternalTensor img0{{}, nullptr, nullptr, {1, 3, h, w},
                        static_cast<size_t>(3 * h * w * 4)};
    ExternalTensor img1 = img0;
    ExternalTensor time{{}, nullptr, nullptr, {1, 1, h, w},
                        static_cast<size_t>(h * w * 4)};
    ExternalTensor grid{{}, nullptr, nullptr, {1, h, w, 2},
                        static_cast<size_t>(2 * h * w * 4)};
    ExternalTensor output = img0;
    std::vector<ExternalTensor *> tensors = {
        &img0, &img1, &time, &grid, &output,
    };
    if (!upload_inputs(args, d3d, tensors) ||
        !bind_tensor(ort, img0, "img0", false) ||
        !bind_tensor(ort, img1, "img1", false) ||
        !bind_tensor(ort, time, "timestep", false) ||
        !bind_tensor(ort, grid, "base_grid", false) ||
        !bind_tensor(ort, output, "output", true)) {
        for (auto *tensor : tensors) release_tensor(ort, *tensor);
        return 1;
    }

    // Inputs were uploaded on the same queue and are already ordered, but the
    // call also verifies that ORT accepts these external DML allocations.
    if (!ort.status(ort.api->SynchronizeBoundInputs(ort.binding),
                    "SynchronizeBoundInputs")) {
        for (auto *tensor : tensors) release_tensor(ort, *tensor);
        return 1;
    }

    for (int i = 0; i < args.warmup; i++) {
        if (!ort.status(ort.api->RunWithBinding(
                ort.session, nullptr, ort.binding), "RunWithBinding(warmup)")) {
            for (auto *tensor : tensors) release_tensor(ort, *tensor);
            return 1;
        }
    }
    // One explicit synchronization drains warmup work. Timed runs then use a
    // D3D12 timestamp and fence on the same queue, with no CPU copy and no ORT
    // output synchronization call.
    if (!ort.status(ort.api->SynchronizeBoundOutputs(ort.binding),
                    "SynchronizeBoundOutputs(warmup)")) {
        for (auto *tensor : tensors) release_tensor(ort, *tensor);
        return 1;
    }

    TimestampProbe probe;
    if (!probe.init(d3d)) {
        for (auto *tensor : tensors) release_tensor(ort, *tensor);
        return 1;
    }
    std::vector<double> gpu_samples, cpu_samples;
    gpu_samples.reserve(args.runs);
    cpu_samples.reserve(args.runs);
    for (int i = 0; i < args.runs; i++) {
        if (!probe.begin_run(d3d))
            return 1;
        auto start = Clock::now();
        if (!ort.status(ort.api->RunWithBinding(
                ort.session, nullptr, ort.binding), "RunWithBinding"))
            return 1;
        double gpu_ms = 0.0;
        if (!probe.end_run(d3d, gpu_ms))
            return 1;
        double cpu_ms = std::chrono::duration<double, std::milli>(
            Clock::now() - start).count();
        gpu_samples.push_back(gpu_ms);
        cpu_samples.push_back(cpu_ms);
    }

    size_t io_bytes = 0;
    for (auto *tensor : tensors) io_bytes += tensor->bytes;
    std::printf("shape=1x3x%dx%d bound_io_mib=%.3f external_resources=5 "
                "cpu_copies_per_run=0 explicit_output_sync_per_run=0\n",
                args.height, args.width, io_bytes / 1048576.0);
    print_stats("gpu_same_queue", gpu_samples);
    print_stats("cpu_submit_plus_fence", cpu_samples);

    // Throughput mode keeps the queue occupied and waits only once. This is
    // the complement to the latency samples above, which deliberately put a
    // fence between frames and therefore expose idle/power-state penalties.
    if (!probe.begin_run(d3d))
        return 1;
    auto throughput_start = Clock::now();
    for (int i = 0; i < args.runs; i++) {
        if (!ort.status(ort.api->RunWithBinding(
                ort.session, nullptr, ort.binding),
                "RunWithBinding(throughput)"))
            return 1;
    }
    auto submit_end = Clock::now();
    double throughput_gpu_ms = 0.0;
    if (!probe.end_run(d3d, throughput_gpu_ms))
        return 1;
    double throughput_total_ms = std::chrono::duration<double, std::milli>(
        Clock::now() - throughput_start).count();
    double submit_ms = std::chrono::duration<double, std::milli>(
        submit_end - throughput_start).count();
    std::printf("sustained gpu_ms_per_run=%.6f cpu_submit_ms_per_run=%.6f "
                "cpu_submit_plus_fence_ms_per_run=%.6f runs=%d\n",
                throughput_gpu_ms / args.runs, submit_ms / args.runs,
                throughput_total_ms / args.runs, args.runs);

    for (auto *tensor : tensors)
        release_tensor(ort, *tensor);
    return 0;
}
