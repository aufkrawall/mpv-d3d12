/*
 * Isolated FidelityFX frame-generation capability and video-adaptation probe.
 *
 * This tool deliberately loads AMD's official signed SDK DLLs at runtime. It
 * does not install them and does not add their directory to the system PATH.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include <ffx_api.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_framegeneration.h>

using Microsoft::WRL::ComPtr;

namespace {

struct sdk_api {
    HMODULE loader = nullptr;
    DLL_DIRECTORY_COOKIE directory = nullptr;
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
};

static std::wstring widen(const char *value);

struct fixture_data {
    uint32_t width = 0;
    uint32_t height = 0;
    float timestep = 0.0f;
    float scale = 0.0f;
    uint32_t flow_div = 0;
    std::vector<float> img0;
    std::vector<float> img1;
    std::vector<float> expected;
};

static bool load_fixture(const char *path, fixture_data& fixture)
{
    std::ifstream stream(std::filesystem::path(widen(path)),
                         std::ios::binary);
    char magic[8]{};
    if (!stream.read(magic, sizeof(magic)) ||
        std::memcmp(magic, "FGFIX002", sizeof(magic)) != 0 ||
        !stream.read(reinterpret_cast<char *>(&fixture.width),
                     sizeof(fixture.width)) ||
        !stream.read(reinterpret_cast<char *>(&fixture.height),
                     sizeof(fixture.height)) ||
        !stream.read(reinterpret_cast<char *>(&fixture.timestep),
                     sizeof(fixture.timestep)) ||
        !stream.read(reinterpret_cast<char *>(&fixture.scale),
                     sizeof(fixture.scale)) ||
        !stream.read(reinterpret_cast<char *>(&fixture.flow_div),
                     sizeof(fixture.flow_div))) {
        std::fprintf(stderr, "invalid or truncated FGFIX002 fixture\n");
        return false;
    }
    if (!fixture.width || !fixture.height || fixture.width > 16384 ||
        fixture.height > 16384 || std::fabs(fixture.timestep - 0.5f) > 1e-6f) {
        std::fprintf(stderr,
                     "FFX fixture must be non-empty and use timestep 0.5\n");
        return false;
    }
    const uint64_t count64 = static_cast<uint64_t>(fixture.width) *
                             fixture.height * 3;
    if (count64 > std::numeric_limits<size_t>::max() / sizeof(float)) {
        std::fprintf(stderr, "fixture dimensions overflow host memory\n");
        return false;
    }
    const size_t count = static_cast<size_t>(count64);
    fixture.img0.resize(count);
    fixture.img1.resize(count);
    fixture.expected.resize(count);
    for (auto *values : {&fixture.img0, &fixture.img1, &fixture.expected}) {
        if (!stream.read(reinterpret_cast<char *>(values->data()),
                         static_cast<std::streamsize>(count * sizeof(float)))) {
            std::fprintf(stderr, "truncated fixture tensor data\n");
            return false;
        }
    }
    char trailing = 0;
    if (stream.read(&trailing, 1)) {
        std::fprintf(stderr, "fixture has unexpected trailing data\n");
        return false;
    }
    return true;
}

static std::wstring widen(const char *value)
{
    if (!value || !value[0])
        return {};
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1,
                                    nullptr, 0);
    if (count <= 0)
        return {};
    std::wstring result(static_cast<size_t>(count), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1,
                             result.data(), count))
        return {};
    result.resize(result.size() - 1);
    return result;
}

static void close_sdk(sdk_api& sdk)
{
    if (sdk.loader)
        FreeLibrary(sdk.loader);
    if (sdk.directory)
        RemoveDllDirectory(sdk.directory);
    sdk = {};
}

static bool load_sdk(const char *directory, sdk_api& sdk)
{
    std::wstring root = widen(directory);
    if (root.empty()) {
        std::fprintf(stderr, "invalid UTF-8 SDK directory\n");
        return false;
    }
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 |
                             LOAD_LIBRARY_SEARCH_USER_DIRS |
                             LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    sdk.directory = AddDllDirectory(root.c_str());
    std::filesystem::path path(root);
    // Load the effect DLL itself. The tiny compatibility loader intentionally
    // searches an application deployment layout that this isolated probe does
    // not create; the signed effect DLL exports the same five-function ABI.
    path /= L"amd_fidelityfx_framegeneration_dx12.dll";
    sdk.loader = LoadLibraryExW(path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32 |
        LOAD_LIBRARY_SEARCH_USER_DIRS);
    if (!sdk.loader) {
        std::fprintf(stderr, "cannot load FidelityFX SDK (Win32 %lu)\n",
                     GetLastError());
        close_sdk(sdk);
        return false;
    }
#define LOAD(name, field)                                                    \
    sdk.field = reinterpret_cast<decltype(sdk.field)>(                       \
        GetProcAddress(sdk.loader, name));                                   \
    if (!sdk.field) {                                                        \
        std::fprintf(stderr, "FidelityFX module lacks %s\n", name);         \
        close_sdk(sdk);                                                      \
        return false;                                                        \
    }
    LOAD("ffxCreateContext", create)
    LOAD("ffxDestroyContext", destroy)
    LOAD("ffxConfigure", configure)
    LOAD("ffxQuery", query)
    LOAD("ffxDispatch", dispatch)
#undef LOAD
    return true;
}

static bool create_device(bool warp, ComPtr<ID3D12Device>& device,
                          ComPtr<ID3D12CommandQueue>& queue)
{
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
        return false;
    ComPtr<IDXGIAdapter1> adapter;
    if (warp) {
        if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))))
            return false;
    } else {
        for (UINT index = 0;; index++) {
            ComPtr<IDXGIAdapter1> candidate;
            if (factory->EnumAdapterByGpuPreference(
                    index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                    IID_PPV_ARGS(&candidate)) == DXGI_ERROR_NOT_FOUND)
                break;
            DXGI_ADAPTER_DESC1 desc{};
            candidate->GetDesc1(&desc);
            if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                SUCCEEDED(D3D12CreateDevice(candidate.Get(),
                    D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), nullptr))) {
                adapter = candidate;
                break;
            }
        }
        if (!adapter)
            return false;
    }
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                                 IID_PPV_ARGS(&device))))
        return false;
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    return SUCCEEDED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
}

static void print_adapter(ID3D12Device *device)
{
    LUID luid = device->GetAdapterLuid();
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)))) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        std::wprintf(L"device: %ls\n", desc.Description);
    }
}

static bool query_versions(sdk_api& sdk, ID3D12Device *device)
{
    uint64_t count = 0;
    ffxQueryDescGetVersions query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    query.device = device;
    query.outputCount = &count;
    ffxReturnCode_t result = sdk.query(nullptr, &query.header);
    if (result != FFX_API_RETURN_OK || !count) {
        std::fprintf(stderr, "version query failed: %u (count %llu)\n",
                     result, static_cast<unsigned long long>(count));
        return false;
    }
    std::vector<uint64_t> ids(static_cast<size_t>(count));
    std::vector<const char *> names(static_cast<size_t>(count));
    query.versionIds = ids.data();
    query.versionNames = names.data();
    result = sdk.query(nullptr, &query.header);
    if (result != FFX_API_RETURN_OK) {
        std::fprintf(stderr, "version enumeration failed: %u\n", result);
        return false;
    }
    std::printf("frame-generation providers: %llu\n",
                static_cast<unsigned long long>(count));
    for (uint64_t i = 0; i < count; i++) {
        std::printf("  0x%016llx  %s\n",
                    static_cast<unsigned long long>(ids[static_cast<size_t>(i)]),
                    names[static_cast<size_t>(i)] ? names[static_cast<size_t>(i)]
                                                  : "<unnamed>");
    }
    return true;
}

static const char *return_code_name(ffxReturnCode_t code)
{
    switch (code) {
    case FFX_API_RETURN_OK: return "ok";
    case FFX_API_RETURN_ERROR: return "error";
    case FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE: return "unknown-desc-type";
    case FFX_API_RETURN_ERROR_RUNTIME_ERROR: return "runtime-error";
    case FFX_API_RETURN_NO_PROVIDER: return "no-provider";
    case FFX_API_RETURN_ERROR_MEMORY: return "out-of-memory";
    case FFX_API_RETURN_ERROR_PARAMETER: return "invalid-parameter";
    case FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE:
        return "provider-does-not-support-desc-type";
    default: return "unknown";
    }
}

static void ffx_message(uint32_t type, const wchar_t *message)
{
    std::fwprintf(stderr, L"FFX %ls: %ls\n",
                  type == FFX_API_MESSAGE_TYPE_ERROR ? L"error" : L"warning",
                  message ? message : L"<empty>");
}

static void enable_ffx_debug(sdk_api& sdk)
{
    ffxConfigureDescGlobalDebug debug{};
    debug.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
    debug.effectId = FFX_API_EFFECT_ID_FRAMEGENERATION;
    debug.fpMessage = ffx_message;
    debug.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
    const ffxReturnCode_t result = sdk.configure(nullptr, &debug.header);
    if (result != FFX_API_RETURN_OK)
        std::fprintf(stderr, "cannot enable FFX debug checking: %u (%s)\n",
                     result, return_code_name(result));
}

static bool create_texture(ID3D12Device *device, uint32_t width,
                           uint32_t height, DXGI_FORMAT format,
                           D3D12_RESOURCE_FLAGS flags,
                           D3D12_RESOURCE_STATES initial_state,
                           ComPtr<ID3D12Resource>& resource)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = flags;
    return SUCCEEDED(device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, initial_state, nullptr,
        IID_PPV_ARGS(&resource)));
}

static bool create_readback_buffer(ID3D12Device *device, uint64_t size,
                                   ComPtr<ID3D12Resource>& resource)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&resource)));
}

static bool create_upload_buffer(ID3D12Device *device, uint64_t size,
                                 ComPtr<ID3D12Resource>& resource)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(&resource)));
}

static uint16_t float_to_half(float value)
{
    const uint32_t bits = std::bit_cast<uint32_t>(value);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    int exponent = static_cast<int>((bits >> 23) & 0xffu) - 127 + 15;
    uint32_t mantissa = bits & 0x7fffffu;
    if (exponent <= 0) {
        if (exponent < -10)
            return static_cast<uint16_t>(sign);
        mantissa = (mantissa | 0x800000u) >> (1 - exponent);
        // Round to nearest, ties to even.
        mantissa += 0xfffu + ((mantissa >> 13) & 1u);
        return static_cast<uint16_t>(sign | (mantissa >> 13));
    }
    if (exponent >= 31) {
        if (((bits >> 23) & 0xffu) == 0xffu && mantissa)
            return static_cast<uint16_t>(sign | 0x7e00u);
        return static_cast<uint16_t>(sign | 0x7c00u);
    }
    mantissa += 0xfffu + ((mantissa >> 13) & 1u);
    if (mantissa & 0x800000u) {
        mantissa = 0;
        exponent++;
        if (exponent >= 31)
            return static_cast<uint16_t>(sign | 0x7c00u);
    }
    return static_cast<uint16_t>(sign |
        (static_cast<uint32_t>(exponent) << 10) | (mantissa >> 13));
}

static float half_to_float(uint16_t value)
{
    const uint32_t sign = static_cast<uint32_t>(value & 0x8000u) << 16;
    uint32_t exponent = (value >> 10) & 0x1fu;
    uint32_t mantissa = value & 0x3ffu;
    uint32_t bits = 0;
    if (!exponent) {
        if (!mantissa) {
            bits = sign;
        } else {
            int shift = 0;
            while (!(mantissa & 0x400u)) {
                mantissa <<= 1;
                shift++;
            }
            mantissa &= 0x3ffu;
            bits = sign | (static_cast<uint32_t>(127 - 14 - shift) << 23) |
                   (mantissa << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7f800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 112u) << 23) | (mantissa << 13);
    }
    return std::bit_cast<float>(bits);
}

static bool upload_texture(ID3D12Device *device,
                           ID3D12GraphicsCommandList *list,
                           ID3D12Resource *texture, const void *source,
                           size_t source_row_bytes,
                           D3D12_RESOURCE_STATES final_state,
                           std::vector<ComPtr<ID3D12Resource>>& keep_alive)
{
    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 row_bytes = 0;
    UINT64 total_bytes = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows,
                                  &row_bytes, &total_bytes);
    if (rows != desc.Height || source_row_bytes > row_bytes)
        return false;
    ComPtr<ID3D12Resource> upload;
    if (!create_upload_buffer(device, total_bytes, upload))
        return false;
    uint8_t *mapped = nullptr;
    D3D12_RANGE no_read{0, 0};
    if (FAILED(upload->Map(0, &no_read, reinterpret_cast<void **>(&mapped))))
        return false;
    const auto *src = static_cast<const uint8_t *>(source);
    for (UINT y = 0; y < rows; y++) {
        std::memcpy(mapped + footprint.Offset +
                        static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                    src + static_cast<size_t>(y) * source_row_bytes,
                    source_row_bytes);
    }
    upload->Unmap(0, nullptr);

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = texture;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src_location{};
    src_location.pResource = upload.Get();
    src_location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_location.PlacedFootprint = footprint;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src_location, nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = final_state;
    list->ResourceBarrier(1, &barrier);
    keep_alive.push_back(std::move(upload));
    return true;
}

struct timing_summary {
    double best = 0.0;
    double median = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double mean = 0.0;
};

static timing_summary summarize(std::vector<double> samples)
{
    timing_summary result{};
    if (samples.empty())
        return result;
    std::sort(samples.begin(), samples.end());
    auto percentile = [&](double p) {
        const double index = p * static_cast<double>(samples.size() - 1);
        const size_t lo = static_cast<size_t>(std::floor(index));
        const size_t hi = static_cast<size_t>(std::ceil(index));
        const double fraction = index - static_cast<double>(lo);
        return samples[lo] * (1.0 - fraction) + samples[hi] * fraction;
    };
    result.best = samples.front();
    result.median = percentile(0.50);
    result.p95 = percentile(0.95);
    result.p99 = percentile(0.99);
    for (double sample : samples)
        result.mean += sample;
    result.mean /= static_cast<double>(samples.size());
    return result;
}

static bool execute_dispatch_probe(sdk_api& sdk, ffxContext& context,
                                   ID3D12Device *device,
                                   ID3D12CommandQueue *queue,
                                   uint32_t width, uint32_t height,
                                   const fixture_data *fixture,
                                   int warmup, int runs, int repeats)
{
    constexpr D3D12_RESOURCE_STATES read_state =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const uint64_t phase_size = static_cast<uint64_t>(warmup) + runs;
    const uint64_t total_frames = 2 + phase_size * repeats;
    ComPtr<ID3D12Resource> color[4];
    ComPtr<ID3D12Resource> depth;
    ComPtr<ID3D12Resource> motion;
    ComPtr<ID3D12Resource> output;
    if (!create_texture(device, width, height,
                        DXGI_FORMAT_R16G16B16A16_FLOAT,
                        D3D12_RESOURCE_FLAG_NONE,
                        D3D12_RESOURCE_STATE_COPY_DEST, color[0]) ||
        !create_texture(device, width, height,
                        DXGI_FORMAT_R16G16B16A16_FLOAT,
                        D3D12_RESOURCE_FLAG_NONE,
                        D3D12_RESOURCE_STATE_COPY_DEST, color[1]) ||
        !create_texture(device, width, height,
                        DXGI_FORMAT_R16G16B16A16_FLOAT,
                        D3D12_RESOURCE_FLAG_NONE,
                        D3D12_RESOURCE_STATE_COPY_DEST, color[2]) ||
        !create_texture(device, width, height,
                        DXGI_FORMAT_R16G16B16A16_FLOAT,
                        D3D12_RESOURCE_FLAG_NONE,
                        D3D12_RESOURCE_STATE_COPY_DEST, color[3]) ||
        !create_texture(device, width, height, DXGI_FORMAT_R32_FLOAT,
                        D3D12_RESOURCE_FLAG_NONE,
                        D3D12_RESOURCE_STATE_COPY_DEST, depth) ||
        !create_texture(device, width, height, DXGI_FORMAT_R16G16_FLOAT,
                        D3D12_RESOURCE_FLAG_NONE,
                        D3D12_RESOURCE_STATE_COPY_DEST, motion) ||
        !create_texture(device, width, height,
                        DXGI_FORMAT_R16G16B16A16_FLOAT,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                        read_state, output)) {
        std::fprintf(stderr, "cannot allocate dispatch textures\n");
        return false;
    }

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12QueryHeap> timestamps;
    ComPtr<ID3D12Resource> timestamp_readback;
    D3D12_QUERY_HEAP_DESC timestamp_desc{};
    timestamp_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    timestamp_desc.Count = static_cast<UINT>(total_frames * 2);
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                         allocator.Get(), nullptr,
                                         IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                   IID_PPV_ARGS(&fence))) ||
        FAILED(device->CreateQueryHeap(&timestamp_desc,
                                       IID_PPV_ARGS(&timestamps))) ||
        !create_readback_buffer(device,
                                total_frames * 2 * sizeof(uint64_t),
                                timestamp_readback)) {
        std::fprintf(stderr, "cannot create D3D12 dispatch objects\n");
        return false;
    }
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) {
        std::fprintf(stderr, "cannot create fence event\n");
        return false;
    }

    const size_t pixels = static_cast<size_t>(width) * height;
    std::vector<float> generated0;
    std::vector<float> generated1;
    const std::vector<float> *input0 = fixture ? &fixture->img0 : &generated0;
    const std::vector<float> *input1 = fixture ? &fixture->img1 : &generated1;
    if (!fixture) {
        generated0.resize(pixels * 3);
        generated1.resize(pixels * 3);
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                const size_t p = static_cast<size_t>(y) * width + x;
                const float fx = static_cast<float>(x) /
                                 static_cast<float>(std::max(width - 1, 1u));
                const float fy = static_cast<float>(y) /
                                 static_cast<float>(std::max(height - 1, 1u));
                generated0[p * 3 + 0] = fx;
                generated0[p * 3 + 1] = fy;
                generated0[p * 3 + 2] = 0.25f + 0.5f * fx * fy;
                const uint32_t sx = x >= 6 ? x - 6 : 0;
                const uint32_t sy = y + 4 < height ? y + 4 : height - 1;
                const size_t q = static_cast<size_t>(sy) * width + sx;
                generated1[p * 3 + 0] =
                    static_cast<float>(sx) /
                    static_cast<float>(std::max(width - 1, 1u));
                generated1[p * 3 + 1] =
                    static_cast<float>(sy) /
                    static_cast<float>(std::max(height - 1, 1u));
                generated1[p * 3 + 2] =
                    0.25f + 0.5f * generated1[p * 3 + 0] *
                                      generated1[p * 3 + 1];
                (void) q;
            }
        }
    }
    std::vector<uint16_t> rgba[4] = {
        std::vector<uint16_t>(pixels * 4),
        std::vector<uint16_t>(pixels * 4),
        std::vector<uint16_t>(pixels * 4),
        std::vector<uint16_t>(pixels * 4),
    };
    for (int frame = 0; frame < 4; frame++) {
        const auto& input = frame % 2 ? *input1 : *input0;
        for (size_t p = 0; p < pixels; p++) {
            for (int channel = 0; channel < 3; channel++)
                rgba[frame][p * 4 + channel] =
                    float_to_half(input[p * 3 + channel]);
            rgba[frame][p * 4 + 3] = float_to_half(1.0f);
        }
    }
    std::vector<float> neutral_depth(pixels, 1.0f);
    std::vector<uint16_t> zero_motion(pixels * 2, 0);
    std::vector<ComPtr<ID3D12Resource>> uploads;
    if (!upload_texture(device, list.Get(), color[0].Get(), rgba[0].data(),
                        static_cast<size_t>(width) * 4 * sizeof(uint16_t),
                        read_state, uploads) ||
        !upload_texture(device, list.Get(), color[1].Get(), rgba[1].data(),
                        static_cast<size_t>(width) * 4 * sizeof(uint16_t),
                        read_state, uploads) ||
        !upload_texture(device, list.Get(), color[2].Get(), rgba[2].data(),
                        static_cast<size_t>(width) * 4 * sizeof(uint16_t),
                        read_state, uploads) ||
        !upload_texture(device, list.Get(), color[3].Get(), rgba[3].data(),
                        static_cast<size_t>(width) * 4 * sizeof(uint16_t),
                        read_state, uploads) ||
        !upload_texture(device, list.Get(), depth.Get(), neutral_depth.data(),
                        static_cast<size_t>(width) * sizeof(float),
                        read_state, uploads) ||
        !upload_texture(device, list.Get(), motion.Get(), zero_motion.data(),
                        static_cast<size_t>(width) * 2 * sizeof(uint16_t),
                        read_state, uploads) ||
        FAILED(list->Close())) {
        std::fprintf(stderr, "cannot upload neutral video inputs\n");
        CloseHandle(event);
        return false;
    }
    ID3D12CommandList *upload_lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, upload_lists);
    uint64_t fence_value = 1;
    if (FAILED(queue->Signal(fence.Get(), fence_value)) ||
        FAILED(fence->SetEventOnCompletion(fence_value, event)) ||
        WaitForSingleObject(event, 30000) != WAIT_OBJECT_0 ||
        FAILED(allocator->Reset()) ||
        FAILED(list->Reset(allocator.Get(), nullptr))) {
        std::fprintf(stderr, "input upload queue/fence wait failed\n");
        CloseHandle(event);
        return false;
    }
    uploads.clear();

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT output_footprint{};
    UINT output_rows = 0;
    UINT64 output_row_bytes = 0;
    UINT64 output_total_bytes = 0;
    const D3D12_RESOURCE_DESC output_desc = output->GetDesc();
    device->GetCopyableFootprints(&output_desc, 0, 1, 0,
                                  &output_footprint, &output_rows,
                                  &output_row_bytes, &output_total_bytes);
    ComPtr<ID3D12Resource> output_readback;
    if (output_rows != height ||
        !create_readback_buffer(device, output_total_bytes, output_readback)) {
        std::fprintf(stderr, "cannot allocate output readback\n");
        CloseHandle(event);
        return false;
    }

    ffxReturnCode_t result = FFX_API_RETURN_OK;
    double total_record_ms = 0.0;
    double initial_gpu_ms[2] = {};
    std::vector<std::vector<double>> repetition_samples(
        static_cast<size_t>(repeats));
    std::vector<double> aggregate_samples;
    uint64_t timestamp_frequency = 0;
    if (FAILED(queue->GetTimestampFrequency(&timestamp_frequency)) ||
        !timestamp_frequency) {
        std::fprintf(stderr, "DIRECT queue does not expose timestamps\n");
        CloseHandle(event);
        return false;
    }
    // Two frames are the minimum useful optical-flow history. Game motion
    // vectors are deliberately zero and depth is neutral: this is the exact
    // information deficit a video-only adaptation has to survive.
    for (uint64_t frame = 0; frame < total_frames; frame++) {
        if (total_frames <= 10)
            std::fprintf(stderr, "FFX probe frame %llu/%llu begin\n",
                         static_cast<unsigned long long>(frame + 1),
                         static_cast<unsigned long long>(total_frames));
        if (frame) {
            if (FAILED(allocator->Reset()) ||
                FAILED(list->Reset(allocator.Get(), nullptr))) {
                std::fprintf(stderr, "cannot reset D3D12 command list\n");
                CloseHandle(event);
                return false;
            }
        }

        ffxConfigureDescFrameGeneration config{};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        config.frameGenerationEnabled = true;
        config.allowAsyncWorkloads = false;
        config.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
        config.generationRect = {0, 0, static_cast<int32_t>(width),
                                 static_cast<int32_t>(height)};
        config.frameID = frame;
        result = sdk.configure(&context, &config.header);
        if (result != FFX_API_RETURN_OK) {
            std::fprintf(stderr, "configure failed: %u (%s)\n", result,
                         return_code_name(result));
            CloseHandle(event);
            return false;
        }
        if (total_frames <= 10)
            std::fprintf(stderr, "FFX probe frame %llu recorded\n",
                         static_cast<unsigned long long>(frame + 1));

        ffxDispatchDescFrameGenerationPrepareV2 prepare{};
        prepare.header.type =
            FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        prepare.frameID = frame;
        prepare.flags = config.flags;
        prepare.commandList = list.Get();
        prepare.renderSize = {width, height};
        prepare.motionVectorScale = {1.0f, 1.0f};
        prepare.frameTimeDelta = 1000.0f / 24.0f;
        prepare.reset = frame == 0;
        prepare.cameraNear = 0.1f;
        prepare.cameraFar = 1000.0f;
        prepare.cameraFovAngleVertical = 1.0f;
        prepare.viewSpaceToMetersFactor = 1.0f;
        prepare.depth = ffxApiGetResourceDX12(
            depth.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        prepare.motionVectors = ffxApiGetResourceDX12(
            motion.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        prepare.cameraUp[1] = 1.0f;
        prepare.cameraRight[0] = 1.0f;
        prepare.cameraForward[2] = 1.0f;

        ffxDispatchDescFrameGeneration dispatch{};
        dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
        dispatch.commandList = list.Get();
        dispatch.presentColor = ffxApiGetResourceDX12(
            color[frame % 4].Get(),
            FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        dispatch.outputs[0] = ffxApiGetResourceDX12(
            output.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        dispatch.numGeneratedFrames = 1;
        dispatch.reset = frame == 0;
        dispatch.backbufferTransferFunction =
            FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB;
        dispatch.minMaxLuminance[0] = 0.0f;
        dispatch.minMaxLuminance[1] = 1000.0f;
        dispatch.generationRect = {0, 0, static_cast<int32_t>(width),
                                   static_cast<int32_t>(height)};
        dispatch.frameID = frame;

        const auto begin = std::chrono::steady_clock::now();
        list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                       static_cast<UINT>(frame * 2));
        result = sdk.dispatch(&context, &prepare.header);
        if (result == FFX_API_RETURN_OK)
            result = sdk.dispatch(&context, &dispatch.header);
        list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                       static_cast<UINT>(frame * 2 + 1));
        list->ResolveQueryData(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                               static_cast<UINT>(frame * 2), 2,
                               timestamp_readback.Get(),
                               frame * 2 * sizeof(uint64_t));
        if (frame + 1 == total_frames) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = output.Get();
            barrier.Transition.Subresource =
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = read_state;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1, &barrier);
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = output.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = output_readback.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = output_footprint;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        const auto end = std::chrono::steady_clock::now();
        total_record_ms +=
            std::chrono::duration<double, std::milli>(end - begin).count();
        if (result != FFX_API_RETURN_OK) {
            std::fprintf(stderr, "dispatch failed on frame %llu: %u (%s)\n",
                         static_cast<unsigned long long>(frame), result,
                         return_code_name(result));
            CloseHandle(event);
            return false;
        }
        if (FAILED(list->Close())) {
            std::fprintf(stderr, "cannot close D3D12 command list\n");
            CloseHandle(event);
            return false;
        }
        ID3D12CommandList *lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        fence_value++;
        if (FAILED(queue->Signal(fence.Get(), fence_value)) ||
            FAILED(fence->SetEventOnCompletion(fence_value, event)) ||
            WaitForSingleObject(event, 30000) != WAIT_OBJECT_0) {
            std::fprintf(stderr, "dispatch queue/fence wait failed\n");
            CloseHandle(event);
            return false;
        }
        if (total_frames <= 10)
            std::fprintf(stderr, "FFX probe frame %llu executed\n",
                         static_cast<unsigned long long>(frame + 1));
        uint64_t *ticks = nullptr;
        D3D12_RANGE timestamp_range{
            static_cast<SIZE_T>(frame * 2 * sizeof(uint64_t)),
            static_cast<SIZE_T>((frame * 2 + 2) * sizeof(uint64_t))};
        if (FAILED(timestamp_readback->Map(
                0, &timestamp_range, reinterpret_cast<void **>(&ticks)))) {
            std::fprintf(stderr, "cannot map timestamp result\n");
            CloseHandle(event);
            return false;
        }
        const double gpu_ms =
            static_cast<double>(ticks[frame * 2 + 1] -
                                ticks[frame * 2]) * 1000.0 /
            static_cast<double>(timestamp_frequency);
        D3D12_RANGE timestamp_no_write{0, 0};
        timestamp_readback->Unmap(0, &timestamp_no_write);
        if (frame < 2) {
            initial_gpu_ms[frame] = gpu_ms;
        } else if (phase_size) {
            const uint64_t phase_index = frame - 2;
            const size_t repetition =
                static_cast<size_t>(phase_index / phase_size);
            const uint64_t within = phase_index % phase_size;
            if (within >= static_cast<uint64_t>(warmup)) {
                repetition_samples[repetition].push_back(gpu_ms);
                aggregate_samples.push_back(gpu_ms);
            }
        }
    }
    CloseHandle(event);
    void *mapped_raw = nullptr;
    D3D12_RANGE output_range{0, static_cast<SIZE_T>(output_total_bytes)};
    if (FAILED(output_readback->Map(0, &output_range, &mapped_raw))) {
        std::fprintf(stderr, "cannot map generated output\n");
        return false;
    }
    const auto *mapped_output = static_cast<const uint8_t *>(mapped_raw);
    double checksum = 0.0;
    double squared_error = 0.0;
    double absolute_error = 0.0;
    double max_error = 0.0;
    double blend_squared_error = 0.0;
    double output_blend_squared_error = 0.0;
    double output_blend_absolute_error = 0.0;
    double mean_out = 0.0;
    double mean_ref = 0.0;
    const size_t components = pixels * 3;
    for (uint32_t y = 0; y < height; y++) {
        const auto *row = reinterpret_cast<const uint16_t *>(
            mapped_output + output_footprint.Offset +
            static_cast<size_t>(y) * output_footprint.Footprint.RowPitch);
        for (uint32_t x = 0; x < width; x++) {
            const size_t p = static_cast<size_t>(y) * width + x;
            for (int channel = 0; channel < 3; channel++) {
                const float value = half_to_float(row[x * 4 + channel]);
                checksum += value;
                if (fixture) {
                    const float reference = fixture->expected[p * 3 + channel];
                    const double error = static_cast<double>(value) - reference;
                    squared_error += error * error;
                    absolute_error += std::fabs(error);
                    max_error = std::max(max_error, std::fabs(error));
                    const double blend =
                        (fixture->img0[p * 3 + channel] +
                         fixture->img1[p * 3 + channel]) * 0.5;
                    const double blend_error = blend - reference;
                    blend_squared_error += blend_error * blend_error;
                    const double output_blend_error = value - blend;
                    output_blend_squared_error +=
                        output_blend_error * output_blend_error;
                    output_blend_absolute_error +=
                        std::fabs(output_blend_error);
                    mean_out += value;
                    mean_ref += reference;
                }
            }
        }
    }
    std::printf("generated RGB checksum: %.9f\n", checksum);
    if (fixture) {
        const double mse = squared_error / components;
        const double blend_mse = blend_squared_error / components;
        const double psnr = mse > 0.0 ? -10.0 * std::log10(mse) : INFINITY;
        const double blend_psnr = blend_mse > 0.0
                                ? -10.0 * std::log10(blend_mse) : INFINITY;
        const double output_blend_mse =
            output_blend_squared_error / components;
        const double output_blend_psnr = output_blend_mse > 0.0
            ? -10.0 * std::log10(output_blend_mse) : INFINITY;
        mean_out /= components;
        mean_ref /= components;
        double variance_out = 0.0;
        double variance_ref = 0.0;
        double covariance = 0.0;
        for (uint32_t y = 0; y < height; y++) {
            const auto *row = reinterpret_cast<const uint16_t *>(
                mapped_output + output_footprint.Offset +
                static_cast<size_t>(y) *
                    output_footprint.Footprint.RowPitch);
            for (uint32_t x = 0; x < width; x++) {
                const size_t p = static_cast<size_t>(y) * width + x;
                for (int channel = 0; channel < 3; channel++) {
                    const double value = half_to_float(row[x * 4 + channel]);
                    const double reference =
                        fixture->expected[p * 3 + channel];
                    variance_out += (value - mean_out) * (value - mean_out);
                    variance_ref +=
                        (reference - mean_ref) * (reference - mean_ref);
                    covariance +=
                        (value - mean_out) * (reference - mean_ref);
                }
            }
        }
        const double denom = static_cast<double>(
            std::max<size_t>(components - 1, 1));
        variance_out /= denom;
        variance_ref /= denom;
        covariance /= denom;
        constexpr double c1 = 0.01 * 0.01;
        constexpr double c2 = 0.03 * 0.03;
        const double ssim =
            ((2.0 * mean_out * mean_ref + c1) *
             (2.0 * covariance + c2)) /
            ((mean_out * mean_out + mean_ref * mean_ref + c1) *
             (variance_out + variance_ref + c2));
        std::printf("fixture vs RIFE: PSNR %.4f dB, global SSIM %.7f, "
                    "MAE %.7g, max %.7g; linear-blend PSNR %.4f dB; "
                    "FFX-vs-blend PSNR %.4f dB, MAE %.7g\n",
                    psnr, ssim, absolute_error / components, max_error,
                    blend_psnr, output_blend_psnr,
                    output_blend_absolute_error / components);
    }
    D3D12_RANGE output_no_write{0, 0};
    output_readback->Unmap(0, &output_no_write);
    for (int repetition = 0; repetition < repeats; repetition++) {
        const timing_summary stats = summarize(
            repetition_samples[static_cast<size_t>(repetition)]);
        std::printf("benchmark repetition %d/%d: samples=%zu best_ms=%.6f "
                    "median_ms=%.6f p95_ms=%.6f p99_ms=%.6f "
                    "mean_ms=%.6f\n",
                    repetition + 1, repeats,
                    repetition_samples[static_cast<size_t>(repetition)].size(),
                    stats.best, stats.median, stats.p95, stats.p99,
                    stats.mean);
    }
    if (!aggregate_samples.empty()) {
        const timing_summary stats = summarize(aggregate_samples);
        std::printf("benchmark aggregate: samples=%zu best_ms=%.6f "
                    "median_ms=%.6f p95_ms=%.6f p99_ms=%.6f "
                    "mean_ms=%.6f\n", aggregate_samples.size(), stats.best,
                    stats.median, stats.p95, stats.p99, stats.mean);
    }
    std::printf("two-frame manual dispatch passed on one DIRECT queue "
                "(CPU record %.3f ms, GPU reset %.3f ms, GPU interpolate "
                "%.3f ms)\n", total_record_ms, initial_gpu_ms[0],
                initial_gpu_ms[1]);
    return true;
}

static bool query_memory_and_create(sdk_api& sdk, ID3D12Device *device,
                                    ID3D12CommandQueue *queue,
                                    uint32_t width, uint32_t height,
                                    const fixture_data *fixture,
                                    int warmup, int runs, int repeats)
{
    // mpv's PRE composite is RGBA16F. Keeping that format here avoids hiding
    // a format conversion that a real video integration would have to pay.
    constexpr uint32_t format = FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    constexpr uint32_t dispatch_flags =
        FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;

    FfxApiEffectMemoryUsage memory{};
    ffxQueryDescFrameGenerationGetGPUMemoryUsageV2 memory_query{};
    memory_query.header.type =
        FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2;
    memory_query.device = device;
    memory_query.maxRenderSize = {width, height};
    memory_query.displaySize = {width, height};
    memory_query.createFlags = 0;
    memory_query.dispatchFlags = dispatch_flags;
    memory_query.backBufferFormat = format;
    memory_query.hudlessBackBufferFormat = FFX_API_SURFACE_FORMAT_UNKNOWN;
    memory_query.gpuMemoryUsageFrameGeneration = &memory;
    ffxReturnCode_t result = sdk.query(nullptr, &memory_query.header);
    if (result != FFX_API_RETURN_OK) {
        std::fprintf(stderr, "memory query failed: %u (%s)\n", result,
                     return_code_name(result));
        return false;
    }
    std::printf("%ux%u context VRAM: %.3f MiB total, %.3f MiB aliasable\n",
                width, height,
                static_cast<double>(memory.totalUsageInBytes) / 1048576.0,
                static_cast<double>(memory.aliasableUsageInBytes) / 1048576.0);

    ffxCreateContextDescFrameGeneration create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    // Single DIRECT queue; no asynchronous compute domain.
    create.flags = 0;
    create.displaySize = {width, height};
    create.maxRenderSize = {width, height};
    create.backBufferFormat = format;

    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = device;
    create.header.pNext = &backend.header;

    ffxCreateContextDescFrameGenerationVersion version{};
    version.header.type =
        FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    version.version = FFX_FRAMEGENERATION_VERSION;
    backend.header.pNext = &version.header;

    ffxContext context = nullptr;
    const auto begin = std::chrono::steady_clock::now();
    result = sdk.create(&context, &create.header, nullptr);
    const auto end = std::chrono::steady_clock::now();
    const double create_ms =
        std::chrono::duration<double, std::milli>(end - begin).count();
    if (result != FFX_API_RETURN_OK) {
        std::fprintf(stderr, "context creation failed: %u (%s), %.3f ms\n",
                     result, return_code_name(result), create_ms);
        return false;
    }
    std::printf("%ux%u context created in %.3f ms (RGBA16F, single queue)\n",
                width, height, create_ms);
    bool ok = execute_dispatch_probe(sdk, context, device, queue, width, height,
                                     fixture, warmup, runs, repeats);
    result = sdk.destroy(&context, nullptr);
    if (result != FFX_API_RETURN_OK) {
        std::fprintf(stderr, "context destruction failed: %u (%s)\n", result,
                     return_code_name(result));
        return false;
    }
    return ok;
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char *runtime = nullptr;
    const char *fixture_path = nullptr;
    bool warp = false;
    uint32_t width = 1920;
    uint32_t height = 1080;
    int warmup = 0;
    int runs = 0;
    int repeats = 0;
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--warp")) {
            warp = true;
        } else if (!std::strcmp(argv[i], "--benchmark")) {
            warmup = 120;
            runs = 1000;
            repeats = 3;
        } else if (!std::strcmp(argv[i], "--counts") && i + 1 < argc) {
            if (sscanf_s(argv[++i], "%dx%dx%d", &warmup, &runs, &repeats) !=
                    3 || warmup < 0 || runs < 1 || repeats < 1 ||
                warmup > 1000000 || runs > 1000000 || repeats > 1000000 ||
                (static_cast<uint64_t>(warmup) +
                 static_cast<uint64_t>(runs)) *
                        static_cast<uint64_t>(repeats) > 1000000) {
                std::fprintf(stderr,
                             "invalid --counts, expected WARMUPxRUNSxREPEATS\n");
                return 2;
            }
        } else if (!std::strcmp(argv[i], "--size") && i + 1 < argc) {
            unsigned parsed_width = 0, parsed_height = 0;
            if (sscanf_s(argv[++i], "%ux%u", &parsed_width,
                         &parsed_height) != 2 || !parsed_width ||
                !parsed_height) {
                std::fprintf(stderr, "invalid --size, expected WIDTHxHEIGHT\n");
                return 2;
            }
            width = parsed_width;
            height = parsed_height;
        } else if (!std::strcmp(argv[i], "--fixture") && i + 1 < argc) {
            fixture_path = argv[++i];
        } else if (!runtime) {
            runtime = argv[i];
        } else {
            std::fprintf(stderr,
                         "usage: fg-ffx [--warp] [--size WxH] "
                         "[--fixture FGFIX002] [--benchmark|--counts WxRxP] "
                         "<signedbin-dir>\n");
            return 2;
        }
    }
    if (!runtime) {
        std::fprintf(stderr,
                     "usage: fg-ffx [--warp] [--size WxH] "
                     "[--fixture FGFIX002] [--benchmark|--counts WxRxP] "
                     "<signedbin-dir>\n");
        return 2;
    }

    fixture_data fixture;
    if (fixture_path) {
        if (!load_fixture(fixture_path, fixture))
            return 2;
        width = fixture.width;
        height = fixture.height;
        std::printf("fixture: %ux%u, timestep %.3f, scale %.3f, div %u\n",
                    width, height, fixture.timestep, fixture.scale,
                    fixture.flow_div);
    }

    sdk_api sdk;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    if (!load_sdk(runtime, sdk) || !create_device(warp, device, queue)) {
        close_sdk(sdk);
        return 1;
    }
    enable_ffx_debug(sdk);
    print_adapter(device.Get());
    bool ok = query_versions(sdk, device.Get()) &&
              query_memory_and_create(sdk, device.Get(), queue.Get(), width,
                                      height, fixture_path ? &fixture : nullptr,
                                      warmup, runs, repeats);
    close_sdk(sdk);
    return ok ? 0 : 1;
}
