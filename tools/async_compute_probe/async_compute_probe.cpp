// async_compute_probe.cpp — T-1594【研究】非同期 compute の捨てる試作(main の土台の共通部分に足さない。D-532)。
// シミュ風の整数の compute を COMPUTE キューで、描画風の画面いっぱいの PS を DIRECT キュー(優先度 HIGH = 窓と同じ)で同時に投げ、
//   ① GPU の上で重なるか: 2 つのキューのタイムスタンプを GetClockCalibration で CPU の時計に揃え、重なった時間と合計の時間(最初の始まり〜最後の終わり)を、
//      同じキューに続けて積んだ時(SameQueue)と比べる
//   ② 別のキューでも結果が同じか(D-709 = 同じ機械・同じ入力で同じ結果): シミュの結果のハッシュを毎フレーム比べる(T-0098 の局所の配列の形も入れる)
// データ: 描画 = alu(PS の sin/cos の回し)/ rop(混ぜ書きを重ねる = 帯域)。シミュ = wide(GPU を埋める ALU)/ chain(16 グループ × 64 回の連鎖 = 狭い)/
//         local(局所の配列)/ stream(32 MiB を読んで書く)。回す数は単独の時間が --render-ms / --sim-ms になるように最初に合わせる。
// 出力: 標準出力に組ごとの行・<out>/async_probe.csv。
// 使い方: async_compute_probe [--frames n(31)] [--soak n(300)] [--render-ms x(10)] [--sim-ms x(4)] [--warp] [--out フォルダ(既定は BICAMERAL_OUT か .)]
#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/queue.h"
#include "gpu/resources.h"

using namespace bicameral;
namespace fs = std::filesystem;

namespace {

    constexpr uint32_t STREAM_COUNT = 8u * 1024u * 1024u;  // 帯域の組の要素の数(32 MiB × 2)
    constexpr uint32_t WIDE_GROUP = 256;                   // InitCs・StreamCs・HashCs
    constexpr uint32_t NARROW_GROUP = 64;                  // AluCs・LocalCs
    constexpr uint32_t SEED = 0x1594u;
    constexpr DXGI_FORMAT TARGET_FORMAT = DXGI_FORMAT_R16G16B16A16_FLOAT;

    // --- 起動の引数 ---
    struct Options {
        uint32_t frames = 31;
        uint32_t soak = 300;
        double renderTargetMs = 10.0;
        double simTargetMs = 4.0;
        uint32_t width = 2560;
        uint32_t height = 1440;
        gpu::AdapterKind adapter = gpu::AdapterKind::Hardware;
        fs::path outputDirectory = ".";
    };

    // --- 仕事の形 ---
    enum class SimKind : uint8_t { Alu, Local, Stream };

    struct SimSpec {
        const char* name = "";
        SimKind kind = SimKind::Alu;
        uint32_t count = 0;       // 要素の数
        uint32_t dispatches = 1;  // Dispatch の数(帯域の組はパスの数 = 偶数)
        uint32_t iterations = 1;  // 1 要素の回す数(帯域の組は使わない)
    };

    struct RenderSpec {
        const char* name = "";
        bool blend = false;
        uint32_t draws = 1;
        uint32_t iterations = 1;
    };

    enum class Mode : uint8_t { RenderOnly, SimOnly, SameQueue, CrossSerial, AsyncSimFirst, AsyncRenderFirst };
    constexpr std::array<Mode, 6> MODES = {Mode::RenderOnly,  Mode::SimOnly,       Mode::SameQueue,
                                           Mode::CrossSerial, Mode::AsyncSimFirst, Mode::AsyncRenderFirst};

    const char* ModeName(Mode mode) {
        switch (mode) {
            case Mode::RenderOnly: return "render_only";
            case Mode::SimOnly: return "sim_only";
            case Mode::SameQueue: return "same_queue";
            case Mode::CrossSerial: return "cross_serial";
            case Mode::AsyncSimFirst: return "async_sim_first";
            case Mode::AsyncRenderFirst: return "async_render_first";
        }
        return "?";
    }

    std::optional<std::string> EnvironmentValue(const char* name) {
        char* value = nullptr;
        size_t length = 0;
        if (_dupenv_s(&value, &length, name) != 0 || value == nullptr)
            return std::nullopt;

        std::string result(value);
        std::free(value);
        return result;
    }

    Options ParseOptions(int argc, char** argv) {
        Options options;
        if (const auto out = EnvironmentValue("BICAMERAL_OUT"))
            options.outputDirectory = *out;

        for (int index = 1; index < argc; ++index) {
            const std::string_view argument = argv[index];
            const bool hasValue = index + 1 < argc;
            if (argument == "--frames" && hasValue)
                options.frames = static_cast<uint32_t>(std::atoi(argv[++index]));
            else if (argument == "--soak" && hasValue)
                options.soak = static_cast<uint32_t>(std::atoi(argv[++index]));
            else if (argument == "--render-ms" && hasValue)
                options.renderTargetMs = std::atof(argv[++index]);
            else if (argument == "--sim-ms" && hasValue)
                options.simTargetMs = std::atof(argv[++index]);
            else if (argument == "--out" && hasValue)
                options.outputDirectory = argv[++index];
            else if (argument == "--warp")
                options.adapter = gpu::AdapterKind::Warp;
        }
        return options;
    }

    // --- パイプライン ---
    struct Pipelines {
        ComPtr<ID3D12RootSignature> root;
        ComPtr<ID3D12PipelineState> init;
        ComPtr<ID3D12PipelineState> alu;
        ComPtr<ID3D12PipelineState> local;
        ComPtr<ID3D12PipelineState> stream;
        ComPtr<ID3D12PipelineState> hash;
        ComPtr<ID3D12PipelineState> renderOpaque;
        ComPtr<ID3D12PipelineState> renderBlend;
    };

    // ルート: [0] b0 のルート定数 4 語・[1..3] u0..u2 のルートの UAV(計算と描画で同じ署名)
    ComPtr<ID3D12RootSignature> CreateRoot(ID3D12Device* device) {
        std::array<D3D12_ROOT_PARAMETER, 4> parameters{};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[0].Constants = {.ShaderRegister = 0, .RegisterSpace = 0, .Num32BitValues = 4};
        parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        for (uint32_t index = 0; index < 3; ++index) {
            parameters[index + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            parameters[index + 1].Descriptor = {.ShaderRegister = index, .RegisterSpace = 0};
            parameters[index + 1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }

        D3D12_ROOT_SIGNATURE_DESC description{};
        description.NumParameters = static_cast<UINT>(parameters.size());
        description.pParameters = parameters.data();

        ComPtr<ID3DBlob> blob;
        ComPtr<ID3DBlob> errors;
        if (FAILED(D3D12SerializeRootSignature(&description, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)))
            return nullptr;

        ComPtr<ID3D12RootSignature> root;
        if (FAILED(
                device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))))
            return nullptr;

        return root;
    }

    ComPtr<ID3D12PipelineState> CreateCompute(ID3D12Device* device, ID3D12RootSignature* root, const char* entry) {
        const auto bytecode = gpu::LoadShader(std::string("async_probe/") + entry + ".cso");
        if (!bytecode) {
            std::printf("シェーダーを読めない: %s\n", bytecode.error().c_str());
            return nullptr;
        }
        return gpu::CreateComputePipeline(device, root, *bytecode);
    }

    ComPtr<ID3D12PipelineState> CreateRender(ID3D12Device* device, ID3D12RootSignature* root, bool blend) {
        const auto vertex = gpu::LoadShader("async_probe/FullVs.cso");
        const auto pixel = gpu::LoadShader("async_probe/RenderPs.cso");
        if (!vertex || !pixel)
            return nullptr;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC description{};
        description.pRootSignature = root;
        description.VS = {vertex->data(), vertex->size()};
        description.PS = {pixel->data(), pixel->size()};
        description.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        if (blend) {
            auto& target = description.BlendState.RenderTarget[0];
            target.BlendEnable = TRUE;
            target.SrcBlend = D3D12_BLEND_ONE;
            target.DestBlend = D3D12_BLEND_ONE;
            target.BlendOp = D3D12_BLEND_OP_ADD;
            target.SrcBlendAlpha = D3D12_BLEND_ONE;
            target.DestBlendAlpha = D3D12_BLEND_ONE;
            target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
        description.SampleMask = UINT_MAX;
        description.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        description.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        description.RasterizerState.DepthClipEnable = TRUE;
        description.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        description.NumRenderTargets = 1;
        description.RTVFormats[0] = TARGET_FORMAT;
        description.SampleDesc.Count = 1;

        ComPtr<ID3D12PipelineState> pipeline;
        if (FAILED(device->CreateGraphicsPipelineState(&description, IID_PPV_ARGS(&pipeline))))
            return nullptr;

        return pipeline;
    }

    std::optional<Pipelines> CreatePipelines(ID3D12Device* device) {
        Pipelines pipelines;
        pipelines.root = CreateRoot(device);
        if (!pipelines.root)
            return std::nullopt;

        ID3D12RootSignature* root = pipelines.root.Get();
        pipelines.init = CreateCompute(device, root, "InitCs");
        pipelines.alu = CreateCompute(device, root, "AluCs");
        pipelines.local = CreateCompute(device, root, "LocalCs");
        pipelines.stream = CreateCompute(device, root, "StreamCs");
        pipelines.hash = CreateCompute(device, root, "HashCs");
        pipelines.renderOpaque = CreateRender(device, root, false);
        pipelines.renderBlend = CreateRender(device, root, true);
        if (!pipelines.init || !pipelines.alu || !pipelines.local || !pipelines.stream || !pipelines.hash ||
            !pipelines.renderOpaque || !pipelines.renderBlend)
            return std::nullopt;

        return pipelines;
    }

    // --- リソース(シミュの作業のバッファ・ハッシュ・描画先) ---
    struct Resources {
        ComPtr<ID3D12Resource> bufferA;
        ComPtr<ID3D12Resource> bufferB;
        ComPtr<ID3D12Resource> hash;
        ComPtr<ID3D12Resource> target;
        ComPtr<ID3D12DescriptorHeap> targetHeap;
        D3D12_CPU_DESCRIPTOR_HANDLE targetView{};
        uint32_t width = 0;
        uint32_t height = 0;
    };

    std::optional<Resources> CreateResources(ID3D12Device* device, uint32_t width, uint32_t height) {
        Resources resources;
        resources.width = width;
        resources.height = height;
        resources.bufferA = gpu::CreateBuffer(device, uint64_t{STREAM_COUNT} * 4, gpu::BufferKind::UnorderedAccess);
        resources.bufferB = gpu::CreateBuffer(device, uint64_t{STREAM_COUNT} * 4, gpu::BufferKind::UnorderedAccess);
        resources.hash = gpu::CreateBuffer(device, 256, gpu::BufferKind::UnorderedAccess);
        if (!resources.bufferA || !resources.bufferB || !resources.hash)
            return std::nullopt;

        const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        description.Width = width;
        description.Height = height;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.Format = TARGET_FORMAT;
        description.SampleDesc.Count = 1;
        description.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE clear{.Format = TARGET_FORMAT};
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description,
                                                   D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
                                                   IID_PPV_ARGS(&resources.target))))
            return std::nullopt;

        const D3D12_DESCRIPTOR_HEAP_DESC heapDescription{.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
        if (FAILED(device->CreateDescriptorHeap(&heapDescription, IID_PPV_ARGS(&resources.targetHeap))))
            return std::nullopt;

        resources.targetView = resources.targetHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(resources.target.Get(), nullptr, resources.targetView);
        return resources;
    }

    // --- 1 本のコマンドリストと、その時刻・ハッシュの読み戻し ---
    struct Work {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12QueryHeap> stamps;
        ComPtr<ID3D12Resource> stampReadback;
        ComPtr<ID3D12Resource> hashReadback;
    };

    std::optional<Work> CreateWork(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type) {
        Work work;
        if (FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&work.allocator))))
            return std::nullopt;
        if (FAILED(device->CreateCommandList(0, type, work.allocator.Get(), nullptr, IID_PPV_ARGS(&work.list))))
            return std::nullopt;

        work.list->Close();
        const D3D12_QUERY_HEAP_DESC heap{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = 2};
        if (FAILED(device->CreateQueryHeap(&heap, IID_PPV_ARGS(&work.stamps))))
            return std::nullopt;

        work.stampReadback = gpu::CreateBuffer(device, 256, gpu::BufferKind::Readback);
        work.hashReadback = gpu::CreateBuffer(device, 256, gpu::BufferKind::Readback);
        if (!work.stampReadback || !work.hashReadback)
            return std::nullopt;

        return work;
    }

    void BeginWork(Work& work) {
        work.allocator->Reset();
        work.list->Reset(work.allocator.Get(), nullptr);
        work.list->EndQuery(work.stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    }

    void EndWork(Work& work) {
        work.list->EndQuery(work.stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        work.list->ResolveQueryData(work.stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, work.stampReadback.Get(), 0);
        work.list->Close();
    }

    uint32_t GroupCount(uint32_t count, uint32_t groupSize) {
        return (count + groupSize - 1) / groupSize;
    }

    void RecordRender(Work& work, const Pipelines& pipelines, const Resources& resources, const RenderSpec& spec) {
        BeginWork(work);
        ID3D12GraphicsCommandList* list = work.list.Get();
        list->SetGraphicsRootSignature(pipelines.root.Get());
        list->SetPipelineState(spec.blend ? pipelines.renderBlend.Get() : pipelines.renderOpaque.Get());
        list->OMSetRenderTargets(1, &resources.targetView, FALSE, nullptr);

        const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(resources.width), static_cast<float>(resources.height),
                                      0, 1};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(resources.width), static_cast<LONG>(resources.height)};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        for (uint32_t draw = 0; draw < spec.draws; ++draw) {
            const std::array<uint32_t, 4> constants = {spec.iterations, 0, draw, 0};
            list->SetGraphicsRoot32BitConstants(0, 4, constants.data(), 0);
            list->DrawInstanced(3, 1, 0, 0);
        }
        EndWork(work);
    }

    void SetConstants(ID3D12GraphicsCommandList* list, uint32_t iterations, uint32_t count) {
        const std::array<uint32_t, 4> constants = {iterations, count, SEED, 0};
        list->SetComputeRoot32BitConstants(0, 4, constants.data(), 0);
    }

    void RecordSim(Work& work, const Pipelines& pipelines, const Resources& resources, const SimSpec& spec) {
        BeginWork(work);
        ID3D12GraphicsCommandList* list = work.list.Get();
        list->SetComputeRootSignature(pipelines.root.Get());
        list->SetComputeRootUnorderedAccessView(1, resources.bufferA->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, resources.bufferB->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(3, resources.hash->GetGPUVirtualAddress());

        // --- 毎フレーム同じ初期値から ---
        const std::array<D3D12_RESOURCE_BARRIER, 3> barriers = {gpu::UavBarrier(resources.bufferA.Get()),
                                                                gpu::UavBarrier(resources.bufferB.Get()),
                                                                gpu::UavBarrier(resources.hash.Get())};
        list->SetPipelineState(pipelines.init.Get());
        SetConstants(list, 0, spec.count);
        list->Dispatch(GroupCount(spec.count, WIDE_GROUP), 1, 1);
        list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

        // --- 仕事 ---
        if (spec.kind == SimKind::Stream) {
            list->SetPipelineState(pipelines.stream.Get());
            for (uint32_t pass = 0; pass < spec.dispatches; ++pass) {
                const bool even = (pass % 2) == 0;
                ID3D12Resource* source = even ? resources.bufferA.Get() : resources.bufferB.Get();
                ID3D12Resource* destination = even ? resources.bufferB.Get() : resources.bufferA.Get();
                list->SetComputeRootUnorderedAccessView(1, source->GetGPUVirtualAddress());
                list->SetComputeRootUnorderedAccessView(2, destination->GetGPUVirtualAddress());
                SetConstants(list, pass, spec.count);
                list->Dispatch(GroupCount(spec.count, WIDE_GROUP), 1, 1);
                list->ResourceBarrier(2, barriers.data());
            }
            list->SetComputeRootUnorderedAccessView(1, resources.bufferA->GetGPUVirtualAddress());
        } else {
            list->SetPipelineState(spec.kind == SimKind::Local ? pipelines.local.Get() : pipelines.alu.Get());
            for (uint32_t dispatch = 0; dispatch < spec.dispatches; ++dispatch) {
                SetConstants(list, spec.iterations, spec.count);
                list->Dispatch(GroupCount(spec.count, NARROW_GROUP), 1, 1);
                list->ResourceBarrier(1, barriers.data());
            }
        }

        // --- 結果のハッシュ(時刻の外 = 測る仕事に入れない) ---
        list->EndQuery(work.stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
        list->SetPipelineState(pipelines.hash.Get());
        SetConstants(list, 0, spec.count);
        list->Dispatch(GroupCount(spec.count, WIDE_GROUP), 1, 1);
        const D3D12_RESOURCE_BARRIER toCopy = gpu::Transition(
            resources.hash.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &toCopy);
        list->CopyBufferRegion(work.hashReadback.Get(), 0, resources.hash.Get(), 0, 8);
        list->ResolveQueryData(work.stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, work.stampReadback.Get(), 0);
        list->Close();
    }

    // --- 時刻(キューの時刻 → CPU の時計の ms) ---
    struct Interval {
        double beginMs = 0;
        double endMs = 0;
        [[nodiscard]] double Duration() const { return endMs - beginMs; }
    };

    template <typename T>
    std::array<T, 2> ReadPair(ID3D12Resource* readback) {
        std::array<T, 2> values{};
        void* mapped = nullptr;
        const D3D12_RANGE range{0, sizeof(values)};
        if (SUCCEEDED(readback->Map(0, &range, &mapped))) {
            std::memcpy(values.data(), mapped, sizeof(values));
            const D3D12_RANGE written{0, 0};
            readback->Unmap(0, &written);
        }
        return values;
    }

    Interval ReadInterval(const Work& work, const gpu::Queue& queue) {
        const auto stamps = ReadPair<uint64_t>(work.stampReadback.Get());
        uint64_t gpuNow = 0;
        uint64_t cpuNow = 0;
        queue.Native()->GetClockCalibration(&gpuNow, &cpuNow);

        LARGE_INTEGER cpuFrequency{};
        QueryPerformanceFrequency(&cpuFrequency);
        const double gpuFrequency = static_cast<double>(queue.TimestampFrequency());
        const double cpuMs = static_cast<double>(cpuNow) * 1000.0 / static_cast<double>(cpuFrequency.QuadPart);
        const auto toMs = [&](uint64_t stamp) {
            return cpuMs + static_cast<double>(static_cast<int64_t>(stamp - gpuNow)) * 1000.0 / gpuFrequency;
        };
        return {.beginMs = toMs(stamps[0]), .endMs = toMs(stamps[1])};
    }

    double NowMs() {
        LARGE_INTEGER counter{};
        LARGE_INTEGER frequency{};
        QueryPerformanceCounter(&counter);
        QueryPerformanceFrequency(&frequency);
        return static_cast<double>(counter.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart);
    }

    // --- 1 フレーム ---
    struct Sample {
        double wallMs = 0;
        std::optional<Interval> render;
        std::optional<Interval> sim;
        std::array<uint32_t, 2> hash{};
    };

    struct Context {
        gpu::Queue* direct = nullptr;
        gpu::Queue* compute = nullptr;
        Work* render = nullptr;
        Work* simCompute = nullptr;  // COMPUTE キュー用
        Work* simDirect = nullptr;   // 同じキュー(DIRECT)用
    };

    Sample RunFrame(Context& context, Mode mode) {
        ID3D12CommandList* render = context.render->list.Get();
        ID3D12CommandList* simCompute = context.simCompute->list.Get();
        ID3D12CommandList* simDirect = context.simDirect->list.Get();
        uint64_t directDone = 0;
        uint64_t computeDone = 0;

        const double start = NowMs();
        switch (mode) {
            case Mode::RenderOnly: directDone = context.direct->Submit(render); break;
            case Mode::SimOnly: computeDone = context.compute->Submit(simCompute); break;
            case Mode::SameQueue: {
                const std::array<ID3D12CommandList*, 2> lists = {render, simDirect};
                directDone = context.direct->Submit(lists);
                break;
            }
            case Mode::CrossSerial:
                computeDone = context.compute->Submit(simCompute);
                context.direct->GpuWait(*context.compute, computeDone);
                directDone = context.direct->Submit(render);
                break;
            case Mode::AsyncSimFirst:
                computeDone = context.compute->Submit(simCompute);
                directDone = context.direct->Submit(render);
                break;
            case Mode::AsyncRenderFirst:
                directDone = context.direct->Submit(render);
                computeDone = context.compute->Submit(simCompute);
                break;
        }
        if (directDone != 0)
            context.direct->WaitCpu(directDone);
        if (computeDone != 0)
            context.compute->WaitCpu(computeDone);

        Sample sample;
        sample.wallMs = NowMs() - start;
        if (mode != Mode::SimOnly)
            sample.render = ReadInterval(*context.render, *context.direct);

        if (mode == Mode::SameQueue) {
            sample.sim = ReadInterval(*context.simDirect, *context.direct);
            sample.hash = ReadPair<uint32_t>(context.simDirect->hashReadback.Get());
        } else if (mode != Mode::RenderOnly) {
            sample.sim = ReadInterval(*context.simCompute, *context.compute);
            sample.hash = ReadPair<uint32_t>(context.simCompute->hashReadback.Get());
        }
        return sample;
    }

    double Median(std::vector<double> values) {
        if (values.empty())
            return 0;

        std::ranges::sort(values);
        return values[values.size() / 2];
    }

    // --- 単独の時間が目標に合うように回す数を合わせる ---
    struct Builders {
        ID3D12Device* device = nullptr;
        const Pipelines* pipelines = nullptr;
        const Resources* resources = nullptr;
    };

    double MeasureAlone(Context& context, Mode mode) {
        std::vector<double> durations;
        for (int repeat = 0; repeat < 5; ++repeat) {
            const Sample sample = RunFrame(context, mode);
            durations.push_back(mode == Mode::RenderOnly ? sample.render->Duration() : sample.sim->Duration());
        }
        return Median(durations);
    }

    uint32_t Scaled(uint32_t value, double measuredMs, double targetMs) {
        if (measuredMs < 0.05)
            return value * 16;

        const double scaled = std::round(static_cast<double>(value) * targetMs / measuredMs);
        return static_cast<uint32_t>(std::clamp(scaled, 1.0, 1.0e7));
    }

    void FitRender(Context& context, const Builders& builders, RenderSpec& spec, double targetMs) {
        for (int round = 0; round < 8; ++round) {
            RecordRender(*context.render, *builders.pipelines, *builders.resources, spec);
            const double measured = MeasureAlone(context, Mode::RenderOnly);
            if (std::abs(measured - targetMs) < targetMs * 0.05)
                return;

            if (spec.blend)
                spec.draws = Scaled(spec.draws, measured, targetMs);
            else
                spec.iterations = Scaled(spec.iterations, measured, targetMs);
        }
        RecordRender(*context.render, *builders.pipelines, *builders.resources, spec);
    }

    void RecordBothSims(Context& context, const Builders& builders, const SimSpec& spec) {
        RecordSim(*context.simCompute, *builders.pipelines, *builders.resources, spec);
        RecordSim(*context.simDirect, *builders.pipelines, *builders.resources, spec);
    }

    void FitSim(Context& context, const Builders& builders, SimSpec& spec, double targetMs) {
        for (int round = 0; round < 8; ++round) {
            RecordBothSims(context, builders, spec);
            const double measured = MeasureAlone(context, Mode::SimOnly);
            if (std::abs(measured - targetMs) < targetMs * 0.05)
                return;

            if (spec.kind == SimKind::Stream)
                spec.dispatches = std::max(2u, (Scaled(spec.dispatches, measured, targetMs) + 1) / 2 * 2);
            else
                spec.iterations = Scaled(spec.iterations, measured, targetMs);
        }
        RecordBothSims(context, builders, spec);
    }

    // --- 組ごとの結果 ---
    struct ComboResult {
        double renderAloneMs = 0;
        double simAloneMs = 0;
        std::array<double, MODES.size()> spanMs{};     // 最初の始まり〜最後の終わり(GPU の時刻)
        std::array<double, MODES.size()> wallMs{};     // 投げてから両方のフェンスが届くまで(CPU)
        std::array<double, MODES.size()> overlapMs{};  // 2 つの仕事が重なった時間
        std::array<double, MODES.size()> renderMs{};   // その形での描画の長さ
        std::array<double, MODES.size()> simMs{};
        uint32_t hashMismatches = 0;
        std::array<uint32_t, 2> hash{};
    };

    ComboResult MeasureCombo(Context& context, uint32_t frames) {
        std::array<std::vector<double>, MODES.size()> spans;
        std::array<std::vector<double>, MODES.size()> walls;
        std::array<std::vector<double>, MODES.size()> overlaps;
        std::array<std::vector<double>, MODES.size()> renders;
        std::array<std::vector<double>, MODES.size()> sims;
        ComboResult result;
        bool haveHash = false;

        for (uint32_t frame = 0; frame < frames + 3; ++frame) {
            for (size_t index = 0; index < MODES.size(); ++index) {
                const Sample sample = RunFrame(context, MODES[index]);
                if (sample.sim) {
                    if (!haveHash) {
                        result.hash = sample.hash;
                        haveHash = true;
                    } else if (sample.hash != result.hash) {
                        ++result.hashMismatches;
                    }
                }
                if (frame < 3)
                    continue;  // 暖機

                double begin = 1e300;
                double end = -1e300;
                for (const auto& interval : {sample.render, sample.sim}) {
                    if (!interval)
                        continue;
                    begin = std::min(begin, interval->beginMs);
                    end = std::max(end, interval->endMs);
                }
                spans[index].push_back(end - begin);
                walls[index].push_back(sample.wallMs);
                if (sample.render)
                    renders[index].push_back(sample.render->Duration());
                if (sample.sim)
                    sims[index].push_back(sample.sim->Duration());
                if (sample.render && sample.sim) {
                    const double overlap = std::min(sample.render->endMs, sample.sim->endMs) -
                                           std::max(sample.render->beginMs, sample.sim->beginMs);
                    overlaps[index].push_back(std::max(0.0, overlap));
                }
            }
        }

        for (size_t index = 0; index < MODES.size(); ++index) {
            result.spanMs[index] = Median(spans[index]);
            result.wallMs[index] = Median(walls[index]);
            result.overlapMs[index] = Median(overlaps[index]);
            result.renderMs[index] = Median(renders[index]);
            result.simMs[index] = Median(sims[index]);
        }
        result.renderAloneMs = result.renderMs[0];
        result.simAloneMs = result.simMs[1];
        return result;
    }

    // 長く回して、別のキューで描画と重ねてもハッシュが変わらないかを見る(T-0098 の再来の見張り)
    uint32_t Soak(Context& context, uint32_t frames, const std::array<uint32_t, 2>& expected) {
        uint32_t mismatches = 0;
        for (uint32_t frame = 0; frame < frames; ++frame) {
            const Mode mode = (frame % 2) == 0 ? Mode::AsyncSimFirst : Mode::AsyncRenderFirst;
            if (RunFrame(context, mode).hash != expected)
                ++mismatches;
        }
        return mismatches;
    }

    constexpr size_t SAME = 2;
    constexpr size_t ASYNC_SIM_FIRST = 4;
    constexpr size_t ASYNC_RENDER_FIRST = 5;

    void PrintCombo(std::ofstream& csv, const RenderSpec& render, const SimSpec& sim, const ComboResult& result,
                    uint32_t soakMismatches, uint32_t soakFrames) {
        const double bestAsync = std::min(result.spanMs[ASYNC_SIM_FIRST], result.spanMs[ASYNC_RENDER_FIRST]);
        const double gain = 1.0 - bestAsync / result.spanMs[SAME];
        std::printf(
            "[combo] render=%s(draws %u iters %u) sim=%s(count %u dispatches %u iters %u) | alone render %.2f sim %.2f "
            "| "
            "same %.2f cross %.2f asyncS %.2f asyncR %.2f ms | overlap S %.2f R %.2f | render under async S %.2f R "
            "%.2f | "
            "sim under async S %.2f R %.2f | gain %.1f%% | wall same %.2f asyncS %.2f | hash %08x%08x mismatches %u "
            "soak %u/%u\n",
            render.name, render.draws, render.iterations, sim.name, sim.count, sim.dispatches, sim.iterations,
            result.renderAloneMs, result.simAloneMs, result.spanMs[SAME], result.spanMs[3],
            result.spanMs[ASYNC_SIM_FIRST], result.spanMs[ASYNC_RENDER_FIRST], result.overlapMs[ASYNC_SIM_FIRST],
            result.overlapMs[ASYNC_RENDER_FIRST], result.renderMs[ASYNC_SIM_FIRST], result.renderMs[ASYNC_RENDER_FIRST],
            result.simMs[ASYNC_SIM_FIRST], result.simMs[ASYNC_RENDER_FIRST], gain * 100.0, result.wallMs[SAME],
            result.wallMs[ASYNC_SIM_FIRST], result.hash[0], result.hash[1], result.hashMismatches, soakMismatches,
            soakFrames);

        csv << render.name << ',' << sim.name << ',' << result.renderAloneMs << ',' << result.simAloneMs;
        for (size_t index = 0; index < MODES.size(); ++index)
            csv << ',' << result.spanMs[index] << ',' << result.overlapMs[index] << ',' << result.renderMs[index] << ','
                << result.simMs[index] << ',' << result.wallMs[index];
        csv << ',' << gain << ',' << result.hashMismatches << ',' << soakMismatches << '\n';
    }

    void WriteHeader(std::ofstream& csv) {
        csv << "render,sim,render_alone_ms,sim_alone_ms";
        for (const Mode mode : MODES) {
            const std::string name = ModeName(mode);
            csv << ',' << name << "_span," << name << "_overlap," << name << "_render," << name << "_sim," << name
                << "_wall";
        }
        csv << ",gain,hash_mismatches,soak_mismatches\n";
    }

    int Run(int argc, char** argv) {
        const Options options = ParseOptions(argc, argv);
        fs::create_directories(options.outputDirectory);

        auto device = gpu::Device::Create(options.adapter);
        if (!device) {
            std::printf("デバイスを作れない: %s\n", device.error().c_str());
            return 1;
        }

        ID3D12Device5* native = device->Get();
        auto direct = gpu::Queue::Create(native, D3D12_COMMAND_LIST_TYPE_DIRECT, L"ProbeRender",
                                         D3D12_COMMAND_QUEUE_PRIORITY_HIGH);
        auto compute = gpu::Queue::Create(native, D3D12_COMMAND_LIST_TYPE_COMPUTE, L"ProbeSim");
        auto pipelines = CreatePipelines(native);
        auto resources = CreateResources(native, options.width, options.height);
        auto renderWork = CreateWork(native, D3D12_COMMAND_LIST_TYPE_DIRECT);
        auto simCompute = CreateWork(native, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        auto simDirect = CreateWork(native, D3D12_COMMAND_LIST_TYPE_DIRECT);
        if (!direct || !compute || !pipelines || !resources || !renderWork || !simCompute || !simDirect) {
            std::printf("キュー・パイプライン・リソースを作れない\n");
            return 1;
        }

        Context context{.direct = &*direct,
                        .compute = &*compute,
                        .render = &*renderWork,
                        .simCompute = &*simCompute,
                        .simDirect = &*simDirect};
        const Builders builders{.device = native, .pipelines = &*pipelines, .resources = &*resources};

        std::vector<RenderSpec> renders = {
            {.name = "alu", .blend = false, .draws = 1, .iterations = 16},
            {.name = "rop", .blend = true, .draws = 1, .iterations = 1},
        };
        std::vector<SimSpec> sims = {
            {.name = "wide", .kind = SimKind::Alu, .count = 1024 * 64, .dispatches = 1, .iterations = 256},
            {.name = "chain", .kind = SimKind::Alu, .count = 16 * 64, .dispatches = 64, .iterations = 16},
            {.name = "local", .kind = SimKind::Local, .count = 256 * 64, .dispatches = 1, .iterations = 256},
            {.name = "stream", .kind = SimKind::Stream, .count = STREAM_COUNT, .dispatches = 2, .iterations = 0},
        };

        // --- 回す数を合わせる(描画は単独で --render-ms、シミュは単独で --sim-ms) ---
        RecordBothSims(context, builders, sims[0]);
        for (RenderSpec& render : renders)
            FitRender(context, builders, render, options.renderTargetMs);
        for (SimSpec& sim : sims)
            FitSim(context, builders, sim, options.simTargetMs);

        std::ofstream csv(options.outputDirectory / "async_probe.csv");
        WriteHeader(csv);
        std::printf("adapter=%s target render %.1f ms sim %.1f ms frames %u soak %u\n",
                    gpu::AdapterKindName(options.adapter), options.renderTargetMs, options.simTargetMs, options.frames,
                    options.soak);

        uint32_t totalMismatches = 0;
        for (const RenderSpec& render : renders) {
            RecordRender(*context.render, *builders.pipelines, *builders.resources, render);
            for (const SimSpec& sim : sims) {
                RecordBothSims(context, builders, sim);
                const ComboResult result = MeasureCombo(context, options.frames);
                const uint32_t soak = Soak(context, options.soak, result.hash);
                PrintCombo(csv, render, sim, result, soak, options.soak);
                totalMismatches += result.hashMismatches + soak;
            }
        }

        std::printf("done hash_mismatches_total=%u -> %s\n", totalMismatches,
                    (options.outputDirectory / "async_probe.csv").string().c_str());
        return totalMismatches == 0 ? 0 : 2;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(argc, argv);
    SingletonFinalizer::Finalize();  // ログを閉じる
    return exitCode;
}
