/*
 * Frame generation: low-level DirectML FP32 convolutions on libplacebo's
 * D3D12 device, command list and DIRECT queue.
 *
 * This file is part of mpv.
 *
 * DirectML is loaded process-locally. No ONNX Runtime, CUDA context, second
 * queue, CPU readback or cross-API resource copy is involved. Tensor buffers
 * stay as the same pl_buf/ID3D12Resource objects used by the custom shaders.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#define DML_TARGET_VERSION 0x6400

#include <windows.h>
#include <directml.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <vector>

extern "C" {
#include <libplacebo/d3d12.h>

#include "common/common.h"

#include "dml.h"
#include "ops.h"
#include "prof.h"
}

using Microsoft::WRL::ComPtr;

static constexpr int MAX_JOIN_INPUTS = 8;

using DMLCreateDevice1Fn = HRESULT (WINAPI *)(
    ID3D12Device *, DML_CREATE_DEVICE_FLAGS, DML_FEATURE_LEVEL,
    REFIID, void **);

struct TensorDesc {
    std::array<uint32_t, 4> sizes{};
    std::array<uint32_t, 4> strides{};
    DML_BUFFER_TENSOR_DESC buffer{};
    DML_TENSOR_DESC tensor{};
    uint64_t bytes = 0;

    TensorDesc(uint32_t n, uint32_t c, uint32_t h, uint32_t w,
               bool channel_broadcast = false)
        : sizes{n, c, h, w}
    {
        if (channel_broadcast) {
            strides = {0, 1, 0, 0};
            bytes = static_cast<uint64_t>(c) * sizeof(float);
        } else {
            strides = {h * w * c, 1, w * c, c};
            bytes = static_cast<uint64_t>(n) * c * h * w * sizeof(float);
        }
        buffer.DataType = DML_TENSOR_DATA_TYPE_FLOAT32;
        buffer.Flags = DML_TENSOR_FLAG_NONE;
        buffer.DimensionCount = static_cast<uint32_t>(sizes.size());
        buffer.Sizes = sizes.data();
        buffer.Strides = strides.data();
        buffer.TotalTensorSizeInBytes = bytes;
        buffer.GuaranteedBaseOffsetAlignment = 0;
        tensor.Type = DML_TENSOR_TYPE_BUFFER;
        tensor.Desc = &buffer;
    }
};

struct ConvKey {
    int iw, ih, ow, oh;
    int kh, kw, cin, cout;
    int stride, pad;
    int act;
    bool residual;
    int join_count;
    std::array<int, MAX_JOIN_INPUTS> join_channels{};

    bool operator==(const ConvKey& other) const
    {
        return iw == other.iw && ih == other.ih &&
               ow == other.ow && oh == other.oh &&
               kh == other.kh && kw == other.kw &&
               cin == other.cin && cout == other.cout &&
               stride == other.stride && pad == other.pad &&
               act == other.act && residual == other.residual &&
               join_count == other.join_count &&
               join_channels == other.join_channels;
    }
};

struct DmlEntry {
    ConvKey key{};
    ComPtr<IDMLCompiledOperator> compiled;
    ComPtr<IDMLOperatorInitializer> initializer;
    DML_BINDING_PROPERTIES init_props{};
    DML_BINDING_PROPERTIES exec_props{};
    uint32_t descriptors = 0;
    pl_buf temporary = nullptr;
    pl_buf persistent = nullptr;
    bool initialized = false;
};

struct fg_dml {
    struct fg_ops *ops = nullptr;
    HMODULE module = nullptr;
    ComPtr<IDMLDevice1> device;
    ComPtr<IDMLCommandRecorder> recorder;
    std::vector<std::unique_ptr<DmlEntry>> entries;
    bool failed = false;
};

static bool hr_ok(fg_dml *dml, HRESULT hr, const char *what)
{
    if (SUCCEEDED(hr))
        return true;
    MP_ERR(dml->ops, "DirectML: %s failed (HRESULT 0x%08lx)\n",
           what, static_cast<unsigned long>(hr));
    dml->failed = true;
    return false;
}

static pl_buf make_scratch(fg_dml *dml, uint64_t size)
{
    if (!size)
        return nullptr;
    if (size > std::numeric_limits<size_t>::max())
        return nullptr;
    struct pl_buf_params params{};
    params.debug_tag = PL_DEBUG_TAG;
    params.size = static_cast<size_t>(size);
    params.storable = true;
    return pl_buf_create(dml->ops->gpu, &params);
}

static bool create_operator(fg_dml *dml, const DML_OPERATOR_DESC& desc,
                            ComPtr<IDMLOperator>& out)
{
    return hr_ok(dml, dml->device->CreateOperator(
        &desc, IID_PPV_ARGS(&out)), "CreateOperator");
}

static bool compile_entry(fg_dml *dml, const ConvKey& key,
                          std::unique_ptr<DmlEntry>& out)
{
    auto begin = std::chrono::steady_clock::now();
    auto entry = std::make_unique<DmlEntry>();
    entry->key = key;

    TensorDesc input(1, key.cin, key.ih, key.iw);
    TensorDesc filter(key.cout, key.cin, key.kh, key.kw);
    TensorDesc bias(1, key.cout, 1, 1);
    TensorDesc output(1, key.cout, key.oh, key.ow);

    DML_ACTIVATION_LEAKY_RELU_OPERATOR_DESC lrelu{};
    lrelu.Alpha = 0.2f;
    DML_OPERATOR_DESC fused_lrelu = {
        DML_OPERATOR_ACTIVATION_LEAKY_RELU, &lrelu};
    const uint32_t strides[2] = {
        static_cast<uint32_t>(key.stride),
        static_cast<uint32_t>(key.stride)};
    const uint32_t dilations[2] = {1, 1};
    const uint32_t padding[2] = {
        static_cast<uint32_t>(key.pad),
        static_cast<uint32_t>(key.pad)};
    const uint32_t output_padding[2] = {0, 0};
    DML_CONVOLUTION_OPERATOR_DESC conv_desc{};
    conv_desc.InputTensor = &input.tensor;
    conv_desc.FilterTensor = &filter.tensor;
    conv_desc.BiasTensor = &bias.tensor;
    conv_desc.OutputTensor = &output.tensor;
    conv_desc.Mode = DML_CONVOLUTION_MODE_CROSS_CORRELATION;
    conv_desc.Direction = DML_CONVOLUTION_DIRECTION_FORWARD;
    conv_desc.DimensionCount = 2;
    conv_desc.Strides = strides;
    conv_desc.Dilations = dilations;
    conv_desc.StartPadding = padding;
    conv_desc.EndPadding = padding;
    conv_desc.OutputPadding = output_padding;
    conv_desc.GroupCount = 1;
    if (!key.residual && key.act == FG_ACT_LRELU)
        conv_desc.FusedActivation = &fused_lrelu;

    DML_OPERATOR_DESC conv_op_desc = {
        DML_OPERATOR_CONVOLUTION, &conv_desc};
    ComPtr<IDMLOperator> conv;
    if (!create_operator(dml, conv_op_desc, conv))
        return false;

    if (key.join_count > 0) {
        std::array<std::unique_ptr<TensorDesc>, MAX_JOIN_INPUTS> join_inputs;
        std::array<DML_TENSOR_DESC, MAX_JOIN_INPUTS> join_tensors{};
        for (int i = 0; i < key.join_count; i++) {
            join_inputs[i] = std::make_unique<TensorDesc>(
                1, key.join_channels[i], key.ih, key.iw);
            join_tensors[i] = join_inputs[i]->tensor;
        }
        DML_JOIN_OPERATOR_DESC join_desc{};
        join_desc.InputCount = static_cast<uint32_t>(key.join_count);
        join_desc.InputTensors = join_tensors.data();
        join_desc.OutputTensor = &input.tensor;
        join_desc.Axis = 1;
        DML_OPERATOR_DESC join_op_desc = {DML_OPERATOR_JOIN, &join_desc};
        ComPtr<IDMLOperator> join;
        if (!create_operator(dml, join_op_desc, join))
            return false;

        const DML_OPERATOR_GRAPH_NODE_DESC operator_nodes[] = {
            {join.Get(), "channel_join"},
            {conv.Get(), "conv"},
        };
        const DML_GRAPH_NODE_DESC nodes[] = {
            {DML_GRAPH_NODE_TYPE_OPERATOR, &operator_nodes[0]},
            {DML_GRAPH_NODE_TYPE_OPERATOR, &operator_nodes[1]},
        };
        std::vector<DML_INPUT_GRAPH_EDGE_DESC> input_edge_descs;
        input_edge_descs.reserve(key.join_count + 2);
        for (int i = 0; i < key.join_count; i++) {
            input_edge_descs.push_back({
                static_cast<uint32_t>(i), 0, static_cast<uint32_t>(i),
                nullptr});
        }
        input_edge_descs.push_back({
            static_cast<uint32_t>(key.join_count), 1, 1, "filter"});
        input_edge_descs.push_back({
            static_cast<uint32_t>(key.join_count + 1), 1, 2, "bias"});
        std::vector<DML_GRAPH_EDGE_DESC> input_edges;
        input_edges.reserve(input_edge_descs.size());
        for (const auto& edge : input_edge_descs)
            input_edges.push_back({DML_GRAPH_EDGE_TYPE_INPUT, &edge});

        const DML_INTERMEDIATE_GRAPH_EDGE_DESC intermediate_edge_desc = {
            0, 0, 1, 0, "join_to_conv"};
        const DML_GRAPH_EDGE_DESC intermediate_edge = {
            DML_GRAPH_EDGE_TYPE_INTERMEDIATE, &intermediate_edge_desc};
        const DML_OUTPUT_GRAPH_EDGE_DESC output_edge_desc = {
            1, 0, 0, "output"};
        const DML_GRAPH_EDGE_DESC output_edge = {
            DML_GRAPH_EDGE_TYPE_OUTPUT, &output_edge_desc};
        const DML_GRAPH_DESC graph = {
            static_cast<uint32_t>(key.join_count + 2), 1,
            static_cast<uint32_t>(std::size(nodes)), nodes,
            static_cast<uint32_t>(input_edges.size()), input_edges.data(),
            1, &output_edge,
            1, &intermediate_edge,
        };
        if (!hr_ok(dml, dml->device->CompileGraph(
                &graph, DML_EXECUTION_FLAG_NONE,
                IID_PPV_ARGS(&entry->compiled)), "CompileGraph(join+conv)"))
            return false;
    } else if (!key.residual) {
        if (!hr_ok(dml, dml->device->CompileOperator(
                conv.Get(), DML_EXECUTION_FLAG_NONE,
                IID_PPV_ARGS(&entry->compiled)), "CompileOperator(conv)"))
            return false;
    } else {
        // Broadcast one beta value per channel over N/H/W without copying it.
        TensorDesc beta(1, key.cout, key.oh, key.ow, true);
        DML_ELEMENT_WISE_MULTIPLY_OPERATOR_DESC mul_desc{};
        mul_desc.ATensor = &output.tensor;
        mul_desc.BTensor = &beta.tensor;
        mul_desc.OutputTensor = &output.tensor;
        DML_OPERATOR_DESC mul_op_desc = {
            DML_OPERATOR_ELEMENT_WISE_MULTIPLY, &mul_desc};
        ComPtr<IDMLOperator> mul;
        if (!create_operator(dml, mul_op_desc, mul))
            return false;

        DML_ELEMENT_WISE_ADD1_OPERATOR_DESC add_desc{};
        add_desc.ATensor = &output.tensor;
        add_desc.BTensor = &input.tensor;
        add_desc.OutputTensor = &output.tensor;
        if (key.act == FG_ACT_LRELU)
            add_desc.FusedActivation = &fused_lrelu;
        DML_OPERATOR_DESC add_op_desc = {
            DML_OPERATOR_ELEMENT_WISE_ADD1, &add_desc};
        ComPtr<IDMLOperator> add;
        if (!create_operator(dml, add_op_desc, add))
            return false;

        const DML_OPERATOR_GRAPH_NODE_DESC operator_nodes[] = {
            {conv.Get(), "conv"},
            {mul.Get(), "beta"},
            {add.Get(), "residual"},
        };
        const DML_GRAPH_NODE_DESC nodes[] = {
            {DML_GRAPH_NODE_TYPE_OPERATOR, &operator_nodes[0]},
            {DML_GRAPH_NODE_TYPE_OPERATOR, &operator_nodes[1]},
            {DML_GRAPH_NODE_TYPE_OPERATOR, &operator_nodes[2]},
        };
        const DML_INPUT_GRAPH_EDGE_DESC input_edge_descs[] = {
            {0, 0, 0, "input"},
            {1, 0, 1, "filter"},
            {2, 0, 2, "bias"},
            {3, 1, 1, "beta"},
            {0, 2, 1, "skip"},
        };
        const DML_GRAPH_EDGE_DESC input_edges[] = {
            {DML_GRAPH_EDGE_TYPE_INPUT, &input_edge_descs[0]},
            {DML_GRAPH_EDGE_TYPE_INPUT, &input_edge_descs[1]},
            {DML_GRAPH_EDGE_TYPE_INPUT, &input_edge_descs[2]},
            {DML_GRAPH_EDGE_TYPE_INPUT, &input_edge_descs[3]},
            {DML_GRAPH_EDGE_TYPE_INPUT, &input_edge_descs[4]},
        };
        const DML_INTERMEDIATE_GRAPH_EDGE_DESC intermediate_edge_descs[] = {
            {0, 0, 1, 0, "conv_to_beta"},
            {1, 0, 2, 0, "beta_to_residual"},
        };
        const DML_GRAPH_EDGE_DESC intermediate_edges[] = {
            {DML_GRAPH_EDGE_TYPE_INTERMEDIATE,
             &intermediate_edge_descs[0]},
            {DML_GRAPH_EDGE_TYPE_INTERMEDIATE,
             &intermediate_edge_descs[1]},
        };
        const DML_OUTPUT_GRAPH_EDGE_DESC output_edge_desc = {
            2, 0, 0, "output"};
        const DML_GRAPH_EDGE_DESC output_edge = {
            DML_GRAPH_EDGE_TYPE_OUTPUT, &output_edge_desc};
        const DML_GRAPH_DESC graph = {
            4, 1,
            static_cast<uint32_t>(std::size(nodes)), nodes,
            static_cast<uint32_t>(std::size(input_edges)), input_edges,
            1, &output_edge,
            static_cast<uint32_t>(std::size(intermediate_edges)),
            intermediate_edges,
        };
        if (!hr_ok(dml, dml->device->CompileGraph(
                &graph, DML_EXECUTION_FLAG_NONE,
                IID_PPV_ARGS(&entry->compiled)), "CompileGraph(resconv)"))
            return false;
    }

    IDMLCompiledOperator *compiled[] = {entry->compiled.Get()};
    if (!hr_ok(dml, dml->device->CreateOperatorInitializer(
            1, compiled, IID_PPV_ARGS(&entry->initializer)),
            "CreateOperatorInitializer"))
        return false;
    entry->init_props = entry->initializer->GetBindingProperties();
    entry->exec_props = entry->compiled->GetBindingProperties();
    entry->descriptors = std::max({entry->init_props.RequiredDescriptorCount,
                                   entry->exec_props.RequiredDescriptorCount,
                                   1u});

    uint64_t temp_size = std::max(entry->init_props.TemporaryResourceSize,
                                  entry->exec_props.TemporaryResourceSize);
    entry->temporary = make_scratch(dml, temp_size);
    entry->persistent = make_scratch(
        dml, entry->exec_props.PersistentResourceSize);
    if ((temp_size && !entry->temporary) ||
        (entry->exec_props.PersistentResourceSize && !entry->persistent))
    {
        MP_ERR(dml->ops, "DirectML: failed allocating temporary resources\n");
        if (entry->temporary)
            pl_buf_destroy(dml->ops->gpu, &entry->temporary);
        if (entry->persistent)
            pl_buf_destroy(dml->ops->gpu, &entry->persistent);
        return false;
    }

    double ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - begin).count();
    MP_VERBOSE(dml->ops, "DirectML: compiled %dx%d %d->%d k%d s%d%s%s "
               "in %.2f ms (descriptors %u, temporary %llu KiB, "
               "persistent %llu KiB)\n",
               key.ow, key.oh, key.cin, key.cout, key.kw, key.stride,
               key.residual ? " residual" : "",
               key.join_count ? " channel-join" : "", ms,
               entry->descriptors,
               static_cast<unsigned long long>(temp_size / 1024),
               static_cast<unsigned long long>(
                   entry->exec_props.PersistentResourceSize / 1024));
    out = std::move(entry);
    return true;
}

static DmlEntry *find_entry(fg_dml *dml, const ConvKey& key)
{
    for (const auto& entry : dml->entries) {
        if (entry->key == key)
            return entry.get();
    }
    std::unique_ptr<DmlEntry> entry;
    if (!compile_entry(dml, key, entry))
        return nullptr;
    DmlEntry *result = entry.get();
    dml->entries.push_back(std::move(entry));
    return result;
}

struct InitRecord {
    fg_dml *dml;
    DmlEntry *entry;
    int temp_index;
    int persistent_index;
};

static bool record_init(void *opaque, ID3D12GraphicsCommandList *cmd,
                        ID3D12Resource *const *resources,
                        ID3D12DescriptorHeap *heap,
                        D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                        D3D12_GPU_DESCRIPTOR_HANDLE gpu)
{
    auto *r = static_cast<InitRecord *>(opaque);
    DML_BINDING_TABLE_DESC table_desc = {
        r->entry->initializer.Get(), cpu, gpu, r->entry->descriptors};
    ComPtr<IDMLBindingTable> table;
    if (!hr_ok(r->dml, r->dml->device->CreateBindingTable(
            &table_desc, IID_PPV_ARGS(&table)),
            "CreateBindingTable(initializer)"))
        return false;

    DML_BUFFER_BINDING temp{};
    DML_BINDING_DESC temp_desc{};
    if (r->temp_index >= 0) {
        temp = {resources[r->temp_index], 0,
                r->entry->init_props.TemporaryResourceSize};
        temp_desc = {DML_BINDING_TYPE_BUFFER, &temp};
        table->BindTemporaryResource(&temp_desc);
    }
    DML_BUFFER_BINDING persistent{};
    DML_BINDING_DESC persistent_desc{};
    if (r->persistent_index >= 0) {
        persistent = {resources[r->persistent_index], 0,
                      r->entry->exec_props.PersistentResourceSize};
        persistent_desc = {DML_BINDING_TYPE_BUFFER, &persistent};
        table->BindOutputs(1, &persistent_desc);
    }

    ID3D12DescriptorHeap *heaps[] = {heap};
    cmd->SetDescriptorHeaps(1, heaps);
    r->dml->recorder->RecordDispatch(cmd, r->entry->initializer.Get(),
                                     table.Get());
    return true;
}

static bool initialize_entry(fg_dml *dml, DmlEntry *entry)
{
    if (entry->initialized)
        return true;
    std::vector<pl_d3d12_buf_access> accesses;
    InitRecord record = {dml, entry, -1, -1};
    if (entry->init_props.TemporaryResourceSize) {
        record.temp_index = static_cast<int>(accesses.size());
        accesses.push_back({entry->temporary,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS});
    }
    if (entry->exec_props.PersistentResourceSize) {
        record.persistent_index = static_cast<int>(accesses.size());
        accesses.push_back({entry->persistent,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS});
    }
    struct pl_d3d12_record_params params{};
    params.buffers = accesses.data();
    params.num_buffers = static_cast<int>(accesses.size());
    params.descriptor_count = entry->descriptors;
    params.callback = record_init;
    params.priv = &record;
    bool ok = pl_d3d12_record_bufs(dml->ops->gpu, &params);
    entry->initialized = ok;
    return ok;
}

struct ExecRecord {
    fg_dml *dml;
    DmlEntry *entry;
    struct fg_conv_desc desc;
    int input_count;
    std::array<uint64_t, MAX_JOIN_INPUTS> input_bytes;
    uint64_t output_bytes;
    int temp_index;
    int persistent_index;
};

static bool record_exec(void *opaque, ID3D12GraphicsCommandList *cmd,
                        ID3D12Resource *const *resources,
                        ID3D12DescriptorHeap *heap,
                        D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                        D3D12_GPU_DESCRIPTOR_HANDLE gpu)
{
    auto *r = static_cast<ExecRecord *>(opaque);
    DML_BINDING_TABLE_DESC table_desc = {
        r->entry->compiled.Get(), cpu, gpu, r->entry->descriptors};
    ComPtr<IDMLBindingTable> table;
    if (!hr_ok(r->dml, r->dml->device->CreateBindingTable(
            &table_desc, IID_PPV_ARGS(&table)),
            "CreateBindingTable(execution)"))
        return false;

    uint64_t filter_bytes = static_cast<uint64_t>(r->desc.cout) *
        r->desc.kh * r->desc.kw * r->desc.cin * sizeof(float);
    uint64_t channel_bytes = static_cast<uint64_t>(r->desc.cout) *
        sizeof(float);
    std::array<DML_BUFFER_BINDING, MAX_JOIN_INPUTS + 3> buffers{};
    std::array<DML_BINDING_DESC, MAX_JOIN_INPUTS + 3> inputs{};
    int num_inputs = 0;
    for (int i = 0; i < r->input_count; i++) {
        buffers[num_inputs] = {resources[i], 0, r->input_bytes[i]};
        inputs[num_inputs] = {DML_BINDING_TYPE_BUFFER, &buffers[num_inputs]};
        num_inputs++;
    }
    int weights_index = r->input_count;
    buffers[num_inputs] = {
        resources[weights_index],
        static_cast<uint64_t>(r->desc.w_off) * sizeof(float), filter_bytes};
    inputs[num_inputs] = {DML_BINDING_TYPE_BUFFER, &buffers[num_inputs]};
    num_inputs++;
    buffers[num_inputs] = {
        resources[weights_index],
        static_cast<uint64_t>(r->desc.b_off) * sizeof(float), channel_bytes};
    inputs[num_inputs] = {DML_BINDING_TYPE_BUFFER, &buffers[num_inputs]};
    num_inputs++;
    if (r->desc.beta_off >= 0) {
        buffers[num_inputs] = {
            resources[weights_index],
            static_cast<uint64_t>(r->desc.beta_off) * sizeof(float),
            channel_bytes};
        inputs[num_inputs] = {DML_BINDING_TYPE_BUFFER, &buffers[num_inputs]};
        num_inputs++;
    }
    table->BindInputs(num_inputs, inputs.data());

    DML_BUFFER_BINDING output = {
        resources[r->input_count + 1], 0, r->output_bytes};
    DML_BINDING_DESC output_desc = {DML_BINDING_TYPE_BUFFER, &output};
    table->BindOutputs(1, &output_desc);

    DML_BUFFER_BINDING temporary{};
    DML_BINDING_DESC temporary_desc{};
    if (r->temp_index >= 0) {
        temporary = {resources[r->temp_index], 0,
                     r->entry->exec_props.TemporaryResourceSize};
        temporary_desc = {DML_BINDING_TYPE_BUFFER, &temporary};
        table->BindTemporaryResource(&temporary_desc);
    }
    DML_BUFFER_BINDING persistent{};
    DML_BINDING_DESC persistent_desc{};
    if (r->persistent_index >= 0) {
        persistent = {resources[r->persistent_index], 0,
                      r->entry->exec_props.PersistentResourceSize};
        persistent_desc = {DML_BINDING_TYPE_BUFFER, &persistent};
        table->BindPersistentResource(&persistent_desc);
    }

    ID3D12DescriptorHeap *heaps[] = {heap};
    cmd->SetDescriptorHeaps(1, heaps);
    r->dml->recorder->RecordDispatch(cmd, r->entry->compiled.Get(),
                                     table.Get());
    return true;
}

static void destroy_entry(fg_dml *dml, DmlEntry& entry)
{
    if (entry.persistent)
        pl_buf_destroy(dml->ops->gpu, &entry.persistent);
    if (entry.temporary)
        pl_buf_destroy(dml->ops->gpu, &entry.temporary);
}

extern "C" struct fg_dml *fg_dml_create(struct fg_ops *ops)
{
    try {
        auto dml = std::unique_ptr<fg_dml>(new (std::nothrow) fg_dml());
        if (!dml)
            return nullptr;
        dml->ops = ops;
        pl_d3d12 d3d12 = pl_d3d12_get(ops->gpu);
        if (!d3d12) {
            MP_ERR(ops, "DirectML requires the native D3D12 libplacebo "
                        "backend\n");
            return nullptr;
        }

        // Never search the current directory or PATH.
        dml->module = LoadLibraryExW(L"DirectML.dll", nullptr,
            LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dml->module) {
            MP_ERR(ops, "DirectML.dll is unavailable (Win32 error %lu)\n",
                   static_cast<unsigned long>(GetLastError()));
            return nullptr;
        }
        auto create_device = reinterpret_cast<DMLCreateDevice1Fn>(
            GetProcAddress(dml->module, "DMLCreateDevice1"));
        if (!create_device) {
            MP_ERR(ops, "DirectML.dll has no DMLCreateDevice1 entry point\n");
            FreeLibrary(dml->module);
            dml->module = nullptr;
            return nullptr;
        }
        if (!hr_ok(dml.get(), create_device(
                d3d12->device, DML_CREATE_DEVICE_FLAG_NONE,
                DML_FEATURE_LEVEL_1_0, IID_PPV_ARGS(&dml->device)),
                "DMLCreateDevice1") ||
            !hr_ok(dml.get(), dml->device->CreateCommandRecorder(
                IID_PPV_ARGS(&dml->recorder)), "CreateCommandRecorder"))
        {
            dml->recorder.Reset();
            dml->device.Reset();
            FreeLibrary(dml->module);
            dml->module = nullptr;
            return nullptr;
        }
        MP_INFO(ops, "frame generation backend: DirectML FP32, zero-copy, "
                     "one D3D12 DIRECT queue\n");
        return dml.release();
    } catch (const std::exception& e) {
        MP_ERR(ops, "DirectML initialization failed: %s\n", e.what());
        return nullptr;
    } catch (...) {
        MP_ERR(ops, "DirectML initialization failed\n");
        return nullptr;
    }
}

extern "C" void fg_dml_destroy(struct fg_dml **ptr)
{
    fg_dml *dml = *ptr;
    if (!dml)
        return;
    // DirectML dispatchables and descriptor metadata must outlive recorded GPU
    // work. Teardown/resize is the only blocking point; steady-state dispatch
    // remains entirely asynchronous on libplacebo's queue.
    pl_gpu_finish(dml->ops->gpu);
    for (auto& entry : dml->entries)
        destroy_entry(dml, *entry);
    dml->entries.clear();
    dml->recorder.Reset();
    dml->device.Reset();
    if (dml->module)
        FreeLibrary(dml->module);
    delete dml;
    *ptr = nullptr;
}

extern "C" uint64_t fg_dml_memory_bytes(const struct fg_dml *dml)
{
    if (!dml)
        return 0;
    uint64_t bytes = 0;
    for (const auto& entry : dml->entries) {
        if (entry->temporary)
            bytes += entry->temporary->params.size;
        if (entry->persistent)
            bytes += entry->persistent->params.size;
    }
    return bytes;
}

static bool conv2d_impl(struct fg_dml *dml, struct fg_tensor_buf *dst,
                        const struct fg_tensor_buf *const *srcs,
                        int num_srcs, const struct fg_conv_desc *desc)
{
    if (!dml || dml->failed || !dst || !srcs || num_srcs < 1 ||
        num_srcs > MAX_JOIN_INPUTS || !desc || !desc->weights)
        return false;
    try {
        if (num_srcs > 1 && desc->beta_off >= 0)
            return false;
        const struct fg_tensor_buf *first = srcs[0];
        if (!first || !first->buf || !dst->buf || desc->stride < 1)
            return false;
        int cin = 0;
        for (int i = 0; i < num_srcs; i++) {
            if (!srcs[i] || !srcs[i]->buf || srcs[i]->w != first->w ||
                srcs[i]->h != first->h)
                return false;
            cin += srcs[i]->c;
        }
        int ow = (first->w + 2 * desc->pad - desc->kw) / desc->stride + 1;
        int oh = (first->h + 2 * desc->pad - desc->kh) / desc->stride + 1;
        if (cin != desc->cin || dst->c != desc->cout ||
            dst->w != ow || dst->h != oh)
            return false;
        if (desc->beta_off >= 0 &&
            (first->w != dst->w || first->h != dst->h ||
             first->c != dst->c))
            return false;

        ConvKey key{};
        key.iw = first->w;
        key.ih = first->h;
        key.ow = dst->w;
        key.oh = dst->h;
        key.kh = desc->kh;
        key.kw = desc->kw;
        key.cin = desc->cin;
        key.cout = desc->cout;
        key.stride = desc->stride;
        key.pad = desc->pad;
        key.act = desc->act;
        key.residual = desc->beta_off >= 0;
        key.join_count = num_srcs > 1 ? num_srcs : 0;
        for (int i = 0; i < key.join_count; i++)
            key.join_channels[i] = srcs[i]->c;
        DmlEntry *entry = find_entry(dml, key);
        if (!entry || !initialize_entry(dml, entry))
            return false;

        uint64_t output_bytes = static_cast<uint64_t>(dst->w) * dst->h *
                                 dst->c * sizeof(float);
        uint64_t filter_bytes = static_cast<uint64_t>(desc->cout) *
            desc->kh * desc->kw * desc->cin * sizeof(float);
        uint64_t channel_bytes = static_cast<uint64_t>(desc->cout) *
            sizeof(float);
        if (desc->w_off < 0 || desc->b_off < 0 || desc->beta_off < -1)
            return false;
        uint64_t weight_size = desc->weights->params.size;
        uint64_t weight_end = static_cast<uint64_t>(desc->w_off) * 4 +
                              filter_bytes;
        uint64_t bias_end = static_cast<uint64_t>(desc->b_off) * 4 +
                            channel_bytes;
        uint64_t beta_end = desc->beta_off >= 0
            ? static_cast<uint64_t>(desc->beta_off) * 4 + channel_bytes : 0;
        if (weight_end > weight_size ||
            bias_end > weight_size || beta_end > weight_size ||
            ((desc->w_off | desc->b_off |
              std::max(desc->beta_off, 0)) & 3))
        {
            MP_ERR(dml->ops, "DirectML: invalid or unaligned weight binding\n");
            dml->failed = true;
            return false;
        }

        std::vector<pl_d3d12_buf_access> accesses;
        accesses.reserve(num_srcs + 4);
        ExecRecord record{};
        record.dml = dml;
        record.entry = entry;
        record.desc = *desc;
        record.input_count = num_srcs;
        record.output_bytes = output_bytes;
        record.temp_index = -1;
        record.persistent_index = -1;
        for (int i = 0; i < num_srcs; i++) {
            record.input_bytes[i] = static_cast<uint64_t>(srcs[i]->w) *
                                    srcs[i]->h * srcs[i]->c * sizeof(float);
            accesses.push_back({srcs[i]->buf,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS});
        }
        accesses.push_back({desc->weights,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS});
        accesses.push_back({dst->buf,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS});
        if (entry->exec_props.TemporaryResourceSize) {
            record.temp_index = static_cast<int>(accesses.size());
            accesses.push_back({entry->temporary,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS});
        }
        if (entry->exec_props.PersistentResourceSize) {
            record.persistent_index = static_cast<int>(accesses.size());
            accesses.push_back({entry->persistent,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS});
        }

        pl_timer timer = fg_prof_timer(
            dml->ops, "dml %sconv2d %dx%d %d->%d k%d s%d%s",
            num_srcs > 1 ? "join+" : "",
            dst->w, dst->h, desc->cin, desc->cout, desc->kw, desc->stride,
            desc->beta_off >= 0 ? " residual" : "");
        struct pl_d3d12_record_params params{};
        params.buffers = accesses.data();
        params.num_buffers = static_cast<int>(accesses.size());
        params.descriptor_count = entry->descriptors;
        params.timer = timer;
        params.callback = record_exec;
        params.priv = &record;
        bool ok = pl_d3d12_record_bufs(dml->ops->gpu, &params);
        if (!ok)
            dml->failed = true;
        return ok;
    } catch (const std::exception& e) {
        MP_ERR(dml->ops, "DirectML convolution failed: %s\n", e.what());
        dml->failed = true;
        return false;
    } catch (...) {
        MP_ERR(dml->ops, "DirectML convolution failed\n");
        dml->failed = true;
        return false;
    }
}

extern "C" bool fg_dml_conv2d(struct fg_dml *dml,
                               struct fg_tensor_buf *dst,
                               const struct fg_tensor_buf *src,
                               const struct fg_conv_desc *desc)
{
    const struct fg_tensor_buf *srcs[] = {src};
    return conv2d_impl(dml, dst, srcs, 1, desc);
}

extern "C" bool fg_dml_conv2d_join(
    struct fg_dml *dml, struct fg_tensor_buf *dst,
    const struct fg_tensor_buf *const *srcs, int num_srcs,
    const struct fg_conv_desc *desc)
{
    if (num_srcs < 2)
        return false;
    return conv2d_impl(dml, dst, srcs, num_srcs, desc);
}
