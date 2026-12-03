// gpu_cell_sleep_bench.cpp — セルのページ(8³)のスリープの捨てる試作(T-1470 = C-5。design-cells §5・D-709・D-725・D-729)。
// shaders/bench/cell_sleep.hlsl のパス(⓪ 一覧 → ⓪' 起きたばかりのページに預かりと日の熱 → ① 命令・出来事・日の熱 →
// ② 面 → ③ 上限 → ④ 当てる → ⑤ スリープ → ⑥ 終わり)を、C-2b の空気(η の組)+ C-1a の温度の伝導の上で回し、
// 同じ場面を スリープなし(全部のページが毎ティック起きている)と スリープあり で並べて比べる。
//   - rooms: 部屋 2 つと扉の熱い煙(T-1431)。煙・温度の差・煙の和(セル + 預かり)がビット単位で同じか・同じ入力で同じ結果か
//   - wind:  風の通る水路(x は周期)。流れ続けているが変わらない所がスリープできるか(預かりが打ち消し合う)
//   - sun:   地面の世界に日の熱(D-729)。スリープしたページは溜めて、起きた時・決まった間隔でまとめて当てる
//   - blast: 全部スリープした地面の世界で爆風。ページごとに「スリープなしで最初に変わったティック」と「起きたティック」の差
//   - cost:  大きい格子で 1 ティックのコスト(スリープなし / 静か / 強制で起こす箱の大きさを変えて / 全部が一度に起きる)
// ctest には登録しない(合否の確かめを含む計測)。走らせ方: `job.py run -Preset release -Exe gpu_cell_sleep_bench`
// `[-- --only rooms,wind,sun,blast,cost] [--pages x y z] [--k 空気 地面] [--out <フォルダ>]`(--out で断面の PNG。
// 絵の読み方は WriteSection の上のコメント。T-1488)。

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <expected>
#include <format>
#include <fstream>
#include <numbers>
#include <string>
#include <vector>

#include "bench_image.h"
#include "core/aliases.h"
#include "core/log.h"
#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"

using namespace bicameral;

namespace {

    // --- シェーダーの定数(cell_sleep.hlsl と同じ)---
    constexpr uint32_t PAGE_BYTES = 24576;
    constexpr uint32_t PLANE_A = 0;
    constexpr uint32_t PLANE_B = 4096;
    constexpr uint32_t PLANE_C = 12288;
    constexpr uint32_t CELLS_PER_PAGE = 512;
    constexpr uint32_t HEADER_BYTES = 32;
    constexpr uint32_t DEPOSIT_PAGE_WORDS = 72;
    constexpr uint32_t DEPOSIT_FACE_WORDS = 12;
    constexpr uint32_t STATS_BYTES = 16384;
    constexpr uint32_t STAT_PAGE_MAX = 8192 / 4;  // ページごとの変わった量の最大(×16。markTick 以後。2048 ページまで)
    constexpr uint32_t STAT_RING = 16;            // 語の番号
    constexpr uint32_t SUBSTANCE_COUNT = 256;
    constexpr uint32_t MAX_QUERIES = 4096;
    constexpr uint32_t DISPATCH_ARGS_BYTES = 16;

    constexpr uint32_t WALL_ID = 1;
    constexpr uint32_t GROUND_ID = 2;
    constexpr uint32_t SMOKE_ID = 6;
    constexpr uint32_t ASLEEP = 1;

    constexpr uint32_t FLAG_SLEEP = 1;
    constexpr uint32_t FLAG_PERIODIC_X = 2;
    constexpr uint32_t FLAG_SUN = 4;
    constexpr uint32_t FLAG_BLAST = 8;
    constexpr uint32_t FLAG_DOOR = 16;
    constexpr uint32_t FLAG_RECORD = 32;

    constexpr float CELL_METERS = 0.5f;
    constexpr float TICK_SECONDS = 1.0f / 60.0f;
    constexpr float GRAVITY = 9.81f;
    constexpr uint32_t REFERENCE_TEMPERATURE = 4688;  // 293 K(1/16 K)
    constexpr float REST_SPEED = 0.002f;
    constexpr float SOUND_SPEED = 15.0f;  // C-2b の c15-osc2-t1
    constexpr float DIVERGENCE_DAMPING = 0.12f;
    constexpr float OSCILLATION_PER_SECOND = 2.0f;
    constexpr float MEMORY_SECONDS = 1.0f;

    // 伝導(Q16 / ティック)。試すための仮の値(ゲームの中身ではない)。0.5 m のセルでは本物の空気・土の伝導はほぼ 0
    // (土 5e-7 m²/s → 0.002)。空気と地面の間は面の熱の伝わり(h ≈ 10 W/m²K → 約 18)を伝導の代わりにした
    struct Conductances {
        uint32_t air = 18;
        uint32_t ground = 2;
    };

    constexpr uint32_t SCENE_ROOMS = 1;
    constexpr uint32_t SCENE_WIND = 5;
    constexpr uint32_t SCENE_GROUND = 6;

    struct GpuConstants {
        uint32_t pagesX = 0;
        uint32_t pagesY = 0;
        uint32_t pagesZ = 0;
        uint32_t scene = 0;

        float dtOverDx = 0;
        float soundSquaredDtOverDx = 0;
        float divergenceDamping = 0;
        float gravityDt = 0;

        float restSpeed = 0;
        float speedCap = 0;
        float oscillationRelax = 0;
        float memoryRate = 0;

        uint32_t referenceTemperature = REFERENCE_TEMPERATURE;
        float cellMeters = CELL_METERS;
        uint32_t seed = 0x1234567u;
        uint32_t flags = 0;

        float blastX = 0;
        float blastY = 0;
        float blastZ = 0;
        float blastRadius = 0;

        float blastStrength = 0;
        uint32_t eventMin = 0;
        uint32_t eventMax = 0;
        uint32_t tick = 0;

        uint32_t sunNow = 0;
        uint32_t sunPrev = 0;
        uint32_t quietTicksToSleep = 0;
        uint32_t periodicTicks = 0;

        float invEpsAmount = 0;
        float invEpsTemperature = 0;
        float invEpsSpeed = 0;
        float invEpsPressure = 0;

        uint32_t depositWakeAmount = 0;
        uint32_t depositWakeHeat = 0;
        uint32_t forceMin = 0;
        uint32_t forceMax = 0;

        uint32_t markTick = 0xFFFFFFFFu;
        uint32_t perturbation = 0;
        uint32_t driftLimit = 0;
        uint32_t padding2 = 0;
    };
    static_assert(sizeof(GpuConstants) == 160);
    constexpr uint32_t ROOT_CONSTANTS = sizeof(GpuConstants) / 4;

    // --- スリープの決まり(値。T-1470 の一旦の値)---
    struct SleepSettings {
        bool on = true;
        uint32_t quietTicks = 32;      // N_s
        uint32_t periodicTicks = 240;  // N_w(4 s)
        float epsAmount = 16.0f;       // 量の単位(1.0 = 60000)
        float epsTemperature = 1.5f;   // 1/16 K
        float epsSpeed = 0.004f;       // m/s
        float epsPressure = 0.02f;     // m²/s²
        uint32_t depositAmount = 64 * 16;
        uint32_t depositHeat = 64 * 24 * 16;  // Q8 の 1/16 K × 64 セル(1 セル 1.5 / 16 K)
        uint32_t driftLimit = 32;             // 静かな窓の変わった量の和(×16)の上限 = ε の 2 倍
    };

    uint32_t PackBox(uint32_t x, uint32_t y, uint32_t z) {
        return x | (y << 10) | (z << 20);
    }

    std::vector<uint32_t> SubstanceTable(const Conductances& conductances) {
        std::vector<uint32_t> table(size_t{SUBSTANCE_COUNT} * 4, 0);
        table[1] = conductances.air;  // 0 = 空き(空気)
        table[WALL_ID * 4] = 1;
        table[GROUND_ID * 4] = 1;
        table[GROUND_ID * 4 + 1] = conductances.ground;
        table[SMOKE_ID * 4] = 4;
        table[SMOKE_ID * 4 + 1] = conductances.air;
        return table;
    }

    struct Pipelines {
        ComPtr<ID3D12PipelineState> init;
        ComPtr<ID3D12PipelineState> listBuild;
        ComPtr<ID3D12PipelineState> wake;
        ComPtr<ID3D12PipelineState> events;
        ComPtr<ID3D12PipelineState> face;
        ComPtr<ID3D12PipelineState> limit;
        ComPtr<ID3D12PipelineState> apply;
        ComPtr<ID3D12PipelineState> sleep;
        ComPtr<ID3D12PipelineState> tickEnd;
    };

    struct Context {
        ID3D12Device5* device = nullptr;
        gpu::ImmediateQueue* queue = nullptr;
        ComPtr<ID3D12RootSignature> rootSignature;
        ComPtr<ID3D12CommandSignature> dispatchSignature;
        gpu::RootSignatureLayout layout;
        Pipelines pipelines;
        gpu::ResidentBuffer substances;
        bool substancesUploaded = false;
        ComPtr<ID3D12QueryHeap> queryHeap;
        ComPtr<ID3D12Resource> timestampReadback;
        double ticksPerMillisecond = 0;
    };

    enum Uav : uint8_t {
        UavRead,
        UavWrite,
        UavLimits,
        UavStats,
        UavHeaders,
        UavDeposits,
        UavList,
        UavArgs,
        UavFaceFlux,
        UavCount
    };

    struct World {
        uint32_t pages[3] = {};
        uint32_t readIndex = 0;
        uint32_t tick = 0;
        uint32_t sun = 0;  // 日の熱の累計(Q8 の 1/16 K)
        GpuConstants constants;
        SleepSettings sleep;
        ComPtr<ID3D12Resource> buffers[2];
        ComPtr<ID3D12Resource> uavs[UavCount];  // UavRead / UavWrite は使わない(buffers で入れ替える)
        ComPtr<ID3D12Resource> pagesReadback;
        ComPtr<ID3D12Resource> statsReadback;
        ComPtr<ID3D12Resource> headersReadback;
        ComPtr<ID3D12Resource> depositsReadback;
        ComPtr<ID3D12Resource> faceFluxReadback;
        [[nodiscard]] uint32_t PageCount() const { return pages[0] * pages[1] * pages[2]; }
        [[nodiscard]] uint64_t CellCount() const { return uint64_t{PageCount()} * CELLS_PER_PAGE; }
    };

    std::expected<ComPtr<ID3D12PipelineState>, std::string> LoadPipeline(const Context& context, const char* name) {
        const auto bytecode = gpu::LoadShader(std::string("bench/") + name + ".cso");
        if (!bytecode)
            return std::unexpected(bytecode.error());

        auto pipeline = gpu::CreateComputePipeline(context.device, context.rootSignature.Get(), *bytecode);
        if (!pipeline)
            return std::unexpected(std::string("パイプラインを作れない: ") + name);

        return pipeline;
    }

    std::expected<Context, std::string> CreateContext(ID3D12Device5* device, gpu::ImmediateQueue& queue,
                                                      const Conductances& conductances) {
        Context context{.device = device, .queue = &queue};
        context.layout = {.uavCount = UavCount, .rootConstantCount = ROOT_CONSTANTS, .srvCount = 1};
        context.rootSignature = gpu::CreateRootSignature(device, context.layout);
        if (!context.rootSignature)
            return std::unexpected("ルート署名を作れない");

        const std::pair<ComPtr<ID3D12PipelineState>*, const char*> pipelines[] = {
            {&context.pipelines.init, "cell_sleep_init"},
            {&context.pipelines.listBuild, "cell_sleep_list_build"},
            {&context.pipelines.wake, "cell_sleep_wake"},
            {&context.pipelines.events, "cell_sleep_events"},
            {&context.pipelines.face, "cell_sleep_face"},
            {&context.pipelines.limit, "cell_sleep_limit"},
            {&context.pipelines.apply, "cell_sleep_apply"},
            {&context.pipelines.sleep, "cell_sleep_sleep"},
            {&context.pipelines.tickEnd, "cell_sleep_tick_end"},
        };
        for (const auto& [target, name] : pipelines) {
            auto pipeline = LoadPipeline(context, name);
            if (!pipeline)
                return std::unexpected(pipeline.error());

            *target = *pipeline;
        }

        const D3D12_INDIRECT_ARGUMENT_DESC argument{.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
        const D3D12_COMMAND_SIGNATURE_DESC signature{
            .ByteStride = DISPATCH_ARGS_BYTES, .NumArgumentDescs = 1, .pArgumentDescs = &argument, .NodeMask = 0};
        if (FAILED(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&context.dispatchSignature))))
            return std::unexpected("間接の Dispatch の署名を作れない");
        const std::vector<uint32_t> table = SubstanceTable(conductances);
        context.substances = gpu::CreateResidentBuffer(device, std::as_bytes(std::span(table)));
        context.timestampReadback = gpu::CreateBuffer(device, uint64_t{MAX_QUERIES} * 8, gpu::BufferKind::Readback);
        const D3D12_QUERY_HEAP_DESC heapDesc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = MAX_QUERIES};
        if (!context.substances.Valid() || !context.timestampReadback ||
            FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&context.queryHeap))))
            return std::unexpected("表・クエリのヒープを作れない");

        uint64_t frequency = 0;
        if (FAILED(queue.Native()->GetTimestampFrequency(&frequency)))
            return std::unexpected("タイムスタンプの周波数を得られない");

        context.ticksPerMillisecond = static_cast<double>(frequency) / 1000.0;
        return context;
    }

    std::expected<World, std::string> CreateWorld(const Context& context, const uint32_t pages[3], bool readable) {
        World world;
        std::copy_n(pages, 3, world.pages);
        const uint64_t pageBytes = uint64_t{world.PageCount()} * PAGE_BYTES;
        for (auto& buffer : world.buffers)
            buffer = gpu::CreateBuffer(context.device, pageBytes, gpu::BufferKind::UnorderedAccess);

        const uint64_t sizes[UavCount] = {0,
                                          0,
                                          world.CellCount() * 4,
                                          STATS_BYTES,
                                          uint64_t{world.PageCount()} * HEADER_BYTES,
                                          uint64_t{world.PageCount()} * DEPOSIT_PAGE_WORDS * 4,
                                          uint64_t{world.PageCount()} * 8,
                                          256,
                                          uint64_t{world.PageCount()} * DEPOSIT_PAGE_WORDS * 4};
        for (uint32_t i = UavLimits; i < UavCount; ++i) {
            world.uavs[i] = gpu::CreateBuffer(context.device, sizes[i], gpu::BufferKind::UnorderedAccess);
            if (!world.uavs[i])
                return std::unexpected("世界のバッファを作れない");
        }

        world.statsReadback = gpu::CreateBuffer(context.device, STATS_BYTES, gpu::BufferKind::Readback);
        if (readable) {
            world.pagesReadback = gpu::CreateBuffer(context.device, pageBytes, gpu::BufferKind::Readback);
            world.headersReadback = gpu::CreateBuffer(context.device, sizes[UavHeaders], gpu::BufferKind::Readback);
            world.depositsReadback = gpu::CreateBuffer(context.device, sizes[UavDeposits], gpu::BufferKind::Readback);
            world.faceFluxReadback = gpu::CreateBuffer(context.device, sizes[UavFaceFlux], gpu::BufferKind::Readback);
        }

        if (!world.buffers[0] || !world.buffers[1] || !world.statsReadback ||
            (readable &&
             (!world.pagesReadback || !world.headersReadback || !world.depositsReadback || !world.faceFluxReadback)))
            return std::unexpected("世界のバッファを作れない");

        return world;
    }

    void Bind(const Context& context, ID3D12GraphicsCommandList* list, const World& world) {
        list->SetComputeRootSignature(context.rootSignature.Get());
        list->SetComputeRootUnorderedAccessView(UavRead, world.buffers[world.readIndex]->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(UavWrite, world.buffers[1 - world.readIndex]->GetGPUVirtualAddress());
        for (uint32_t i = UavLimits; i < UavCount; ++i)
            list->SetComputeRootUnorderedAccessView(i, world.uavs[i]->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstants(context.layout.RootConstantIndex(), ROOT_CONSTANTS, &world.constants, 0);
        list->SetComputeRootShaderResourceView(context.layout.SrvIndex(0),
                                               context.substances.buffer->GetGPUVirtualAddress());
    }

    void Barrier(ID3D12GraphicsCommandList* list) {
        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        list->ResourceBarrier(1, &barrier);
    }

    void TransitionArgs(ID3D12GraphicsCommandList* list, const World& world, bool toIndirect) {
        const D3D12_RESOURCE_STATES uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const D3D12_RESOURCE_STATES indirect = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        const D3D12_RESOURCE_BARRIER barrier = gpu::Transition(world.uavs[UavArgs].Get(), toIndirect ? uav : indirect,
                                                               toIndirect ? indirect : uav);
        list->ResourceBarrier(1, &barrier);
    }

    // --- 1 ティックに渡すもの(出来事・日の熱)---
    struct TickInput {
        uint32_t flags = 0;  // FLAG_BLAST・FLAG_DOOR・FLAG_SUN(FLAG_SLEEP・RECORD・PERIODIC_X は世界の決まり)
        uint32_t sunAdd = 0;
        float blast[4] = {};  // 中心 x y z(m)・半径(m)
        float blastStrength = 0;
        uint32_t eventMin = 0;
        uint32_t eventMax = 0;
    };

    struct Recorder {
        const Context* context = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        uint32_t queries = 0;
        bool timing = false;

        void Stamp() {
            if (timing && queries < MAX_QUERIES)
                list->EndQuery(context->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queries++);
        }
    };

    // argsOffset: 0 = 起きているページ・16 = 起きたばかりのページ(⓪')
    void Indirect(Recorder& recorder, const World& world, ID3D12PipelineState* pipeline, uint64_t argsOffset = 0) {
        recorder.list->SetPipelineState(pipeline);
        recorder.list->ExecuteIndirect(recorder.context->dispatchSignature.Get(), 1, world.uavs[UavArgs].Get(),
                                       argsOffset, nullptr, 0);
        Barrier(recorder.list);
    }

    // 1 ティック。タイムスタンプは 始め・一覧の後・⓪' の後・⑤ の後・終わり の 5 つ
    void RecordTick(Recorder& recorder, World& world, const TickInput& input, uint32_t worldFlags) {
        const Pipelines& pipelines = recorder.context->pipelines;
        GpuConstants& constants = world.constants;
        constants.tick = world.tick;
        constants.sunPrev = world.sun;
        world.sun += input.sunAdd;
        constants.sunNow = world.sun;
        constants.flags = worldFlags | input.flags;
        constants.blastX = input.blast[0];
        constants.blastY = input.blast[1];
        constants.blastZ = input.blast[2];
        constants.blastRadius = input.blast[3];
        constants.blastStrength = input.blastStrength;
        constants.eventMin = input.eventMin;
        constants.eventMax = input.eventMax;
        Bind(*recorder.context, recorder.list, world);
        recorder.Stamp();

        recorder.list->SetPipelineState(pipelines.listBuild.Get());
        recorder.list->Dispatch((world.PageCount() + 63) / 64, 1, 1);
        Barrier(recorder.list);
        TransitionArgs(recorder.list, world, true);
        recorder.Stamp();

        const bool sleepOn = (worldFlags & FLAG_SLEEP) != 0;
        if (sleepOn)
            Indirect(recorder, world, pipelines.wake.Get(), 16);
        recorder.Stamp();
        if ((constants.flags & (FLAG_BLAST | FLAG_DOOR | FLAG_SUN)) != 0)
            Indirect(recorder, world, pipelines.events.Get());
        for (ID3D12PipelineState* pipeline : {pipelines.face.Get(), pipelines.limit.Get(), pipelines.apply.Get()})
            Indirect(recorder, world, pipeline);
        if (sleepOn)
            Indirect(recorder, world, pipelines.sleep.Get());
        recorder.Stamp();

        TransitionArgs(recorder.list, world, false);
        recorder.list->SetPipelineState(pipelines.tickEnd.Get());
        recorder.list->Dispatch(1, 1, 1);
        Barrier(recorder.list);
        recorder.Stamp();

        world.readIndex = 1 - world.readIndex;
        ++world.tick;
    }

    uint32_t WorldFlags(const World& world) {
        uint32_t flags = world.sleep.on ? FLAG_SLEEP : 0;
        if (world.constants.scene == SCENE_WIND)
            flags |= FLAG_PERIODIC_X;
        if (world.constants.markTick != 0xFFFFFFFFu)
            flags |= FLAG_RECORD;
        return flags;
    }

    GpuConstants MakeConstants(const World& world, uint32_t scene) {
        const float dt = TICK_SECONDS;
        GpuConstants constants;
        constants.pagesX = world.pages[0];
        constants.pagesY = world.pages[1];
        constants.pagesZ = world.pages[2];
        constants.scene = scene;
        constants.dtOverDx = dt / CELL_METERS;
        constants.soundSquaredDtOverDx = SOUND_SPEED * SOUND_SPEED * dt / CELL_METERS;
        constants.divergenceDamping = DIVERGENCE_DAMPING;
        constants.gravityDt = GRAVITY * dt;
        constants.restSpeed = REST_SPEED;
        constants.speedCap = std::min(2.0f * SOUND_SPEED, CELL_METERS / dt);
        constants.oscillationRelax = OSCILLATION_PER_SECOND * dt;
        constants.memoryRate = dt / MEMORY_SECONDS;

        const SleepSettings& sleep = world.sleep;
        constants.quietTicksToSleep = sleep.quietTicks;
        constants.periodicTicks = sleep.periodicTicks;
        constants.invEpsAmount = 1.0f / sleep.epsAmount;
        constants.invEpsTemperature = 1.0f / sleep.epsTemperature;
        constants.invEpsSpeed = 1.0f / sleep.epsSpeed;
        constants.invEpsPressure = 1.0f / sleep.epsPressure;
        constants.depositWakeAmount = sleep.depositAmount;
        constants.depositWakeHeat = sleep.depositHeat;
        constants.driftLimit = sleep.driftLimit;
        constants.forceMin = PackBox(1023, 1023, 1023);
        constants.forceMax = 0;
        return constants;
    }

    bool InitWorld(Context& context, World& world, uint32_t scene, const SleepSettings& sleep,
                   uint32_t perturbation = 0) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        if (!context.substancesUploaded) {
            gpu::RecordResidentUploads(list, std::span(&context.substances, 1));
            context.substancesUploaded = true;
        }

        world.sleep = sleep;
        world.constants = MakeConstants(world, scene);
        world.constants.perturbation = perturbation;
        world.readIndex = 0;
        world.tick = 0;
        world.sun = 0;
        Bind(context, list, world);
        list->SetPipelineState(context.pipelines.init.Get());
        list->Dispatch(world.pages[0], world.pages[1], world.pages[2]);
        Barrier(list);
        return context.queue->ExecuteAndWait();
    }

    // ticks ティックを 1 つのコマンドリストで回す(input は ティック → 出来事)
    template <typename InputOf>
    std::expected<std::vector<uint64_t>, std::string> RunTicks(Context& context, World& world, uint32_t ticks,
                                                               bool timing, InputOf inputOf) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return std::unexpected("コマンドリストを始められない");

        Recorder recorder{.context = &context, .list = list, .timing = timing};
        const uint32_t flags = WorldFlags(world);
        for (uint32_t i = 0; i < ticks; ++i)
            RecordTick(recorder, world, inputOf(world.tick), flags);

        if (timing)
            list->ResolveQueryData(context.queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, recorder.queries,
                                   context.timestampReadback.Get(), 0);
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("GPU での実行に失敗");

        std::vector<uint64_t> stamps(recorder.queries);
        if (timing && !gpu::ReadBuffer(context.timestampReadback.Get(), std::as_writable_bytes(std::span(stamps))))
            return std::unexpected("タイムスタンプを読み戻せない");

        return stamps;
    }

    TickInput Quiet(uint32_t) {
        return {};
    }

    // --- 読み戻し ---
    struct Snapshot {
        std::vector<uint8_t> pages;
        std::vector<uint32_t> headers;
        std::vector<int32_t> deposits;
        std::vector<int32_t> faceFlux;
        std::vector<uint32_t> stats;
        uint32_t size[3] = {};  // ページの数
        uint32_t tick = 0;      // 次に回すティック
        bool periodicX = false;

        template <typename T>
        [[nodiscard]] T At(uint32_t x, uint32_t y, uint32_t z, uint32_t plane, uint32_t stride) const {
            const uint64_t page = (uint64_t{z >> 3} * size[1] + (y >> 3)) * size[0] + (x >> 3);
            const uint32_t local = ((z & 7) * 8 + (y & 7)) * 8 + (x & 7);
            T value{};
            std::memcpy(&value, pages.data() + page * PAGE_BYTES + plane + local * stride, sizeof(T));
            return value;
        }

        [[nodiscard]] uint32_t Cells(uint32_t axis) const { return size[axis] * 8; }
    };

    std::expected<Snapshot, std::string> ReadWorld(const Context& context, const World& world, bool full) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return std::unexpected("読み戻しを作れない");

        gpu::RecordCopyToReadback(list, world.uavs[UavStats].Get(), world.statsReadback.Get());
        if (full) {
            gpu::RecordCopyToReadback(list, world.buffers[world.readIndex].Get(), world.pagesReadback.Get());
            gpu::RecordCopyToReadback(list, world.uavs[UavHeaders].Get(), world.headersReadback.Get());
            gpu::RecordCopyToReadback(list, world.uavs[UavDeposits].Get(), world.depositsReadback.Get());
            gpu::RecordCopyToReadback(list, world.uavs[UavFaceFlux].Get(), world.faceFluxReadback.Get());
        }
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("読み戻しに失敗");

        Snapshot snapshot;
        std::copy_n(world.pages, 3, snapshot.size);
        snapshot.tick = world.tick;
        snapshot.periodicX = world.constants.scene == SCENE_WIND;
        snapshot.stats.resize(STATS_BYTES / 4);
        bool ok = gpu::ReadBuffer(world.statsReadback.Get(), std::as_writable_bytes(std::span(snapshot.stats)));
        if (full) {
            snapshot.pages.resize(uint64_t{world.PageCount()} * PAGE_BYTES);
            snapshot.headers.resize(uint64_t{world.PageCount()} * HEADER_BYTES / 4);
            snapshot.deposits.resize(uint64_t{world.PageCount()} * DEPOSIT_PAGE_WORDS);
            snapshot.faceFlux.resize(uint64_t{world.PageCount()} * DEPOSIT_PAGE_WORDS);
            ok = ok && gpu::ReadBuffer(world.pagesReadback.Get(), std::as_writable_bytes(std::span(snapshot.pages))) &&
                 gpu::ReadBuffer(world.headersReadback.Get(), std::as_writable_bytes(std::span(snapshot.headers))) &&
                 gpu::ReadBuffer(world.depositsReadback.Get(), std::as_writable_bytes(std::span(snapshot.deposits))) &&
                 gpu::ReadBuffer(world.faceFluxReadback.Get(), std::as_writable_bytes(std::span(snapshot.faceFlux)));
        }
        if (!ok)
            return std::unexpected("読み戻せない");

        return snapshot;
    }

    uint32_t AmountOf(const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z, uint32_t id) {
        const auto ids = snapshot.At<uint64_t>(x, y, z, PLANE_A, 8);
        const auto packed = snapshot.At<std::array<uint32_t, 4>>(x, y, z, PLANE_B, 16);
        uint32_t total = 0;
        for (uint32_t k = 0; k < 8; ++k) {
            if (((ids >> (k * 8)) & 0xFF) == id)
                total += (packed[k / 2] >> ((k & 1) * 16)) & 0xFFFF;
        }
        return total;
    }

    uint32_t FirstId(const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z) {
        return snapshot.At<uint32_t>(x, y, z, PLANE_A, 8) & 0xFF;
    }

    uint32_t TemperatureAt(const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z) {
        return snapshot.At<uint32_t>(x, y, z, PLANE_C, 8) & 0xFFFF;
    }

    // ページ page の面 face の凍った流れ F0(page への入り。cell_sleep.hlsl の FrozenInflow と同じ)
    int64_t FrozenInflow(const Snapshot& snapshot, uint32_t page, uint32_t face, uint32_t word) {
        if (face < 3)
            return snapshot.faceFlux[page * DEPOSIT_PAGE_WORDS + face * DEPOSIT_FACE_WORDS + word];

        int32_t coord[3] = {static_cast<int32_t>(page % snapshot.size[0]),
                            static_cast<int32_t>((page / snapshot.size[0]) % snapshot.size[1]),
                            static_cast<int32_t>(page / (snapshot.size[0] * snapshot.size[1]))};
        coord[face - 3] -= 1;
        if (snapshot.periodicX && coord[0] < 0)
            coord[0] += static_cast<int32_t>(snapshot.size[0]);
        if (coord[0] < 0 || coord[1] < 0 || coord[2] < 0)
            return 0;

        const uint32_t owner = (static_cast<uint32_t>(coord[2]) * snapshot.size[1] + static_cast<uint32_t>(coord[1])) *
                                   snapshot.size[0] +
                               static_cast<uint32_t>(coord[0]);
        return -int64_t{snapshot.faceFlux[owner * DEPOSIT_PAGE_WORDS + (face - 3) * DEPOSIT_FACE_WORDS + word]};
    }

    // 煙の和(セル + 預かり + スリープ中のページのまだ当てていない凍った流れ)。保存量の台帳の代わり(押す物質と同じ扱いの量)
    int64_t TotalSmoke(const Snapshot& snapshot) {
        int64_t total = 0;
        for (uint32_t z = 0; z < snapshot.Cells(2); ++z)
            for (uint32_t y = 0; y < snapshot.Cells(1); ++y)
                for (uint32_t x = 0; x < snapshot.Cells(0); ++x)
                    total += AmountOf(snapshot, x, y, z, SMOKE_ID);
        for (size_t page = 0; page < snapshot.deposits.size() / DEPOSIT_PAGE_WORDS; ++page)
            for (uint32_t face = 0; face < 6; ++face)
                total += snapshot.deposits[page * DEPOSIT_PAGE_WORDS + face * DEPOSIT_FACE_WORDS + SMOKE_ID];
        for (uint32_t page = 0; page < snapshot.headers.size() / 8; ++page) {
            if ((snapshot.headers[page * 8] & ASLEEP) == 0)
                continue;

            const int64_t asleepTicks = static_cast<int64_t>(snapshot.tick) - snapshot.headers[page * 8 + 7];
            for (uint32_t face = 0; face < 6; ++face)
                total += asleepTicks * FrozenInflow(snapshot, page, face, SMOKE_ID);
        }
        return total;
    }

    uint32_t AsleepPages(const Snapshot& snapshot) {
        uint32_t count = 0;
        for (size_t page = 0; page < snapshot.headers.size() / 8; ++page)
            count += (snapshot.headers[page * 8] & ASLEEP) != 0 ? 1 : 0;
        return count;
    }

    // --- スリープあり・なしの差(目で見て分かるか)---
    struct Difference {
        float maxTemperature = 0;   // K(空気)
        float meanTemperature = 0;  // K
        float maxGround = 0;        // K(地面の上の面)
        float maxSmoke = 0;         // 1.0 = 60000
        float meanSmoke = 0;
        double visibleShare = 0;  // |Δ煙| > 0.02 か |ΔT| > 1 K のセルの割合(空気)
    };

    Difference Compare(const Snapshot& a, const Snapshot& b) {
        Difference result;
        double sumTemperature = 0;
        double sumSmoke = 0;
        uint64_t airCells = 0;
        uint64_t visible = 0;
        for (uint32_t z = 0; z < a.Cells(2); ++z) {
            for (uint32_t y = 0; y < a.Cells(1); ++y) {
                for (uint32_t x = 0; x < a.Cells(0); ++x) {
                    const uint32_t id = FirstId(a, x, y, z);
                    const float temperature = std::abs(static_cast<float>(TemperatureAt(a, x, y, z)) -
                                                       static_cast<float>(TemperatureAt(b, x, y, z))) /
                                              16.0f;
                    if (id == GROUND_ID) {
                        const bool surface = y + 1 < a.Cells(1) && FirstId(a, x, y + 1, z) != GROUND_ID;
                        if (surface)
                            result.maxGround = std::max(result.maxGround, temperature);
                        continue;
                    }
                    if (id == WALL_ID)
                        continue;

                    const float smoke = std::abs(static_cast<float>(AmountOf(a, x, y, z, SMOKE_ID)) -
                                                 static_cast<float>(AmountOf(b, x, y, z, SMOKE_ID))) /
                                        60000.0f;
                    result.maxTemperature = std::max(result.maxTemperature, temperature);
                    result.maxSmoke = std::max(result.maxSmoke, smoke);
                    sumTemperature += temperature;
                    sumSmoke += smoke;
                    ++airCells;
                    if (smoke > 0.02f || temperature > 1.0f)
                        ++visible;
                }
            }
        }

        if (airCells != 0) {
            result.meanTemperature = static_cast<float>(sumTemperature / static_cast<double>(airCells));
            result.meanSmoke = static_cast<float>(sumSmoke / static_cast<double>(airCells));
            result.visibleShare = static_cast<double>(visible) / static_cast<double>(airCells);
        }
        return result;
    }

    // 地面の上の面の平均の温度(K)
    double MeanSurfaceKelvin(const Snapshot& snapshot) {
        double sum = 0;
        uint64_t count = 0;
        for (uint32_t z = 0; z < snapshot.Cells(2); ++z)
            for (uint32_t x = 0; x < snapshot.Cells(0); ++x)
                for (uint32_t y = 0; y + 1 < snapshot.Cells(1); ++y)
                    if (FirstId(snapshot, x, y, z) == GROUND_ID && FirstId(snapshot, x, y + 1, z) != GROUND_ID) {
                        sum += TemperatureAt(snapshot, x, y, z) / 16.0;
                        ++count;
                    }
        return count == 0 ? 0.0 : sum / static_cast<double>(count);
    }

    uint64_t Fingerprint(const Snapshot& snapshot) {
        uint64_t hash = 1469598103934665603ull;
        for (const uint8_t byte : snapshot.pages)
            hash = (hash ^ byte) * 1099511628211ull;
        return hash;
    }

    // 起きているページの数の平均(リングの last ティック分)
    double MeanAwake(const Snapshot& snapshot, uint32_t endTick, uint32_t ticks) {
        double sum = 0;
        for (uint32_t i = 0; i < ticks; ++i)
            sum += snapshot.stats[STAT_RING + ((endTick - 1 - i) & 1023)];
        return ticks == 0 ? 0.0 : sum / ticks;
    }

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        if (condition)
            return;

        ++failureCount;
        Log(Channel::Gpu, Level::Error, "合わない: {}", text);
    }

    // --- 並べて回す: スリープなし(reference)とあり(sleeping)を同じ出来事で ---
    // --- 断面の画像(PNG。--out のフォルダへ。T-1471・T-1488 で読める形に直した)---
    // 一番上に場面の名前。2 列 × 3 段: 煙(なし / あり)・温度(なし / あり)・差 / 起きているページ(あり)。
    // 各パネルの上に名前と凡例(色の帯と端の数字)。z = 真ん中の断面。上が +y。
    //   煙: 白 → 濃い紺。色の幅はこの断面の空気の最小〜最大(両方。0.01 より狭ければ 0.01 に広げる)。最小が 0 なら平方根で伸ばす(薄い煙も見える)・そうでなければ線形。
    //   温度: 暗い紫 → 赤 → 黄。色の幅はこの断面の空気の最低〜最高(両方。1 K より狭ければ 1 K に広げる)。
    //         壁・地面は中の温度を茶色に寄せて描く(日の熱の地面)。
    //   差: 白 → 赤。|ΔT| ÷ 1 K と |Δ煙| ÷ 0.02 の大きい方(Compare の「見て分かる」の閾値で赤が飽和)。
    //   ページ: 白 = 起きている・青 = スリープ。8 セルごとにページの枠の線。
    fs::path imageFolder;

    using bench::Rgb;

    struct SectionRange {
        uint32_t coolest = 65535;  // 1/16 K
        uint32_t warmest = 0;
        uint32_t clearest = 0xFFFFFFFFu;  // 煙の量(60000 = 1.0)
        uint32_t smokiest = 0;
    };

    SectionRange RangeOf(const Snapshot& reference, const Snapshot& sleeping, uint32_t z) {
        SectionRange range;
        for (const Snapshot* snapshot : {&reference, &sleeping}) {
            for (uint32_t y = 0; y < snapshot->Cells(1); ++y) {
                for (uint32_t x = 0; x < snapshot->Cells(0); ++x) {
                    const uint32_t id = FirstId(*snapshot, x, y, z);
                    if (id == WALL_ID || id == GROUND_ID)
                        continue;

                    const uint32_t temperature = TemperatureAt(*snapshot, x, y, z);
                    range.coolest = std::min(range.coolest, temperature);
                    range.warmest = std::max(range.warmest, temperature);
                    const uint32_t smoke = AmountOf(*snapshot, x, y, z, SMOKE_ID);
                    range.clearest = std::min(range.clearest, smoke);
                    range.smokiest = std::max(range.smokiest, smoke);
                }
            }
        }
        if (range.coolest > range.warmest)
            range.coolest = range.warmest;
        if (range.warmest - range.coolest < 16)
            range.warmest = range.coolest + 16;
        if (range.clearest > range.smokiest)
            range.clearest = range.smokiest;
        if (range.smokiest - range.clearest < 600)  // 0.01 より狭い幅は 0.01 に広げる(一様な煙を真っ黒にしない)
            range.smokiest = range.clearest + 600;
        return range;
    }

    // パネルの名前(1 行目)と凡例(2 行目)
    struct PanelLegend {
        std::string title;
        std::string low;   // 帯の左の数字(空なら帯なし。2 行目は note だけ)
        std::string high;  // 帯の右の数字
        std::string note;  // 帯の右に続ける説明
    };

    std::string TitleOf(std::string_view name) {
        std::string title(name);
        std::ranges::replace(title, '_', ' ');
        return title;
    }

    void WriteSection(std::string_view name, const Snapshot& reference, const Snapshot& sleeping) {
        if (imageFolder.empty())
            return;

        constexpr Rgb SOLID{120, 90, 60};
        constexpr Rgb BACKGROUND{235, 235, 235};
        constexpr Rgb INK{20, 20, 20};
        constexpr Rgb AWAKE{250, 250, 250};
        constexpr Rgb ASLEEP_COLOR{90, 100, 160};
        constexpr uint32_t GAP = 6;
        constexpr uint32_t TEXT = 2;  // 文字の倍率(5×7 → 10×14)
        constexpr uint32_t LINE = 7 * TEXT + 6;
        const uint32_t cellsX = reference.Cells(0);
        const uint32_t cellsY = reference.Cells(1);
        const uint32_t z = reference.Cells(2) / 2;
        const uint32_t pixels = std::clamp((480 + cellsX - 1) / cellsX, 3u, 12u);
        const SectionRange range = RangeOf(reference, sleeping, z);

        // --- 1 セルの色 ---
        const bool stretch = range.clearest == 0;  // 澄んだ空気の中の煙は平方根で伸ばす。どこにも煙がある場面は線形
        const auto smokeColor = [stretch](double t) {
            return bench::Mix(Rgb{250, 250, 250}, Rgb{20, 30, 90}, stretch ? std::sqrt(std::max(t, 0.0)) : t);
        };
        const auto differenceColor = [](double t) {
            return bench::Mix(Rgb{250, 250, 250}, Rgb{200, 0, 0}, t);
        };
        const auto temperatureT = [&](uint32_t temperature) {
            return (static_cast<double>(temperature) - range.coolest) /
                   static_cast<double>(range.warmest - range.coolest);
        };
        const auto color = [&](uint32_t panel, uint32_t x, uint32_t y) {
            const Snapshot& snapshot = panel % 2 == 0 ? reference : sleeping;
            const uint32_t id = FirstId(snapshot, x, y, z);
            const bool solid = id == WALL_ID || id == GROUND_ID;
            if (panel == 5) {
                const uint32_t page = ((z >> 3) * sleeping.size[1] + (y >> 3)) * sleeping.size[0] + (x >> 3);
                const Rgb state = (sleeping.headers[page * 8] & ASLEEP) != 0 ? ASLEEP_COLOR : AWAKE;
                return solid ? bench::Mix(state, SOLID, 0.5) : state;
            }
            if (panel == 2 || panel == 3) {
                const Rgb heat = bench::Sequential(temperatureT(TemperatureAt(snapshot, x, y, z)));
                return solid ? bench::Mix(heat, SOLID, 0.45) : heat;
            }
            if (solid)
                return SOLID;
            if (panel < 2)
                return smokeColor((static_cast<double>(AmountOf(snapshot, x, y, z, SMOKE_ID)) - range.clearest) /
                                  static_cast<double>(range.smokiest - range.clearest));

            const auto gap = [](uint32_t a, uint32_t b) {
                return static_cast<double>(a > b ? a - b : b - a);
            };
            const double temperature = gap(TemperatureAt(reference, x, y, z), TemperatureAt(sleeping, x, y, z)) / 16.0;
            const double smoke = gap(AmountOf(reference, x, y, z, SMOKE_ID), AmountOf(sleeping, x, y, z, SMOKE_ID)) /
                                 60000.0;
            return differenceColor(std::max(temperature / 1.0, smoke / 0.02));
        };

        // --- 凡例の文字 ---
        const Difference difference = Compare(reference, sleeping);
        uint32_t slicePages = 0;
        uint32_t awakePages = 0;
        for (uint32_t py = 0; py < sleeping.size[1]; ++py) {
            for (uint32_t px = 0; px < sleeping.size[0]; ++px) {
                const uint32_t page = ((z >> 3) * sleeping.size[1] + py) * sleeping.size[0] + px;
                ++slicePages;
                awakePages += (sleeping.headers[page * 8] & ASLEEP) == 0 ? 1 : 0;
            }
        }
        const std::string smokeLow = std::format("{:.3f}", range.clearest / 60000.0);
        const std::string smokeHigh = std::format("{:.3f} ({})", range.smokiest / 60000.0, stretch ? "SQRT" : "LINEAR");
        const std::string coolest = std::format("{:.1f}", range.coolest / 16.0);
        const std::string warmest = std::format("{:.1f} K", range.warmest / 16.0);
        const std::array<PanelLegend, 6> legends = {{
            {"SMOKE - SLEEP OFF", smokeLow, smokeHigh, ""},
            {"SMOKE - SLEEP ON", smokeLow, smokeHigh, ""},
            {"TEMPERATURE - SLEEP OFF", coolest, warmest, ""},
            {"TEMPERATURE - SLEEP ON", coolest, warmest, ""},
            {std::format("DIFFERENCE  MAX {:.2f} K / {:.4f}", difference.maxTemperature, difference.maxSmoke), "0",
             "1 K OR 0.02 SMOKE", ""},
            {"PAGES - SLEEP ON", "", "", std::format("WHITE AWAKE  BLUE ASLEEP  {} / {}", awakePages, slicePages)},
        }};

        // --- 並べる ---
        const uint32_t panelWidth = cellsX * pixels;
        const uint32_t panelHeight = cellsY * pixels;
        const uint32_t header = LINE * 2 + 4;
        const uint32_t titleHeight = LINE + 6;
        const uint32_t width = panelWidth * 2 + GAP * 3;
        const uint32_t height = titleHeight + (header + panelHeight) * 3 + GAP * 3;
        bench::Image image(width, height, BACKGROUND);
        bench::DrawText(
            image, GAP, 6,
            std::format("{}   Z SLICE {} / {}   LEFT SLEEP OFF / RIGHT SLEEP ON", TitleOf(name), z, reference.Cells(2)),
            INK, TEXT);

        for (uint32_t panel = 0; panel < 6; ++panel) {
            const uint32_t left = GAP + (panel % 2) * (panelWidth + GAP);
            const uint32_t top = titleHeight + (panel / 2) * (header + panelHeight + GAP);
            const PanelLegend& legend = legends[panel];
            bench::DrawText(image, left, top + 2, legend.title, INK, TEXT);

            uint32_t cursor = left;
            const uint32_t line2 = top + LINE + 2;
            if (!legend.low.empty()) {
                bench::DrawText(image, cursor, line2, legend.low, INK, TEXT);
                cursor += bench::TextWidth(legend.low, TEXT) + 4;
                constexpr uint32_t BAR = 120;
                if (panel < 2)
                    bench::DrawColorBar(image, cursor, line2, BAR, 7 * TEXT, smokeColor);
                else if (panel < 4)
                    bench::DrawColorBar(image, cursor, line2, BAR, 7 * TEXT, bench::Sequential);
                else
                    bench::DrawColorBar(image, cursor, line2, BAR, 7 * TEXT, differenceColor);
                cursor += BAR + 4;
                bench::DrawText(image, cursor, line2, legend.high, INK, TEXT);
                cursor += bench::TextWidth(legend.high, TEXT);
            }
            bench::DrawText(image, cursor, line2, legend.note, INK, TEXT);

            const uint32_t cellsTop = top + header;
            for (uint32_t y = 0; y < cellsY; ++y) {
                for (uint32_t x = 0; x < cellsX; ++x) {
                    const uint32_t row = cellsTop + (cellsY - 1 - y) * pixels;  // 上が +y
                    image.Fill(left + x * pixels, row, pixels, pixels, color(panel, x, y));
                }
            }
            if (panel != 5)
                continue;

            for (uint32_t x = 8; x < cellsX; x += 8)
                image.Fill(left + x * pixels, cellsTop, 1, panelHeight, Rgb{160, 160, 160});
            for (uint32_t y = 8; y < cellsY; y += 8)
                image.Fill(left, cellsTop + (cellsY - y) * pixels, panelWidth, 1, Rgb{160, 160, 160});
        }

        const fs::path path = imageFolder / std::format("{}.png", name);
        if (!bench::WritePng(image, path))
            Log(Channel::Gpu, Level::Warning, "画像を書けない: {}", path.string());
    }

    struct Pair {
        World reference;
        World sleeping;
    };

    template <typename InputOf>
    std::expected<void, std::string> Advance(Context& context, Pair& pair, uint32_t ticks, InputOf inputOf,
                                             double* meanAwake = nullptr) {
        for (World* world : {&pair.reference, &pair.sleeping}) {
            uint32_t left = ticks;
            double awakeSum = 0;
            while (left > 0) {
                const uint32_t chunk = std::min(left, 600u);
                if (auto run = RunTicks(context, *world, chunk, false, inputOf); !run)
                    return std::unexpected(run.error());

                if (world == &pair.sleeping && meanAwake != nullptr) {
                    auto snapshot = ReadWorld(context, *world, false);
                    if (!snapshot)
                        return std::unexpected(snapshot.error());

                    awakeSum += MeanAwake(*snapshot, world->tick, chunk) * chunk;
                }
                left -= chunk;
            }
            if (world == &pair.sleeping && meanAwake != nullptr)
                *meanAwake = awakeSum / ticks;
        }
        return {};
    }

    std::expected<Pair, std::string> CreatePair(Context& context, const uint32_t pages[3], uint32_t scene,
                                                SleepSettings settings) {
        auto reference = CreateWorld(context, pages, true);
        auto sleeping = CreateWorld(context, pages, true);
        if (!reference || !sleeping)
            return std::unexpected("世界を作れない");

        Pair pair{.reference = std::move(*reference), .sleeping = std::move(*sleeping)};
        SleepSettings off = settings;
        off.on = false;
        if (!InitWorld(context, pair.reference, scene, off) || !InitWorld(context, pair.sleeping, scene, settings))
            return std::unexpected("初めのパスに失敗");

        return pair;
    }

    std::expected<std::pair<Snapshot, Snapshot>, std::string> ReadPair(Context& context, const Pair& pair) {
        auto a = ReadWorld(context, pair.reference, true);
        auto b = ReadWorld(context, pair.sleeping, true);
        if (!a || !b)
            return std::unexpected("読み戻せない");

        return std::pair{std::move(*a), std::move(*b)};
    }

    void LogDifference(std::string_view scene, float seconds, const Snapshot& reference, const Snapshot& sleeping,
                       double meanAwake, uint32_t pageCount) {
        const Difference d = Compare(reference, sleeping);
        Log(Channel::Gpu, Level::Info,
            "| {} | {:.0f} s | {:.1f} %(今 {:.1f} %)| {:.3f} / {:.4f} | {:.4f} / {:.5f} | {:.2f} | {:.3f} % | {} / {} "
            "/ {} |",
            scene, seconds, 100.0 * meanAwake / pageCount, 100.0 * (pageCount - AsleepPages(sleeping)) / pageCount,
            d.maxTemperature, d.meanTemperature, d.maxSmoke, d.meanSmoke, d.maxGround, 100.0 * d.visibleShare,
            sleeping.stats[0], sleeping.stats[1], sleeping.stats[2]);
    }

    void LogDifferenceHeader() {
        Log(Channel::Gpu, Level::Info,
            "| 場面 | 時 | 起きているページ(平均・今)| 空気の |ΔT| 最大 / 平均(K)| |Δ煙| 最大 / 平均 | 地面の面の |ΔT| "
            "最大(K)| "
            "見て分かるセル(|Δ煙| > 0.02 か |ΔT| > 1 K)| 落ちた包み / 置けず残した / 液体の預かり |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|---|");
    }

    // --- rooms: 部屋 2 つと扉の熱い煙(20 s)---
    std::expected<void, std::string> Rooms(Context& context, const SleepSettings& settings) {
        const uint32_t pages[3] = {6, 1, 2};
        auto pair = CreatePair(context, pages, SCENE_ROOMS, settings);
        if (!pair)
            return std::unexpected(pair.error());

        auto initial = ReadWorld(context, pair->sleeping, true);
        if (!initial)
            return std::unexpected(initial.error());
        const int64_t smoke = TotalSmoke(*initial);

        const auto input = [](uint32_t tick) {
            TickInput result;
            if (tick == 0) {  // 扉を開けるコマンド(扉のセル x 21・y 1〜4・z 5〜6)
                result.flags = FLAG_DOOR;
                result.eventMin = PackBox(21, 1, 5);
                result.eventMax = PackBox(21, 4, 6);
            }
            return result;
        };

        // 差の床: スリープなしの 1 セルの温度を 1/16 K だけ変えた世界(流れの揺らぎがどれだけ育つか)
        auto floor = CreatePair(context, pages, SCENE_ROOMS, settings);
        if (!floor)
            return std::unexpected(floor.error());
        SleepSettings off = settings;
        off.on = false;
        if (!InitWorld(context, floor->sleeping, SCENE_ROOMS, off, 1))
            return std::unexpected("初めのパスに失敗");

        uint32_t done = 0;
        for (const uint32_t seconds : {5u, 10u, 20u}) {
            double awake = 0;
            if (auto run = Advance(context, *pair, seconds * 60 - done, input, &awake); !run)
                return run;
            if (auto run = Advance(context, *floor, seconds * 60 - done, input); !run)
                return run;
            done = seconds * 60;

            auto snapshots = ReadPair(context, *pair);
            auto floorSnapshots = ReadPair(context, *floor);
            if (!snapshots || !floorSnapshots)
                return std::unexpected("読み戻せない");
            LogDifference("部屋 2 つの熱い煙", static_cast<float>(seconds), snapshots->first, snapshots->second, awake,
                          pair->sleeping.PageCount());
            WriteSection(std::format("rooms_{:03}s", seconds), snapshots->first, snapshots->second);
            LogDifference("(差の床: なし と 1 セル +1/16 K)", static_cast<float>(seconds), floorSnapshots->first,
                          floorSnapshots->second, pair->sleeping.PageCount(), pair->sleeping.PageCount());
            Expect(TotalSmoke(snapshots->second) == smoke, "rooms: 煙の和(セル + 預かり)がスリープありで同じ");
            Expect(TotalSmoke(snapshots->first) == smoke, "rooms: 煙の和がスリープなしで同じ");
        }

        // 同じ入力で同じ結果(スリープありをもう 1 回)
        auto again = CreatePair(context, pages, SCENE_ROOMS, settings);
        if (!again)
            return std::unexpected(again.error());
        World& second = again->sleeping;
        for (uint32_t left = 20 * 60; left > 0;) {
            const uint32_t chunk = std::min(left, 600u);
            if (auto run = RunTicks(context, second, chunk, false, input); !run)
                return std::unexpected(run.error());
            left -= chunk;
        }
        auto first = ReadWorld(context, pair->sleeping, true);
        auto repeat = ReadWorld(context, second, true);
        if (!first || !repeat)
            return std::unexpected("読み戻せない");
        Expect(Fingerprint(*first) == Fingerprint(*repeat), "rooms: スリープありを 2 回回してビット単位で同じ");
        Log(Channel::Gpu, Level::Info,
            "rooms: 2 回の指紋 {:016x} / {:016x}・ウェイク {}(隣 {}・預かり {}・コマンド {}・間隔 {})・スリープ {}",
            Fingerprint(*first), Fingerprint(*repeat), first->stats[3], first->stats[5], first->stats[6],
            first->stats[7], first->stats[8], first->stats[4]);
        return {};
    }

    // --- wind: 風の通る水路(30 s)---
    std::expected<void, std::string> Wind(Context& context, const SleepSettings& settings) {
        const uint32_t pages[3] = {32, 2, 2};
        auto pair = CreatePair(context, pages, SCENE_WIND, settings);
        if (!pair)
            return std::unexpected(pair.error());

        auto initial = ReadWorld(context, pair->sleeping, true);
        if (!initial)
            return std::unexpected(initial.error());
        const int64_t smoke = TotalSmoke(*initial);

        uint32_t done = 0;
        for (const uint32_t seconds : {10u, 30u}) {
            double awake = 0;
            if (auto run = Advance(context, *pair, seconds * 60 - done, Quiet, &awake); !run)
                return run;
            done = seconds * 60;

            auto snapshots = ReadPair(context, *pair);
            if (!snapshots)
                return std::unexpected(snapshots.error());
            LogDifference("風の水路", static_cast<float>(seconds), snapshots->first, snapshots->second, awake,
                          pair->sleeping.PageCount());
            WriteSection(std::format("wind_{:03}s", seconds), snapshots->first, snapshots->second);
            Expect(TotalSmoke(snapshots->second) == smoke, "wind: 煙の和(セル + 預かり)がスリープありで同じ");
            if (seconds == 30u) {
                const Snapshot& s = snapshots->second;
                Log(Channel::Gpu, Level::Info, "wind: ウェイク {}(隣 {}・預かり {}・コマンド {}・間隔 {})・スリープ {}",
                    s.stats[3], s.stats[5], s.stats[6], s.stats[7], s.stats[8], s.stats[4]);
            }
        }
        return {};
    }

    // --- sun: 地面の世界に日の熱(D-729)---
    constexpr uint32_t SUN_PEAK_Q8 = 68;      // 1 ティックの最大(Q8 の 1/16 K)= 約 1 K/s
    constexpr uint32_t DAY_TICKS = 240 * 60;  // 縮めた 1 日(240 s)

    uint32_t SunAt(uint32_t tick) {
        const double phase = 2.0 * std::numbers::pi * static_cast<double>(tick % DAY_TICKS) / DAY_TICKS;
        return static_cast<uint32_t>(std::lround(std::max(0.0, std::sin(phase)) * SUN_PEAK_Q8));
    }

    std::expected<void, std::string> Sun(Context& context, const SleepSettings& settings) {
        const uint32_t pages[3] = {16, 4, 16};
        auto pair = CreatePair(context, pages, SCENE_GROUND, settings);
        if (!pair)
            return std::unexpected(pair.error());

        const auto input = [](uint32_t tick) {
            TickInput result;
            result.flags = FLAG_SUN;
            result.sunAdd = SunAt(tick);
            return result;
        };

        uint32_t done = 0;
        for (const uint32_t seconds : {30u, 60u, 120u}) {
            double awake = 0;
            if (auto run = Advance(context, *pair, seconds * 60 - done, input, &awake); !run)
                return run;
            done = seconds * 60;

            auto snapshots = ReadPair(context, *pair);
            if (!snapshots)
                return std::unexpected(snapshots.error());
            LogDifference("地面と日の熱", static_cast<float>(seconds), snapshots->first, snapshots->second, awake,
                          pair->sleeping.PageCount());
            WriteSection(std::format("sun_{:03}s", seconds), snapshots->first, snapshots->second);
            Log(Channel::Gpu, Level::Info, "sun {} s: 地面の面の平均 なし {:.2f} K / あり {:.2f} K(初め 293.00 K)",
                seconds, MeanSurfaceKelvin(snapshots->first), MeanSurfaceKelvin(snapshots->second));
        }
        return {};
    }

    // --- blast: 全部スリープした地面の世界で爆風。ウェイクの遅れ ---
    // 起きなかったページ: スリープなしでの変わった量の最大と、10 s 後のページの中の差(T-1471)
    void LogMissedPage(const Snapshot& reference, const Snapshot& sleeping, uint32_t page, uint32_t firstChange,
                       uint32_t sleepingChange) {
        const uint32_t px = page % reference.size[0];
        const uint32_t py = (page / reference.size[0]) % reference.size[1];
        const uint32_t pz = page / (reference.size[0] * reference.size[1]);
        uint32_t worstTemperature = 0;
        uint32_t worstSmoke = 0;
        for (uint32_t i = 0; i < 512; ++i) {
            const uint32_t x = px * 8 + (i & 7);
            const uint32_t y = py * 8 + ((i >> 3) & 7);
            const uint32_t z = pz * 8 + (i >> 6);
            const auto gap = [](uint32_t a, uint32_t b) {
                return a > b ? a - b : b - a;
            };
            worstTemperature = std::max(worstTemperature,
                                        gap(TemperatureAt(reference, x, y, z), TemperatureAt(sleeping, x, y, z)));
            worstSmoke = std::max(worstSmoke,
                                  gap(AmountOf(reference, x, y, z, SMOKE_ID), AmountOf(sleeping, x, y, z, SMOKE_ID)));
        }

        const auto pageMax = [&](const Snapshot& snapshot) {
            return page < 2048 ? snapshot.stats[STAT_PAGE_MAX + page] / 16.0 : -1.0;
        };
        Log(Channel::Gpu, Level::Info,
            "blast: 起きなかったページ ({},{},{}) 最初に変わった {}・スリープありで変わった {}・変わった量の最大(ε 倍)"
            "なし {:.2f} / あり {:.2f}・今スリープ {}・10 s の差 |ΔT| {:.3f} K・|Δ煙| {:.5f}",
            px, py, pz, firstChange, static_cast<int32_t>(sleepingChange), pageMax(reference), pageMax(sleeping),
            (sleeping.headers[page * 8] & ASLEEP) != 0, worstTemperature / 16.0, worstSmoke / 60000.0);
    }

    std::expected<void, std::string> Blast(Context& context, const SleepSettings& settings) {
        const uint32_t pages[3] = {16, 4, 16};
        auto pair = CreatePair(context, pages, SCENE_GROUND, settings);
        if (!pair)
            return std::unexpected(pair.error());

        constexpr uint32_t BLAST_TICK = 60;
        pair->reference.constants.markTick = BLAST_TICK;
        pair->sleeping.constants.markTick = BLAST_TICK;
        const float center[3] = {32.0f, 6.0f, 32.0f};  // 地面(高さ 4 m)の少し上
        constexpr float RADIUS = 4.0f;
        const auto input = [&](uint32_t tick) {
            TickInput result;
            if (tick != BLAST_TICK)
                return result;

            result.flags = FLAG_BLAST;
            std::copy_n(center, 3, result.blast);
            result.blast[3] = RADIUS;
            result.blastStrength = 10.0f;
            const auto cell = [](float meters) {
                return static_cast<uint32_t>(std::max(0.0f, meters / CELL_METERS));
            };
            result.eventMin = PackBox(cell(center[0] - RADIUS), cell(center[1] - RADIUS), cell(center[2] - RADIUS));
            result.eventMax = PackBox(cell(center[0] + RADIUS), cell(center[1] + RADIUS), cell(center[2] + RADIUS));
            return result;
        };

        if (auto run = Advance(context, *pair, BLAST_TICK, input); !run)
            return run;
        auto before = ReadWorld(context, pair->sleeping, true);
        if (!before)
            return std::unexpected(before.error());
        Log(Channel::Gpu, Level::Info, "blast: 爆風の前にスリープしているページ {} / {}", AsleepPages(*before),
            pair->sleeping.PageCount());

        uint32_t done = BLAST_TICK;
        for (const uint32_t seconds : {3u, 10u}) {
            double awake = 0;
            if (auto run = Advance(context, *pair, seconds * 60 - done, input, &awake); !run)
                return run;
            done = seconds * 60;

            auto snapshots = ReadPair(context, *pair);
            if (!snapshots)
                return std::unexpected(snapshots.error());
            LogDifference("地面の世界の爆風", static_cast<float>(seconds), snapshots->first, snapshots->second, awake,
                          pair->sleeping.PageCount());
            WriteSection(std::format("blast_{:03}s", seconds), snapshots->first, snapshots->second);
            if (seconds != 10u)
                continue;

            // ページごと: スリープなしで最初に変わった ティック と スリープありで起きた ティック
            uint32_t changed = 0;
            uint32_t late = 0;
            uint32_t missed = 0;
            uint32_t alreadyAwake = 0;
            int32_t worst = -1000;
            uint32_t histogram[4] = {};  // 遅れ ≤ 0 / 1 / 2 / > 2
            const Snapshot& reference = snapshots->first;
            const Snapshot& sleeping = snapshots->second;
            for (uint32_t page = 0; page < pair->sleeping.PageCount(); ++page) {
                const uint32_t firstChange = reference.headers[page * 8 + 5];
                if (firstChange == 0xFFFFFFFFu)
                    continue;

                ++changed;
                uint32_t firstWake = sleeping.headers[page * 8 + 6];
                if (firstWake == 0xFFFFFFFFu) {
                    // 起こされていない: 変わった時にもう起きていた(決まった間隔などで)なら、スリープありでも同じ頃に変わっている
                    const uint32_t sleepingChange = sleeping.headers[page * 8 + 5];
                    if (sleepingChange != 0xFFFFFFFFu && sleepingChange <= firstChange + 1) {
                        ++alreadyAwake;
                        firstWake = firstChange;
                    } else {
                        ++missed;
                        LogMissedPage(reference, sleeping, page, firstChange, sleepingChange);
                        continue;
                    }
                }
                const int32_t delay = static_cast<int32_t>(firstWake) - static_cast<int32_t>(firstChange);
                worst = std::max(worst, delay);
                late += delay > 1 ? 1 : 0;
                ++histogram[delay <= 0 ? 0 : (delay == 1 ? 1 : (delay == 2 ? 2 : 3))];
            }
            Log(Channel::Gpu, Level::Info,
                "blast: スリープなしで変わったページ {}・遅れ ≤ 0 / 1 / 2 / > 2 ティック = {} / {} / {} / {}・最大 "
                "{}・起きなかった {}(うち変わった時にもう起きていた {} は遅れ 0 に数えた)",
                changed, histogram[0], histogram[1], histogram[2], histogram[3], worst, missed + alreadyAwake,
                alreadyAwake);
            Expect(late == 0, "blast: ウェイクの遅れが 1 ティック以内");
        }
        return {};
    }

    // --- cost: 大きい格子の 1 ティックのコスト ---
    double Median(std::vector<double> values) {
        rng::sort(values);
        return values.empty() ? 0.0 : values[values.size() / 2];
    }

    struct TickTimes {
        std::vector<double> total;   // ms
        std::vector<double> list;    // 一覧(⓪)
        std::vector<double> wake;    // ⓪'
        std::vector<double> stages;  // ①〜⑤
    };

    TickTimes Split(const Context& context, const std::vector<uint64_t>& stamps) {
        TickTimes times;
        for (size_t i = 0; i + 4 < stamps.size(); i += 5) {
            const auto ms = [&](size_t a, size_t b) {
                return static_cast<double>(stamps[b] - stamps[a]) / context.ticksPerMillisecond;
            };
            times.total.push_back(ms(i, i + 4));
            times.list.push_back(ms(i, i + 1));
            times.wake.push_back(ms(i + 1, i + 2));
            times.stages.push_back(ms(i + 2, i + 3));
        }
        return times;
    }

    std::expected<TickTimes, std::string> TimeTicks(Context& context, World& world, uint32_t ticks) {
        TickTimes all;
        for (uint32_t left = ticks; left > 0;) {
            const uint32_t chunk = std::min(left, MAX_QUERIES / 5);
            auto stamps = RunTicks(context, world, chunk, true, Quiet);
            if (!stamps)
                return std::unexpected(stamps.error());

            const TickTimes part = Split(context, *stamps);
            all.total.insert(all.total.end(), part.total.begin(), part.total.end());
            all.list.insert(all.list.end(), part.list.begin(), part.list.end());
            all.wake.insert(all.wake.end(), part.wake.begin(), part.wake.end());
            all.stages.insert(all.stages.end(), part.stages.begin(), part.stages.end());
            left -= chunk;
        }
        return all;
    }

    void LogCost(std::string_view what, const World& world, const TickTimes& times, double awakePages) {
        const double median = Median(times.total);
        Log(Channel::Gpu, Level::Info, "| {} | {:.0f} | {:.3f} | {:.3f} | {:.3f} | {:.3f} | {:.3f} | {:.3f} |", what,
            awakePages, median, *rng::max_element(times.total), Median(times.list), Median(times.wake),
            Median(times.stages), awakePages > 0 ? median * 1e6 / (awakePages * CELLS_PER_PAGE) : 0.0);
        (void)world;
    }

    std::expected<void, std::string> Cost(Context& context, const uint32_t pages[3], const SleepSettings& settings) {
        auto created = CreateWorld(context, pages, false);
        if (!created)
            return std::unexpected(created.error());
        World& world = *created;
        const uint32_t total = world.PageCount();
        Log(Channel::Gpu, Level::Info, "cost: 格子 {} × {} × {} ページ({} ページ・{} セル)", pages[0], pages[1],
            pages[2], total, world.CellCount());
        Log(Channel::Gpu, Level::Info,
            "| 場合 | 起きているページ | ms/ティック(中央値)| 最大 | ⓪ 一覧 | ⓪' | ①〜⑤ | ns/起きているセル |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|---|");

        // スリープなし
        SleepSettings off = settings;
        off.on = false;
        if (!InitWorld(context, world, SCENE_GROUND, off))
            return std::unexpected("初めのパスに失敗");
        if (auto warm = RunTicks(context, world, 10, false, Quiet); !warm)
            return std::unexpected(warm.error());
        auto times = TimeTicks(context, world, 60);
        if (!times)
            return std::unexpected(times.error());
        LogCost("スリープなし(全部が毎ティック)", world, *times, total);

        // スリープあり・静か(N_s の後は全部スリープ。決まった間隔で 1/N_w ずつ起きる)
        if (!InitWorld(context, world, SCENE_GROUND, settings))
            return std::unexpected("初めのパスに失敗");
        if (auto warm = RunTicks(context, world, settings.quietTicks + 30, false, Quiet); !warm)
            return std::unexpected(warm.error());
        times = TimeTicks(context, world, 480);
        if (!times)
            return std::unexpected(times.error());
        auto snapshot = ReadWorld(context, world, false);
        if (!snapshot)
            return std::unexpected(snapshot.error());
        LogCost("スリープあり・静か", world, *times, MeanAwake(*snapshot, world.tick, 480));

        // 強制で起こす箱(x を切る)。スリープしている残りは静か
        for (const uint32_t share : {64u, 16u, 4u, 2u, 1u}) {
            const uint32_t columns = std::max(1u, pages[0] * pages[2] / share);
            const uint32_t depth = std::max(1u, columns / pages[0]);
            const uint32_t width = std::min(pages[0], columns);
            world.constants.forceMin = PackBox(0, 0, 0);
            world.constants.forceMax = PackBox(width - 1, pages[1] - 1, depth - 1);
            if (auto warm = RunTicks(context, world, 5, false, Quiet); !warm)
                return std::unexpected(warm.error());
            times = TimeTicks(context, world, 60);
            if (!times)
                return std::unexpected(times.error());
            snapshot = ReadWorld(context, world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());
            LogCost(std::format("強制で起こす箱 1/{}", share), world, *times, MeanAwake(*snapshot, world.tick, 60));

            // 箱を外して全部スリープに戻す
            world.constants.forceMin = PackBox(1023, 1023, 1023);
            world.constants.forceMax = 0;
            if (auto settle = RunTicks(context, world, settings.quietTicks + 5, false, Quiet); !settle)
                return std::unexpected(settle.error());
        }

        // 全部が一度に起きるティック(D-468: 負荷で遅れない。一度に起きる時の山)
        world.constants.forceMin = PackBox(0, 0, 0);
        world.constants.forceMax = PackBox(pages[0] - 1, pages[1] - 1, pages[2] - 1);
        times = TimeTicks(context, world, 8);
        if (!times)
            return std::unexpected(times.error());
        const auto rest = [](const std::vector<double>& values) {
            return Median(std::vector<double>(values.begin() + 1, values.end()));
        };
        Log(Channel::Gpu, Level::Info,
            "| 全部が一度に起きる(1 ティック目 / 2〜8 の中央値)| {} | {:.3f} / {:.3f} | ⓪' {:.3f} / {:.3f}・①〜⑤ "
            "{:.3f} / {:.3f} | | | |",
            total, times->total.front(), rest(times->total), times->wake.front(), rest(times->wake),
            times->stages.front(), rest(times->stages));
        return {};
    }

    // --- 引数 ---
    struct BenchArguments {
        std::vector<std::string> only;
        uint32_t pages[3] = {32, 8, 32};
        Conductances conductances;
    };

    std::vector<std::string> SplitNames(std::string_view text) {
        std::vector<std::string> names;
        size_t start = 0;
        while (start <= text.size()) {
            const size_t comma = text.find(',', start);
            const size_t end = comma == std::string_view::npos ? text.size() : comma;
            if (end > start)
                names.emplace_back(text.substr(start, end - start));
            if (comma == std::string_view::npos)
                break;
            start = comma + 1;
        }
        return names;
    }

    BenchArguments TakeBenchArguments(std::vector<char*>& arguments) {
        BenchArguments bench;
        std::vector<char*> rest;
        for (size_t i = 0; i < arguments.size(); ++i) {
            const std::string_view argument = arguments[i];
            if (argument == "--only" && i + 1 < arguments.size()) {
                bench.only = SplitNames(arguments[++i]);
            } else if (argument == "--k" && i + 2 < arguments.size()) {
                bench.conductances.air = static_cast<uint32_t>(std::stoul(arguments[++i]));
                bench.conductances.ground = static_cast<uint32_t>(std::stoul(arguments[++i]));
            } else if (argument == "--out" && i + 1 < arguments.size()) {
                imageFolder = arguments[++i];
            } else if (argument == "--pages" && i + 3 < arguments.size()) {
                for (uint32_t& value : bench.pages)
                    value = static_cast<uint32_t>(std::stoul(arguments[++i]));
            } else {
                rest.push_back(arguments[i]);
            }
        }
        arguments = rest;
        return bench;
    }

    bool Wanted(const BenchArguments& bench, std::string_view name) {
        return bench.only.empty() || rng::find(bench.only, name) != bench.only.end();
    }

    int Run(std::vector<char*> arguments) {
        const BenchArguments bench = TakeBenchArguments(arguments);
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_cell_sleep_bench [--warp] [--queue direct|compute] [--only rooms,wind,sun,blast,cost] "
                "[--pages x y z] [--k 空気 地面] [--out フォルダ]");
            return 2;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_sleep_bench: {}", device.error());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), options->queueType);
        if (!queue)
            return 1;

        auto context = CreateContext(device->Get(), *queue, bench.conductances);
        if (!context) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_sleep_bench: {}", context.error());
            return 1;
        }

        const SleepSettings settings;
        Log(Channel::Gpu, Level::Info,
            "決まり: N_s {} ティック・N_w {} ティック・ε 量 {} / 温度 {} (1/16 K)/ 速さ {} m/s / p' {}・預かり {} / "
            "{}・"
            "窓の和 < {}・伝導 空気 {} / 地面 {}(Q16)",
            settings.quietTicks, settings.periodicTicks, settings.epsAmount, settings.epsTemperature, settings.epsSpeed,
            settings.epsPressure, settings.depositAmount, settings.depositHeat, settings.driftLimit,
            bench.conductances.air, bench.conductances.ground);
        const std::pair<const char*, std::expected<void, std::string> (*)(Context&, const SleepSettings&)> scenes[] = {
            {"rooms", Rooms}, {"wind", Wind}, {"sun", Sun}, {"blast", Blast}};
        bool header = false;
        for (const auto& [name, function] : scenes) {
            if (!Wanted(bench, name))
                continue;
            if (!header) {
                LogDifferenceHeader();
                header = true;
            }
            if (auto done = function(*context, settings); !done) {
                Log(Channel::Gpu, Level::Error, "gpu_cell_sleep_bench {}: {}", name, done.error());
                return 1;
            }
        }

        if (Wanted(bench, "cost")) {
            if (auto done = Cost(*context, bench.pages, settings); !done) {
                Log(Channel::Gpu, Level::Error, "gpu_cell_sleep_bench cost: {}", done.error());
                return 1;
            }
        }

        if (failureCount != 0)
            Log(Channel::Gpu, Level::Error, "gpu_cell_sleep_bench: 確かめ {} 件が合わない", failureCount);

        return failureCount == 0 ? 0 : 1;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
