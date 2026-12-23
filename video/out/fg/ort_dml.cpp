/*
 * Frame generation: ONNX Runtime DirectML research backend.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define DML_TARGET_VERSION 0x6400

#include <windows.h>
#include <d3d12.h>
#include <DirectML.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <new>
#include <string>
#include <vector>

#include <onnxruntime_c_api.h>
#include <dml_provider_factory.h>

#include <libplacebo/d3d12.h>

extern "C" {
#include "ort_dml.h"
#include "ops.h"
}

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

static constexpr int TIMING_SLOTS = 16;

using OrtGetApiBaseFn = const OrtApiBase *(ORT_API_CALL *)(void);
using DMLCreateDevice1Fn = HRESULT (WINAPI *)(
    ID3D12Device *, DML_CREATE_DEVICE_FLAGS, DML_FEATURE_LEVEL, REFIID, void **);

struct ort_tensor {
    pl_buf buf = nullptr;
    ID3D12Resource *resource = nullptr; // borrowed from pl_buf
    void *allocation = nullptr;
    OrtValue *value = nullptr;
    std::vector<int64_t> shape;
    size_t bytes = 0;
};

struct timing_slot {
    uint64_t serial = 0;
    bool pending = false;
};

struct fg_ort {
    fg_ops *ops = nullptr;
    pl_d3d12 d3d12 = nullptr;
    HMODULE ort_module = nullptr;
    HMODULE dml_module = nullptr;
    const OrtApi *api = nullptr;
    const OrtDmlApi *dml_api = nullptr;
    OrtEnv *env = nullptr;
    OrtSessionOptions *options = nullptr;
    OrtSession *session = nullptr;
    OrtMemoryInfo *memory_info = nullptr;
    OrtIoBinding *binding = nullptr;
    ComPtr<IDMLDevice> dml_device;

    ort_tensor inputs[2];
    ort_tensor timestep;
    ort_tensor grid;
    ort_tensor output;

    ComPtr<ID3D12QueryHeap> query_heap;
    ComPtr<ID3D12Resource> query_readback;
    ComPtr<ID3D12Fence> timing_fence;
    uint64_t *query_map = nullptr;
    uint64_t timestamp_frequency = 0;
    uint64_t next_serial = 1;
    std::array<timing_slot, TIMING_SLOTS> timing{};
};

static std::wstring widen(const char *value)
{
    if (!value || !value[0])
        return {};
    int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1,
                                   nullptr, 0);
    if (size <= 0)
        return {};
    std::wstring out(size, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1,
                             out.data(), size))
        return {};
    out.resize(size - 1);
    return out;
}

static bool ort_status(fg_ort *ort, OrtStatus *status, const char *what)
{
    if (!status)
        return true;
    MP_ERR(ort->ops, "frame generation ORT: %s failed: %s\n", what,
           ort->api->GetErrorMessage(status));
    ort->api->ReleaseStatus(status);
    return false;
}

static bool hr_status(fg_ort *ort, HRESULT hr, const char *what)
{
    if (SUCCEEDED(hr))
        return true;
    MP_ERR(ort->ops, "frame generation ORT: %s failed: HRESULT 0x%08lx\n",
           what, static_cast<unsigned long>(hr));
    return false;
}

static D3D12_HEAP_PROPERTIES readback_heap()
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    return heap;
}

static D3D12_RESOURCE_DESC buffer_desc(uint64_t bytes)
{
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return desc;
}

static bool init_timing(fg_ort *ort)
{
    D3D12_QUERY_HEAP_DESC query{};
    query.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    query.Count = TIMING_SLOTS * 2;
    auto heap = readback_heap();
    auto desc = buffer_desc(TIMING_SLOTS * 2 * sizeof(uint64_t));
    if (!hr_status(ort, ort->d3d12->queue->GetTimestampFrequency(
            &ort->timestamp_frequency), "GetTimestampFrequency") ||
        !hr_status(ort, ort->d3d12->device->CreateQueryHeap(
            &query, IID_PPV_ARGS(&ort->query_heap)), "CreateQueryHeap") ||
        !hr_status(ort, ort->d3d12->device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&ort->query_readback)), "Create timestamp readback") ||
        !hr_status(ort, ort->d3d12->device->CreateFence(
            0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ort->timing_fence)),
            "Create timing fence"))
        return false;

    D3D12_RANGE range{0, TIMING_SLOTS * 2 * sizeof(uint64_t)};
    return hr_status(ort, ort->query_readback->Map(
        0, &range, reinterpret_cast<void **>(&ort->query_map)),
        "Map timestamp readback");
}

static bool check_shape(fg_ort *ort, bool output, size_t index,
                        const std::vector<int64_t>& expected)
{
    OrtTypeInfo *type = nullptr;
    OrtStatus *status = output
        ? ort->api->SessionGetOutputTypeInfo(ort->session, index, &type)
        : ort->api->SessionGetInputTypeInfo(ort->session, index, &type);
    if (!ort_status(ort, status, output ? "SessionGetOutputTypeInfo"
                                       : "SessionGetInputTypeInfo"))
        return false;

    const OrtTensorTypeAndShapeInfo *tensor = nullptr;
    ONNXTensorElementDataType elem = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    size_t dims = 0;
    std::vector<int64_t> actual;
    bool ok = ort_status(ort, ort->api->CastTypeInfoToTensorInfo(
                             type, &tensor), "CastTypeInfoToTensorInfo") &&
              tensor &&
              ort_status(ort, ort->api->GetTensorElementType(
                             tensor, &elem), "GetTensorElementType") &&
              ort_status(ort, ort->api->GetDimensionsCount(
                             tensor, &dims), "GetDimensionsCount");
    if (ok) {
        actual.resize(dims);
        ok = ort_status(ort, ort->api->GetDimensions(
                            tensor, actual.data(), actual.size()),
                        "GetDimensions");
    }
    ort->api->ReleaseTypeInfo(type);
    if (!ok)
        return false;
    if (elem != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || actual != expected) {
        MP_ERR(ort->ops, "frame generation ORT: model %s %zu has an "
               "unexpected dtype or shape; this backend requires the fixed "
               "%dx%d FP32 export\n", output ? "output" : "input", index,
               static_cast<int>(expected[expected.size() - 1]),
               static_cast<int>(expected[expected.size() - 2]));
        return false;
    }
    return true;
}

static bool validate_model_shapes(fg_ort *ort, int width, int height)
{
    size_t inputs = 0, outputs = 0;
    if (!ort_status(ort, ort->api->SessionGetInputCount(
            ort->session, &inputs), "SessionGetInputCount") ||
        !ort_status(ort, ort->api->SessionGetOutputCount(
            ort->session, &outputs), "SessionGetOutputCount"))
        return false;
    if (inputs != 4 || outputs != 1) {
        MP_ERR(ort->ops, "frame generation ORT: expected 4 inputs and 1 "
               "output, model has %zu and %zu\n", inputs, outputs);
        return false;
    }
    std::vector<int64_t> image{1, 3, height, width};
    std::vector<int64_t> time{1, 1, height, width};
    std::vector<int64_t> grid{1, height, width, 2};
    return check_shape(ort, false, 0, image) &&
           check_shape(ort, false, 1, image) &&
           check_shape(ort, false, 2, time) &&
           check_shape(ort, false, 3, grid) &&
           check_shape(ort, true, 0, image);
}

static bool wrap_tensor(fg_ort *ort, ort_tensor& dst,
                        fg_tensor_buf *src, std::vector<int64_t> shape)
{
    dst.buf = src->buf;
    dst.resource = pl_d3d12_buf_unwrap(ort->ops->gpu, src->buf);
    dst.shape = std::move(shape);
    dst.bytes = static_cast<size_t>(src->w) * src->h * src->c * sizeof(float);
    if (!dst.resource) {
        MP_ERR(ort->ops, "frame generation ORT: tensor is not a native "
               "D3D12 buffer\n");
        return false;
    }
    return ort_status(ort,
        ort->dml_api->CreateGPUAllocationFromD3DResource(
            dst.resource, &dst.allocation),
        "CreateGPUAllocationFromD3DResource") &&
        ort_status(ort, ort->api->CreateTensorWithDataAsOrtValue(
            ort->memory_info, dst.allocation, dst.bytes,
            dst.shape.data(), dst.shape.size(),
            ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &dst.value),
            "CreateTensorWithDataAsOrtValue");
}

static void release_tensor(fg_ort *ort, ort_tensor& tensor)
{
    if (tensor.value)
        ort->api->ReleaseValue(tensor.value);
    if (tensor.allocation)
        ort_status(ort, ort->dml_api->FreeGPUAllocation(tensor.allocation),
                   "FreeGPUAllocation");
    tensor.value = nullptr;
    tensor.allocation = nullptr;
    tensor.resource = nullptr;
    tensor.buf = nullptr;
}

struct timestamp_record {
    fg_ort *ort;
    int slot;
    bool end;
};

static bool record_timestamp(void *priv, ID3D12GraphicsCommandList *cmd,
                             ID3D12Resource *const *resources,
                             ID3D12DescriptorHeap *descriptor_heap,
                             D3D12_CPU_DESCRIPTOR_HANDLE cpu_descriptors,
                             D3D12_GPU_DESCRIPTOR_HANDLE gpu_descriptors)
{
    auto *record = static_cast<timestamp_record *>(priv);
    UINT index = static_cast<UINT>(record->slot * 2 + record->end);
    cmd->EndQuery(record->ort->query_heap.Get(),
                  D3D12_QUERY_TYPE_TIMESTAMP, index);
    if (record->end) {
        cmd->ResolveQueryData(record->ort->query_heap.Get(),
            D3D12_QUERY_TYPE_TIMESTAMP, record->slot * 2, 2,
            record->ort->query_readback.Get(),
            record->slot * 2 * sizeof(uint64_t));
    }
    return true;
}

static bool record_nop(void *priv, ID3D12GraphicsCommandList *cmd,
                       ID3D12Resource *const *resources,
                       ID3D12DescriptorHeap *descriptor_heap,
                       D3D12_CPU_DESCRIPTOR_HANDLE cpu_descriptors,
                       D3D12_GPU_DESCRIPTOR_HANDLE gpu_descriptors)
{
    return true;
}

static int acquire_timing_slot(fg_ort *ort)
{
    for (int i = 0; i < TIMING_SLOTS; i++) {
        if (!ort->timing[i].pending)
            return i;
    }
    return -1;
}

static void collect_timing(fg_ort *ort, uint64_t *gpu_ns,
                           unsigned *gpu_samples)
{
    *gpu_ns = 0;
    *gpu_samples = 0;
    uint64_t done = ort->timing_fence->GetCompletedValue();
    for (int i = 0; i < TIMING_SLOTS; i++) {
        timing_slot& slot = ort->timing[i];
        if (!slot.pending || slot.serial > done)
            continue;
        uint64_t begin = ort->query_map[i * 2 + 0];
        uint64_t end = ort->query_map[i * 2 + 1];
        if (end >= begin && ort->timestamp_frequency) {
            long double ns = static_cast<long double>(end - begin) * 1.0e9L /
                             ort->timestamp_frequency;
            *gpu_ns += static_cast<uint64_t>(ns);
            (*gpu_samples)++;
        }
        slot.pending = false;
    }
}

static bool bind_inputs(fg_ort *ort, const fg_tensor_buf *img0,
                        const fg_tensor_buf *img1)
{
    ort_tensor *a = img0->buf == ort->inputs[0].buf ? &ort->inputs[0]
                  : img0->buf == ort->inputs[1].buf ? &ort->inputs[1] : nullptr;
    ort_tensor *b = img1->buf == ort->inputs[0].buf ? &ort->inputs[0]
                  : img1->buf == ort->inputs[1].buf ? &ort->inputs[1] : nullptr;
    if (!a || !b)
        return false;
    ort->api->ClearBoundInputs(ort->binding);
    return ort_status(ort, ort->api->BindInput(
               ort->binding, "img0", a->value), "BindInput(img0)") &&
           ort_status(ort, ort->api->BindInput(
               ort->binding, "img1", b->value), "BindInput(img1)") &&
           ort_status(ort, ort->api->BindInput(
               ort->binding, "timestep", ort->timestep.value),
               "BindInput(timestep)") &&
           ort_status(ort, ort->api->BindInput(
               ort->binding, "base_grid", ort->grid.value),
               "BindInput(base_grid)");
}

static void close_ort(fg_ort *ort)
{
    if (!ort)
        return;
    if (ort->ops && ort->d3d12)
        pl_gpu_finish(ort->ops->gpu);
    if (ort->query_map && ort->query_readback)
        ort->query_readback->Unmap(0, nullptr);
    ort->query_map = nullptr;
    if (ort->api) {
        if (ort->binding) ort->api->ReleaseIoBinding(ort->binding);
        ort->binding = nullptr;
        release_tensor(ort, ort->inputs[0]);
        release_tensor(ort, ort->inputs[1]);
        release_tensor(ort, ort->timestep);
        release_tensor(ort, ort->grid);
        release_tensor(ort, ort->output);
        if (ort->memory_info) ort->api->ReleaseMemoryInfo(ort->memory_info);
        if (ort->session) ort->api->ReleaseSession(ort->session);
        if (ort->options) ort->api->ReleaseSessionOptions(ort->options);
        if (ort->env) ort->api->ReleaseEnv(ort->env);
    }
    ort->memory_info = nullptr;
    ort->session = nullptr;
    ort->options = nullptr;
    ort->env = nullptr;
    ort->timing_fence.Reset();
    ort->query_readback.Reset();
    ort->query_heap.Reset();
    ort->dml_device.Reset();
    if (ort->ort_module) FreeLibrary(ort->ort_module);
    if (ort->dml_module) FreeLibrary(ort->dml_module);
    ort->ort_module = nullptr;
    ort->dml_module = nullptr;
}

extern "C" struct fg_ort *fg_ort_create(
    struct fg_ops *ops, const char *runtime_dir, const char *model_path,
    int width, int height, struct fg_tensor_buf *input0,
    struct fg_tensor_buf *input1,
    struct fg_tensor_buf *timestep, struct fg_tensor_buf *base_grid,
    struct fg_tensor_buf *output)
{
    auto *ort = new (std::nothrow) fg_ort;
    if (!ort)
        return nullptr;
    ort->ops = ops;
    ort->d3d12 = pl_d3d12_get(ops->gpu);
    auto fail = [&]() -> fg_ort * {
        close_ort(ort);
        delete ort;
        return nullptr;
    };
    if (!ort->d3d12 || !runtime_dir || !runtime_dir[0] ||
        !model_path || !model_path[0]) {
        MP_ERR(ops, "frame generation ORT requires D3D12, an ONNX model and "
                    "--frame-gen-ort-runtime=<unpacked runtime directory>\n");
        return fail();
    }

    std::wstring runtime = widen(runtime_dir);
    std::wstring model = widen(model_path);
    if (runtime.empty() || model.empty()) {
        MP_ERR(ops, "frame generation ORT: paths are not valid UTF-8\n");
        return fail();
    }
    // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR requires a fully qualified path.
    std::error_code path_error;
    std::filesystem::path root =
        std::filesystem::absolute(std::filesystem::path(runtime), path_error);
    if (path_error) {
        MP_ERR(ops, "frame generation ORT: cannot resolve %s\n", runtime_dir);
        return fail();
    }
    std::wstring dml_path = (root / L"DirectML.dll").wstring();
    std::wstring ort_path = (root / L"onnxruntime.dll").wstring();
    ort->dml_module = LoadLibraryExW(dml_path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    ort->ort_module = LoadLibraryExW(ort_path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ort->dml_module || !ort->ort_module) {
        MP_ERR(ops, "frame generation ORT: cannot load DirectML.dll and "
                    "onnxruntime.dll from %s (Win32 error %lu)\n",
               runtime_dir, GetLastError());
        return fail();
    }

    auto get_base = reinterpret_cast<OrtGetApiBaseFn>(
        GetProcAddress(ort->ort_module, "OrtGetApiBase"));
    auto create_dml = reinterpret_cast<DMLCreateDevice1Fn>(
        GetProcAddress(ort->dml_module, "DMLCreateDevice1"));
    if (!get_base || !(ort->api = get_base()->GetApi(ORT_API_VERSION)) ||
        !create_dml) {
        MP_ERR(ops, "frame generation ORT: runtime lacks C API 24 or "
                    "DMLCreateDevice1\n");
        return fail();
    }
    const void *provider = nullptr;
    if (!ort_status(ort, ort->api->GetExecutionProviderApi(
            "DML", ORT_API_VERSION, &provider),
            "GetExecutionProviderApi(DML)"))
        return fail();
    ort->dml_api = static_cast<const OrtDmlApi *>(provider);
    if (!hr_status(ort, create_dml(ort->d3d12->device,
            DML_CREATE_DEVICE_FLAG_NONE, DML_FEATURE_LEVEL_1_0,
            IID_PPV_ARGS(&ort->dml_device)), "DMLCreateDevice1"))
        return fail();

    auto begin = Clock::now();
    if (!ort_status(ort, ort->api->CreateEnv(ORT_LOGGING_LEVEL_WARNING,
            "mpv-rife-ort-dml", &ort->env), "CreateEnv") ||
        !ort_status(ort, ort->api->CreateSessionOptions(&ort->options),
                    "CreateSessionOptions") ||
        !ort_status(ort, ort->api->SetSessionExecutionMode(
            ort->options, ORT_SEQUENTIAL), "SetSessionExecutionMode") ||
        !ort_status(ort, ort->api->DisableMemPattern(ort->options),
                    "DisableMemPattern") ||
        !ort_status(ort, ort->api->SetSessionGraphOptimizationLevel(
            ort->options, ORT_ENABLE_ALL), "SetSessionGraphOptimizationLevel") ||
        !ort_status(ort, ort->api->AddSessionConfigEntry(
            ort->options, "session.disable_cpu_ep_fallback", "1"),
            "disable CPU fallback") ||
        !ort_status(ort,
            ort->dml_api->SessionOptionsAppendExecutionProvider_DML1(
                ort->options, ort->dml_device.Get(), ort->d3d12->queue),
            "SessionOptionsAppendExecutionProvider_DML1") ||
        !ort_status(ort, ort->api->CreateSession(
            ort->env, model.c_str(), ort->options, &ort->session),
            "CreateSession") ||
        !validate_model_shapes(ort, width, height) ||
        !ort_status(ort, ort->api->CreateMemoryInfo(
            "DML", OrtDeviceAllocator, 0, OrtMemTypeDefault,
            &ort->memory_info), "CreateMemoryInfo(DML)") ||
        !ort_status(ort, ort->api->CreateIoBinding(
            ort->session, &ort->binding), "CreateIoBinding"))
        return fail();

    std::vector<int64_t> image{1, 3, height, width};
    std::vector<int64_t> time{1, 1, height, width};
    std::vector<int64_t> grid{1, height, width, 2};
    if (!wrap_tensor(ort, ort->inputs[0], input0, image) ||
        !wrap_tensor(ort, ort->inputs[1], input1, image) ||
        !wrap_tensor(ort, ort->timestep, timestep, time) ||
        !wrap_tensor(ort, ort->grid, base_grid, grid) ||
        !wrap_tensor(ort, ort->output, output, image) ||
        !ort_status(ort, ort->api->BindOutput(
            ort->binding, "output", ort->output.value), "BindOutput") ||
        !init_timing(ort))
        return fail();

    double init_ms = std::chrono::duration<double, std::milli>(
        Clock::now() - begin).count();
    MP_INFO(ops, "frame generation backend: ORT DirectML FP32, fixed "
                 "%dx%d, same D3D12 device/DIRECT queue, external buffers, "
                 "CPU fallback disabled (init %.1f ms)\n",
            width, height, init_ms);
    return ort;
}

extern "C" bool fg_ort_run(struct fg_ort *ort,
                            const struct fg_tensor_buf *img0,
                            const struct fg_tensor_buf *img1,
                            uint64_t *gpu_ns, unsigned *gpu_samples)
{
    if (!ort || !img0 || !img1 || !gpu_ns || !gpu_samples)
        return false;
    collect_timing(ort, gpu_ns, gpu_samples);
    if (!bind_inputs(ort, img0, img1)) {
        MP_ERR(ort->ops, "frame generation ORT: input cache supplied an "
                         "unknown D3D12 buffer\n");
        return false;
    }

    int slot = acquire_timing_slot(ort);
    timestamp_record start{ort, slot, false};
    std::array<pl_d3d12_buf_access, 5> accesses{{
        {img0->buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
        {img1->buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
        {ort->timestep.buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
        {ort->grid.buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
        {ort->output.buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
    }};
    const pl_d3d12_record_params start_params{
        .buffers = accesses.data(),
        .num_buffers = static_cast<int>(accesses.size()),
        .callback = slot >= 0 ? record_timestamp : record_nop,
        .priv = slot >= 0 ? static_cast<void *>(&start) : nullptr,
    };
    if (!pl_d3d12_record_bufs(ort->ops->gpu, &start_params))
        return false;
    pl_gpu_flush(ort->ops->gpu);

    if (!ort_status(ort, ort->api->RunWithBinding(
            ort->session, nullptr, ort->binding), "RunWithBinding"))
        return false;

    if (slot >= 0) {
        timestamp_record end{ort, slot, true};
        const pl_d3d12_record_params end_params{
            .callback = record_timestamp,
            .priv = &end,
        };
        if (!pl_d3d12_record_bufs(ort->ops->gpu, &end_params))
            return false;
        pl_gpu_flush(ort->ops->gpu);
        uint64_t serial = ort->next_serial++;
        if (!hr_status(ort, ort->d3d12->queue->Signal(
                ort->timing_fence.Get(), serial), "timing queue Signal"))
            return false;
        ort->timing[slot] = {serial, true};
    }
    return true;
}

extern "C" void fg_ort_destroy(struct fg_ort **p_ort)
{
    fg_ort *ort = p_ort ? *p_ort : nullptr;
    if (!ort)
        return;
    close_ort(ort);
    delete ort;
    *p_ort = nullptr;
}
