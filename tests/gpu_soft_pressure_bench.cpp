// gpu_soft_pressure_bench.cpp — 空気の柔らかい圧(D-714)の捨てる試作(T-1431 =
// C-2。design-cells §3・§7)。 shaders/bench/soft_pressure.hlsl の段(①
// 命令・出来事 → ② 面 → ③ 上限 → ④ 当てる)を新しい 48 B
// の頁(ADR-0548)の一様な格子で回す。
//   - 部屋 2 つと扉の場面(§3.3): 熱い煙 / 圧の高い空気 / 静かな部屋(10 分)/
//   閉じた熱い部屋 / 爆風(§3.4)を、毎刻み読み戻して数える
//     (圧の波が遠い壁に着く時間・煙の先が着く時間・p'
//     の揺れの振幅・静まるまでの時間・残る
//     p'・扉の上下の流れの向き・煙の量のずれ)
//   - 断面の煙・温度・p' の画像(PPM。--out のフォルダへ。PNG / GIF には Linux
//   側で直す)
//   - 大きい格子(32 × 32 × 16 頁)で 1 刻みの ns/セル(タイムスタンプ・30
//   刻みの中央値)
// p' の減らし方は 3 つ(β: p' を 0 へ / α: 発散の減衰 / γ: u
// の抵抗)を組で比べる(チケット T-1431)。T-1433(C-2b)で 4 つ目 η(揺れの成分 q = p' − p̄ を 0 へ。
// p̄ は p' を時定数 τ で追う)と、小刻みを分けて α を強める形を足した。 ctest
// には登録しない(合否の無い計測が主)。走らせ方: `job.py run -Preset release
// -Exe gpu_soft_pressure_bench -- --out <フォルダ>`。
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <expected>
#include <format>
#include <fstream>
#include <string>
#include <vector>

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

    // --- シェーダーの定数(soft_pressure.hlsl と同じ)---
    constexpr uint32_t PAGE_BYTES = 24576;
    constexpr uint32_t PLANE_A = 0;
    constexpr uint32_t PLANE_B = 4096;
    constexpr uint32_t PLANE_C = 12288;
    constexpr uint32_t PLANE_D = 16384;
    constexpr uint32_t PLANE_E = 20480;
    constexpr uint32_t CELLS_PER_PAGE = 512;
    constexpr uint32_t SUBSTANCE_COUNT = 256;
    constexpr uint32_t MAX_QUERIES = 512;
    constexpr uint32_t WALL_ID = 1;
    constexpr uint32_t SMOKE_ID = 6;
    constexpr uint32_t SMOKE_START = 30000;  // 部屋 A の煙(0.5)

    constexpr float CELL_METERS = 0.5f;
    constexpr float TICK_SECONDS = 1.0f / 60.0f;
    constexpr float GRAVITY = 9.81f;
    constexpr uint32_t REFERENCE_TEMPERATURE = 4688;  // 293 K(1/16 K)
    constexpr uint32_t HOT_TEMPERATURE = 6400;        // 400 K
    constexpr float INITIAL_PRESSURE = 20.0f;         // 圧の高い部屋の p'(m²/s²)
    constexpr float REST_SPEED = 0.002f;              // 静止の丸め(m/s)

    // 部屋の格子(soft_pressure.hlsl の IsRoomWall と同じ)
    constexpr uint32_t ROOM_PAGES[3] = {6, 1, 2};
    constexpr uint32_t FAR_WALL_X = 41;  // 部屋 B の奥の壁の内側のセル(扉 x 21 から 20 セル = 10 m)
    constexpr float DOOR_TO_FAR_METERS = 10.0f;
    constexpr uint32_t MID_X = 31;          // 部屋 B の中ほど(扉から 5 m)
    constexpr float DOOR_HEIGHT = 2.0f;     // m
    constexpr float DOOR_DISCHARGE = 0.6f;  // 扉の流れの縮み(流量係数 Cd)

    struct GpuConstants {
        uint32_t pagesX = 0;
        uint32_t pagesY = 0;
        uint32_t pagesZ = 0;
        uint32_t scene = 0;

        float dtOverDx = 0;
        float soundSquaredDtOverDx = 0;
        float pressureRelax = 0;
        float divergenceDamping = 0;
        float velocityDrag = 0;
        float gravityDt = 0;
        float restSpeed = 0;
        float speedCap = 0;

        uint32_t referenceTemperature = REFERENCE_TEMPERATURE;
        float initialPressure = INITIAL_PRESSURE;
        float cellMeters = CELL_METERS;
        float blastStrength = 0;

        float blastX = 0;
        float blastY = 0;
        float blastZ = 0;
        float blastRadius = 0;
        uint32_t seed = 0x1234567u;
        float oscillationRelax = 0;  // η × dt
        float memoryRate = 0;        // dt ÷ τ
        uint32_t padding = 0;
    };
    static_assert(sizeof(GpuConstants) == 96);
    constexpr uint32_t ROOT_CONSTANTS = sizeof(GpuConstants) / 4;

    // --- p' の減らし方と音速の組 ---
    struct Variant {
        const char* name = "";
        float soundSpeed = 15.0f;     // c̃(m/s)
        uint32_t substeps = 1;        // 1 刻みの小刻みの数(c̃ dt / dx ≤ 1/√3)
        float relaxPerSecond = 0;     // β(1/s)
        float divergenceDamping = 0;  // α
        float dragPerSecond = 0;      // γ(1/s)
        float oscillationPerSecond = 0;  // η(1/s。揺れの成分 q = p' − p̄ を 0 へ。T-1433)
        float memorySeconds = 0;         // τ(p̄ が p' を追う時定数)
    };

    GpuConstants MakeConstants(const Variant& variant, uint32_t scene, const uint32_t pages[3]) {
        const float dt = TICK_SECONDS / static_cast<float>(variant.substeps);
        GpuConstants constants;
        constants.pagesX = pages[0];
        constants.pagesY = pages[1];
        constants.pagesZ = pages[2];
        constants.scene = scene;
        constants.dtOverDx = dt / CELL_METERS;
        constants.soundSquaredDtOverDx = variant.soundSpeed * variant.soundSpeed * dt / CELL_METERS;
        constants.pressureRelax = variant.relaxPerSecond * dt;
        constants.divergenceDamping = variant.divergenceDamping;
        constants.velocityDrag = variant.dragPerSecond * dt;
        constants.oscillationRelax = variant.oscillationPerSecond * dt;
        constants.memoryRate = variant.memorySeconds > 0 ? dt / variant.memorySeconds : 0.0f;
        constants.gravityDt = GRAVITY * dt;
        constants.restSpeed = REST_SPEED;
        constants.speedCap = std::min(2.0f * variant.soundSpeed, CELL_METERS / dt);
        return constants;
    }

    // --- 物質の表(x 相)。値は試すための仮(ゲームの中身ではない)---
    std::vector<uint32_t> SubstanceTable() {
        std::vector<uint32_t> table(size_t{SUBSTANCE_COUNT} * 4, 0);
        table[WALL_ID * 4] = 1;   // 壁(固い)
        table[SMOKE_ID * 4] = 4;  // 煙(気体)
        return table;
    }

    struct Pipelines {
        ComPtr<ID3D12PipelineState> init;
        ComPtr<ID3D12PipelineState> openDoor;
        ComPtr<ID3D12PipelineState> blast;
        ComPtr<ID3D12PipelineState> face;
        ComPtr<ID3D12PipelineState> limit;
        ComPtr<ID3D12PipelineState> apply;
    };

    struct Context {
        ID3D12Device5* device = nullptr;
        gpu::ImmediateQueue* queue = nullptr;
        ComPtr<ID3D12RootSignature> rootSignature;
        gpu::RootSignatureLayout layout;
        Pipelines pipelines;
        gpu::ResidentBuffer substances;
        bool substancesUploaded = false;
        ComPtr<ID3D12QueryHeap> queryHeap;
        ComPtr<ID3D12Resource> timestampReadback;
        double ticksPerMillisecond = 0;
    };

    struct World {
        uint32_t pages[3] = {};
        uint32_t readIndex = 0;
        GpuConstants constants;
        uint32_t substeps = 1;
        ComPtr<ID3D12Resource> buffers[2];
        ComPtr<ID3D12Resource> limits;
        ComPtr<ID3D12Resource> stats;
        ComPtr<ID3D12Resource> readback;
        ComPtr<ID3D12Resource> statsReadback;

        [[nodiscard]] uint64_t PageCount() const { return uint64_t{pages[0]} * pages[1] * pages[2]; }
        [[nodiscard]] uint64_t CellCount() const { return PageCount() * CELLS_PER_PAGE; }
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

    std::expected<Context, std::string> CreateContext(ID3D12Device5* device, gpu::ImmediateQueue& queue) {
        Context context{.device = device, .queue = &queue};
        context.layout = {.uavCount = 4, .rootConstantCount = ROOT_CONSTANTS, .srvCount = 1};
        context.rootSignature = gpu::CreateRootSignature(device, context.layout);
        if (!context.rootSignature)
            return std::unexpected("ルート署名を作れない");

        const std::pair<ComPtr<ID3D12PipelineState>*, const char*> pipelines[] = {
            {&context.pipelines.init, "soft_pressure_init"},   {&context.pipelines.openDoor, "soft_pressure_open_door"},
            {&context.pipelines.blast, "soft_pressure_blast"}, {&context.pipelines.face, "soft_pressure_face"},
            {&context.pipelines.limit, "soft_pressure_limit"}, {&context.pipelines.apply, "soft_pressure_apply"},
        };
        for (const auto& [target, name] : pipelines) {
            auto pipeline = LoadPipeline(context, name);
            if (!pipeline)
                return std::unexpected(pipeline.error());

            *target = *pipeline;
        }

        const std::vector<uint32_t> table = SubstanceTable();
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
        const uint64_t pageBytes = world.PageCount() * PAGE_BYTES;
        for (auto& buffer : world.buffers)
            buffer = gpu::CreateBuffer(context.device, pageBytes, gpu::BufferKind::UnorderedAccess);

        world.limits = gpu::CreateBuffer(context.device, world.CellCount() * 4, gpu::BufferKind::UnorderedAccess);
        world.stats = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::UnorderedAccess);
        if (readable) {
            world.readback = gpu::CreateBuffer(context.device, pageBytes, gpu::BufferKind::Readback);
            world.statsReadback = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::Readback);
        }

        if (!world.buffers[0] || !world.buffers[1] || !world.limits || !world.stats ||
            (readable && (!world.readback || !world.statsReadback)))
            return std::unexpected("世界のバッファを作れない");

        return world;
    }

    void Bind(const Context& context, ID3D12GraphicsCommandList* list, const World& world) {
        list->SetComputeRootSignature(context.rootSignature.Get());
        list->SetComputeRootUnorderedAccessView(0, world.buffers[world.readIndex]->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(1, world.buffers[1 - world.readIndex]->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, world.limits->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(3, world.stats->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstants(context.layout.RootConstantIndex(), ROOT_CONSTANTS, &world.constants, 0);
        list->SetComputeRootShaderResourceView(context.layout.SrvIndex(0),
                                               context.substances.buffer->GetGPUVirtualAddress());
    }

    void Stage(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline, const World& world) {
        list->SetPipelineState(pipeline);
        list->Dispatch(world.pages[0], world.pages[1], world.pages[2]);
        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        list->ResourceBarrier(1, &barrier);
    }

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

    // 1 刻み = 小刻み × (② ③ ④)。小刻みごとに読みと書きを入れ替える
    void RecordTick(Recorder& recorder, World& world) {
        const Pipelines& pipelines = recorder.context->pipelines;
        for (uint32_t substep = 0; substep < world.substeps; ++substep) {
            Bind(*recorder.context, recorder.list, world);
            if (substep == 0)
                recorder.Stamp();

            for (ID3D12PipelineState* pipeline : {pipelines.face.Get(), pipelines.limit.Get(), pipelines.apply.Get()}) {
                Stage(recorder.list, pipeline, world);
                recorder.Stamp();
            }

            world.readIndex = 1 - world.readIndex;
        }
    }

    bool InitWorld(Context& context, World& world, const Variant& variant, uint32_t scene) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        if (!context.substancesUploaded) {
            gpu::RecordResidentUploads(list, std::span(&context.substances, 1));
            context.substancesUploaded = true;
        }

        world.constants = MakeConstants(variant, scene, world.pages);
        world.substeps = variant.substeps;
        world.readIndex = 0;
        Bind(context, list, world);
        Stage(list, context.pipelines.init.Get(), world);
        return context.queue->ExecuteAndWait();
    }

    // ① の命令・出来事を 1 つ流す(扉を開ける / 爆風)
    bool RunEvent(Context& context, World& world, ID3D12PipelineState* pipeline) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        Bind(context, list, world);
        Stage(list, pipeline, world);
        return context.queue->ExecuteAndWait();
    }

    std::expected<std::vector<uint64_t>, std::string> RunTicks(Context& context, World& world, uint32_t ticks,
                                                               bool timing) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return std::unexpected("コマンドリストを始められない");

        Recorder recorder{.context = &context, .list = list, .timing = timing};
        for (uint32_t tick = 0; tick < ticks; ++tick)
            RecordTick(recorder, world);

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

    // --- 読み戻して数える ---
    struct Snapshot {
        std::vector<uint8_t> bytes;
        uint32_t pages[3] = {};
        uint32_t dropped = 0;

        template <typename T>
        [[nodiscard]] T At(uint32_t x, uint32_t y, uint32_t z, uint32_t plane, uint32_t stride, uint32_t offset) const {
            const uint64_t page = (uint64_t{z >> 3} * pages[1] + (y >> 3)) * pages[0] + (x >> 3);
            const uint32_t local = ((z & 7) * 8 + (y & 7)) * 8 + (x & 7);
            T value{};
            std::memcpy(&value, bytes.data() + page * PAGE_BYTES + plane + local * stride + offset, sizeof(T));
            return value;
        }
    };

    std::expected<Snapshot, std::string> ReadWorld(const Context& context, const World& world) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return std::unexpected("読み戻しを作れない");

        gpu::RecordCopyToReadback(list, world.buffers[world.readIndex].Get(), world.readback.Get());
        gpu::RecordCopyToReadback(list, world.stats.Get(), world.statsReadback.Get());
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("読み戻しに失敗");

        Snapshot snapshot;
        std::copy_n(world.pages, 3, snapshot.pages);
        snapshot.bytes.resize(world.PageCount() * PAGE_BYTES);
        uint32_t stats[64] = {};
        if (!gpu::ReadBuffer(world.readback.Get(), std::as_writable_bytes(std::span(snapshot.bytes))) ||
            !gpu::ReadBuffer(world.statsReadback.Get(), std::as_writable_bytes(std::span(stats))))
            return std::unexpected("読み戻せない");

        snapshot.dropped = stats[0];
        return snapshot;
    }

    float HalfToFloat(uint32_t bits) {
        const uint32_t sign = (bits >> 15) & 1;
        const uint32_t exponent = (bits >> 10) & 31;
        const uint32_t mantissa = bits & 1023;
        const float value = exponent == 0
                                ? std::ldexp(static_cast<float>(mantissa), -24)
                                : std::ldexp(static_cast<float>(mantissa | 1024), static_cast<int>(exponent) - 25);
        return sign != 0 ? -value : value;
    }

    uint32_t AmountOf(const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z, uint32_t id) {
        uint32_t total = 0;
        const auto ids = snapshot.At<uint64_t>(x, y, z, PLANE_A, 8, 0);
        for (uint32_t slot = 0; slot < 8; ++slot) {
            if (((ids >> (slot * 8)) & 0xFF) == id)
                total += snapshot.At<uint16_t>(x, y, z, PLANE_B, 16, slot * 2);
        }

        return total;
    }

    bool IsWall(const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z) {
        return AmountOf(snapshot, x, y, z, WALL_ID) != 0;
    }

    float PressureAt(const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z) {
        return HalfToFloat(snapshot.At<uint16_t>(x, y, z, PLANE_D, 8, 6));
    }

    float FaceSpeedAt(const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z, uint32_t axis) {
        return HalfToFloat(snapshot.At<uint16_t>(x, y, z, PLANE_D, 8, axis * 2));
    }

    uint32_t TemperatureAt(const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z) {
        return snapshot.At<uint16_t>(x, y, z, PLANE_C, 8, 0);
    }

    uint64_t TotalSmoke(const Snapshot& snapshot) {
        uint64_t total = 0;
        for (uint32_t z = 0; z < snapshot.pages[2] * 8; ++z) {
            for (uint32_t y = 0; y < snapshot.pages[1] * 8; ++y) {
                for (uint32_t x = 0; x < snapshot.pages[0] * 8; ++x)
                    total += AmountOf(snapshot, x, y, z, SMOKE_ID);
            }
        }

        return total;
    }

    // --- 部屋の場面の 1 刻みの数 ---
    struct Sample {
        float farPressure = 0;      // 部屋 B の奥の壁のセルの |p'| の平均
        uint32_t farSmoke = 0;      // 部屋 B の奥の壁のセルの煙の最大
        uint32_t midSmoke = 0;      // 部屋 B の中ほど(扉から 5 m)の天井のセルの煙の最大
        float amplitude = 0;        // 開いたセルの |p' − 平均| の最大(揺れの振幅)
        float meanPressure = 0;     // 開いたセルの p' の平均
        float maxAbsPressure = 0;   // |p'| の最大
        float maxSpeed = 0;         // |u| の最大
        float maxPressureStep = 0;  // 1 刻みの |Δp'| の最大
        float doorTop = 0;          // 扉の上 2 段の +x の面の u の平均(A → B が +)
        float doorBottom = 0;       // 扉の下 2 段
        float checker = 0;          // 市松の模様の度合い(|p' − 隣 6 つの平均| の最大 ÷ p' の幅)
        float slosh = 0;            // |部屋 A の p' の平均 − 部屋 B の p' の平均|(部屋の大きさの揺れ。渦の局所の圧を含まない)
    };

    Sample Measure(const Snapshot& snapshot, std::vector<float>& previousPressure) {
        Sample sample;
        const uint32_t sizeX = snapshot.pages[0] * 8;
        const uint32_t sizeY = snapshot.pages[1] * 8;
        const uint32_t sizeZ = snapshot.pages[2] * 8;
        std::vector<float> pressure(size_t{sizeX} * sizeY * sizeZ, 0.0f);
        std::vector<uint8_t> open(pressure.size(), 0);
        const auto index = [&](uint32_t x, uint32_t y, uint32_t z) {
            return (size_t{z} * sizeY + y) * sizeX + x;
        };

        double sum = 0;
        double roomSum[2] = {};
        uint32_t roomCount[2] = {};
        uint32_t openCount = 0;
        uint32_t farCount = 0;
        for (uint32_t z = 0; z < sizeZ; ++z) {
            for (uint32_t y = 0; y < sizeY; ++y) {
                for (uint32_t x = 0; x < sizeX; ++x) {
                    if (IsWall(snapshot, x, y, z))
                        continue;

                    const float p = PressureAt(snapshot, x, y, z);
                    pressure[index(x, y, z)] = p;
                    open[index(x, y, z)] = 1;
                    sum += p;
                    ++openCount;
                    if (x != 21) {
                        roomSum[x < 21 ? 0 : 1] += p;
                        ++roomCount[x < 21 ? 0 : 1];
                    }
                    sample.maxAbsPressure = std::max(sample.maxAbsPressure, std::abs(p));
                    for (uint32_t axis = 0; axis < 3; ++axis)
                        sample.maxSpeed = std::max(sample.maxSpeed, std::abs(FaceSpeedAt(snapshot, x, y, z, axis)));
                    if (!previousPressure.empty())
                        sample.maxPressureStep = std::max(sample.maxPressureStep,
                                                          std::abs(p - previousPressure[index(x, y, z)]));
                    if (x == MID_X && y == 6)
                        sample.midSmoke = std::max(sample.midSmoke, AmountOf(snapshot, x, y, z, SMOKE_ID));
                    if (x == FAR_WALL_X) {
                        sample.farPressure += std::abs(p);
                        sample.farSmoke = std::max(sample.farSmoke, AmountOf(snapshot, x, y, z, SMOKE_ID));
                        ++farCount;
                    }
                }
            }
        }

        sample.meanPressure = openCount == 0 ? 0.0f : static_cast<float>(sum / openCount);
        if (roomCount[0] != 0 && roomCount[1] != 0)
            sample.slosh = static_cast<float>(std::abs(roomSum[0] / roomCount[0] - roomSum[1] / roomCount[1]));
        sample.farPressure = farCount == 0 ? 0.0f : sample.farPressure / static_cast<float>(farCount);
        float lowest = 0;
        float highest = 0;
        float checker = 0;
        for (uint32_t z = 1; z + 1 < sizeZ; ++z) {
            for (uint32_t y = 1; y + 1 < sizeY; ++y) {
                for (uint32_t x = 1; x + 1 < sizeX; ++x) {
                    if (open[index(x, y, z)] == 0)
                        continue;

                    const float p = pressure[index(x, y, z)];
                    sample.amplitude = std::max(sample.amplitude, std::abs(p - sample.meanPressure));
                    lowest = std::min(lowest, p);
                    highest = std::max(highest, p);
                    const size_t neighbors[6] = {index(x + 1, y, z), index(x - 1, y, z), index(x, y + 1, z),
                                                 index(x, y - 1, z), index(x, y, z + 1), index(x, y, z - 1)};
                    float neighborSum = 0;
                    bool allOpen = true;
                    for (const size_t neighbor : neighbors) {
                        allOpen = allOpen && open[neighbor] != 0;
                        neighborSum += pressure[neighbor];
                    }
                    if (allOpen)
                        checker = std::max(checker, std::abs(p - neighborSum / 6.0f));
                }
            }
        }

        sample.checker = highest - lowest > 1.0e-3f ? checker / (highest - lowest) : 0.0f;
        for (uint32_t z = 5; z <= 6; ++z) {
            for (uint32_t y = 1; y <= 2; ++y)
                sample.doorBottom += FaceSpeedAt(snapshot, 21, y, z, 0) / 4.0f;
            for (uint32_t y = 3; y <= 4; ++y)
                sample.doorTop += FaceSpeedAt(snapshot, 21, y, z, 0) / 4.0f;
        }

        previousPressure = std::move(pressure);
        return sample;
    }

    // --- 画像(PPM)。上から: 縦の断面(扉の中 z 5)の煙 / 温度、平面(高さ 2.5 m・y
    // 5)の煙 / p' ---
    struct Rgb {
        uint8_t r = 0;
        uint8_t g = 0;
        uint8_t b = 0;
    };

    constexpr Rgb WALL_COLOR{55, 58, 70};
    constexpr Rgb DOOR_COLOR{150, 95, 40};
    constexpr uint32_t PIXELS_PER_CELL = 10;
    constexpr uint32_t IMAGE_CELLS_X = 43;

    uint8_t Channel8(float value) {
        return static_cast<uint8_t>(std::clamp(value, 0.0f, 255.0f));
    }

    Rgb SmokeColor(uint32_t smoke) {
        const float shade = 255.0f * (1.0f - 0.85f * std::min(static_cast<float>(smoke) / SMOKE_START, 1.0f));
        return {Channel8(shade), Channel8(shade), Channel8(shade * 0.95f + 8.0f)};
    }

    Rgb TemperatureColor(uint32_t temperature) {
        const float hot = std::clamp(
            static_cast<float>(static_cast<int>(temperature) - static_cast<int>(REFERENCE_TEMPERATURE)) /
                static_cast<float>(HOT_TEMPERATURE - REFERENCE_TEMPERATURE),
            0.0f, 1.0f);
        return {255, Channel8(255.0f * (1.0f - 0.8f * hot)), Channel8(255.0f * (1.0f - hot))};
    }

    Rgb PressureColor(float pressure, float range) {
        const float level = std::clamp(pressure / range, -1.0f, 1.0f);
        const float fade = 255.0f * (1.0f - std::abs(level));
        return level >= 0 ? Rgb{255, Channel8(fade), Channel8(fade)} : Rgb{Channel8(fade), Channel8(fade), 255};
    }

    enum class Panel : uint8_t { SectionSmoke, SectionTemperature, PlanSmoke, PlanPressure };

    bool DoorClosed(const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z) {
        return (snapshot.At<uint16_t>(x, y, z, PLANE_E, 8, 6) & 1) != 0;
    }

    Rgb PanelColor(const Snapshot& snapshot, Panel panel, uint32_t x, uint32_t row, float pressureRange) {
        const bool section = panel == Panel::SectionSmoke || panel == Panel::SectionTemperature;
        const uint32_t y = section ? 7 - row : 5;
        const uint32_t z = section ? 5 : row;
        if (IsWall(snapshot, x, y, z))
            return WALL_COLOR;
        if (DoorClosed(snapshot, x, y, z))
            return DOOR_COLOR;

        switch (panel) {
            case Panel::SectionSmoke:
            case Panel::PlanSmoke: return SmokeColor(AmountOf(snapshot, x, y, z, SMOKE_ID));
            case Panel::SectionTemperature: return TemperatureColor(TemperatureAt(snapshot, x, y, z));
            case Panel::PlanPressure: return PressureColor(PressureAt(snapshot, x, y, z), pressureRange);
        }

        return WALL_COLOR;
    }

    bool WriteFrame(const fs::path& path, const Snapshot& snapshot, float pressureRange) {
        constexpr Panel PANELS[] = {Panel::SectionSmoke, Panel::SectionTemperature, Panel::PlanSmoke,
                                    Panel::PlanPressure};
        constexpr uint32_t GAP = 6;
        const uint32_t width = IMAGE_CELLS_X * PIXELS_PER_CELL;
        uint32_t height = 0;
        for (const Panel panel : PANELS)
            height += (panel == Panel::SectionSmoke || panel == Panel::SectionTemperature ? 8 : 12) * PIXELS_PER_CELL +
                      GAP;

        std::vector<Rgb> image(size_t{width} * height, Rgb{235, 235, 235});
        uint32_t top = 0;
        for (const Panel panel : PANELS) {
            const uint32_t rows = panel == Panel::SectionSmoke || panel == Panel::SectionTemperature ? 8 : 12;
            for (uint32_t row = 0; row < rows; ++row) {
                for (uint32_t x = 0; x < IMAGE_CELLS_X; ++x) {
                    const Rgb color = PanelColor(snapshot, panel, x, row, pressureRange);
                    for (uint32_t py = 0; py < PIXELS_PER_CELL; ++py) {
                        for (uint32_t px = 0; px < PIXELS_PER_CELL; ++px)
                            image[size_t{top + row * PIXELS_PER_CELL + py} * width + x * PIXELS_PER_CELL + px] = color;
                    }
                }
            }

            top += rows * PIXELS_PER_CELL + GAP;
        }

        std::ofstream file(path, std::ios::binary);
        file << std::format("P6\n{} {}\n255\n", width, height);
        file.write(reinterpret_cast<const char*>(image.data()),
                   static_cast<std::streamsize>(image.size() * sizeof(Rgb)));
        return file.good();
    }

    // --- 部屋の場面を回す ---
    struct RoomRun {
        uint32_t scene = 1;
        bool openDoor = true;
        bool blast = false;
        float seconds = 15.0f;
        std::vector<float> frameSeconds;
        std::string imageLabel;  // 空なら画像を出さない
        float pressureRange = INITIAL_PRESSURE;
    };

    struct RoomResult {
        std::vector<Sample> samples;  // [0] = 初め(命令の後)、[n] = n 刻みの後
        uint64_t smokeStart = 0;
        uint64_t smokeEnd = 0;
        uint32_t dropped = 0;
        Snapshot first;
        Snapshot last;
    };

    struct Paths {
        fs::path imageFolder;
    };

    std::expected<RoomResult, std::string> RunRoom(Context& context, World& world, const Variant& variant,
                                                   const RoomRun& run, const Paths& paths) {
        if (!InitWorld(context, world, variant, run.scene))
            return std::unexpected("初めの段に失敗");
        if (run.openDoor && !RunEvent(context, world, context.pipelines.openDoor.Get()))
            return std::unexpected("扉を開ける命令に失敗");
        if (run.blast) {
            world.constants.blastX = 5.0f;
            world.constants.blastY = 1.75f;
            world.constants.blastZ = 3.0f;
            world.constants.blastRadius = 4.0f;
            world.constants.blastStrength = 10.0f;
            if (!RunEvent(context, world, context.pipelines.blast.Get()))
                return std::unexpected("爆風の出来事に失敗");
        }

        RoomResult result;
        std::vector<float> previous;
        const auto ticks = static_cast<uint32_t>(std::lround(run.seconds / TICK_SECONDS));
        size_t nextFrame = 0;
        for (uint32_t tick = 0; tick <= ticks; ++tick) {
            if (tick != 0) {
                if (auto ran = RunTicks(context, world, 1, false); !ran)
                    return std::unexpected(ran.error());
            }

            auto snapshot = ReadWorld(context, world);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            result.samples.push_back(Measure(*snapshot, previous));
            if (tick == 0) {
                result.smokeStart = TotalSmoke(*snapshot);
                result.first = *snapshot;
            }
            if (!run.imageLabel.empty() && nextFrame < run.frameSeconds.size() &&
                tick == static_cast<uint32_t>(std::lround(run.frameSeconds[nextFrame] / TICK_SECONDS))) {
                const fs::path path = paths.imageFolder / std::format("{}_{:02}_t{:05.2f}s.ppm", run.imageLabel,
                                                                      nextFrame, run.frameSeconds[nextFrame]);
                if (!WriteFrame(path, *snapshot, run.pressureRange))
                    Log(Channel::Gpu, Level::Warning, "画像を書けない: {}", path.string());
                ++nextFrame;
            }

            if (tick == ticks) {
                result.smokeEnd = TotalSmoke(*snapshot);
                result.dropped = snapshot->dropped;
                result.last = std::move(*snapshot);
            }
        }

        return result;
    }

    float TickToSeconds(size_t tick) {
        return static_cast<float>(tick) * TICK_SECONDS;
    }

    // 条件が初めて立つ時間(秒)。立たなければ −1
    template <typename Predicate>
    float FirstSeconds(const std::vector<Sample>& samples, Predicate predicate) {
        for (size_t tick = 0; tick < samples.size(); ++tick) {
            if (predicate(samples[tick]))
                return TickToSeconds(tick);
        }

        return -1.0f;
    }

    // 静まった時間: これより後は ずっと |u| < 0.01 m/s かつ 1 刻みの |Δp'| < 0.01
    // m²/s²。最後まで静まらなければ −1
    float SettleSeconds(const std::vector<Sample>& samples) {
        for (size_t tick = samples.size(); tick-- > 0;) {
            const Sample& sample = samples[tick];
            if (sample.maxSpeed >= 0.01f || sample.maxPressureStep >= 0.01f)
                return tick + 1 == samples.size() ? -1.0f : TickToSeconds(tick + 1);
        }

        return 0.0f;
    }

    // 揺れが最大の 1/10 を下回ったまま戻らない時間(秒)。最後まで下回らなければ −1
    float TenthSeconds(const std::vector<Sample>& samples, float peak) {
        for (size_t tick = samples.size(); tick-- > 0;) {
            if (samples[tick].amplitude >= peak / 10.0f)
                return tick + 1 == samples.size() ? -1.0f : TickToSeconds(tick + 1);
        }

        return 0.0f;
    }

    // 部屋の大きさの揺れ(A と B の平均の差)が最大の 1/10 を下回ったまま戻らない時間
    float SloshTenthSeconds(const std::vector<Sample>& samples) {
        float peak = 0;
        for (const Sample& sample : samples)
            peak = std::max(peak, sample.slosh);
        for (size_t tick = samples.size(); tick-- > 0;) {
            if (samples[tick].slosh >= peak / 10.0f)
                return tick + 1 == samples.size() ? -1.0f : TickToSeconds(tick + 1);
        }

        return 0.0f;
    }

    float PeakAmplitude(const std::vector<Sample>& samples, float fromSeconds, float toSeconds) {
        float peak = 0;
        for (size_t tick = 0; tick < samples.size(); ++tick) {
            const float time = TickToSeconds(tick);
            if (time >= fromSeconds && time <= toSeconds)
                peak = std::max(peak, samples[tick].amplitude);
        }

        return peak;
    }

    // --- 確かめ ---
    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        Log(Channel::Gpu, condition ? Level::Info : Level::Error, "{} {}", condition ? "OK  " : "FAILED", text);
        if (!condition)
            ++failureCount;
    }

    void ExpectConserved(const RoomResult& result, std::string_view what) {
        Expect(result.smokeStart == result.smokeEnd && result.dropped == 0,
               std::format("{}: 煙の量の和がビット単位で同じ({} → {})・枠が足りず落ちた包み {}", what,
                           result.smokeStart, result.smokeEnd, result.dropped));
    }

    // 部屋 B の天井(y 6)と床(y 1)の煙の平均
    std::pair<double, double> RoomBLayers(const Snapshot& snapshot) {
        double ceiling = 0;
        double floor = 0;
        uint32_t count = 0;
        for (uint32_t z = 1; z <= 10; ++z) {
            for (uint32_t x = 22; x <= 41; ++x) {
                ceiling += AmountOf(snapshot, x, 6, z, SMOKE_ID);
                floor += AmountOf(snapshot, x, 1, z, SMOKE_ID);
                ++count;
            }
        }

        return {ceiling / count / SMOKE_START, floor / count / SMOKE_START};
    }

    std::vector<float> Frames(std::initializer_list<float> seconds) {
        return std::vector<float>(seconds);
    }

    // 圧の高い空気(場面 2): 渡る時間・揺れ・静まる・残る p'
    std::expected<void, std::string> PressureScene(Context& context, World& world, const Variant& variant,
                                                   const Paths& paths, bool images) {
        RoomRun run{.scene = 2, .seconds = 20.0f};
        if (images) {
            run.frameSeconds = Frames({0.0f, 0.25f, 0.5f, 0.75f, 1.0f, 2.0f, 4.0f, 8.0f, 20.0f});
            run.imageLabel = std::format("pressure_{}", variant.name);
        }

        auto result = RunRoom(context, world, variant, run, paths);
        if (!result)
            return std::unexpected(result.error());

        const auto& samples = result->samples;
        const float arrival = FirstSeconds(samples,
                                           [](const Sample& s) { return s.farPressure > 0.01f * INITIAL_PRESSURE; });
        const float expected = DOOR_TO_FAR_METERS / variant.soundSpeed;
        const float smoke = FirstSeconds(samples, [](const Sample& s) { return s.farSmoke >= SMOKE_START / 100; });
        const float peak = PeakAmplitude(samples, 0.0f, 2.0f);
        const Sample& end = samples.back();
        Log(Channel::Gpu, Level::Info,
            "| {} | 圧の高い空気 | 渡る {:.2f} s(10 m ÷ c̃ = {:.2f} s・{:+.0f} %)| "
            "煙の先 {:.2f} s | 揺れ 最大 {:.2f} → 3 s {:.3f}・10 s {:.4f} "
            "m²/s²・1/10 まで {:.2f} s | A − B の平均の差が 1/10 まで {:.2f} s | 静まる {:.2f} s | 20 s の p' 平均 {:.3f}・最大 {:.3f}・|u| "
            "{:.4f} |",
            variant.name, arrival, expected, (arrival / expected - 1.0f) * 100.0f, smoke, peak,
            samples[std::min<size_t>(180, samples.size() - 1)].amplitude,
            samples[std::min<size_t>(600, samples.size() - 1)].amplitude, TenthSeconds(samples, peak),
            SloshTenthSeconds(samples), SettleSeconds(samples), end.meanPressure, end.maxAbsPressure, end.maxSpeed);
        ExpectConserved(*result, std::format("{} 圧の高い空気", variant.name));
        return {};
    }

    // 熱い煙(場面 1): 煙の先・扉の上下の流れの向き・部屋 B の層・市松
    std::expected<void, std::string> SmokeScene(Context& context, World& world, const Variant& variant,
                                                const Paths& paths, bool images) {
        RoomRun run{.scene = 1, .seconds = 20.0f, .pressureRange = 4.0f};
        if (images) {
            for (uint32_t frame = 0; frame <= 40; ++frame)
                run.frameSeconds.push_back(0.5f * static_cast<float>(frame));  // GIF 用に 0.5 s ごと
            run.imageLabel = std::format("smoke_{}", variant.name);
        }

        auto result = RunRoom(context, world, variant, run, paths);
        if (!result)
            return std::unexpected(result.error());

        const auto& samples = result->samples;
        float top = 0;
        float bottom = 0;
        for (size_t tick = 30; tick <= 180 && tick < samples.size(); ++tick) {
            top += samples[tick].doorTop / 151.0f;
            bottom += samples[tick].doorBottom / 151.0f;
        }

        float lateTop = 0;
        for (size_t tick = 60; tick <= 300 && tick < samples.size(); ++tick)
            lateTop += samples[tick].doorTop / 241.0f;

        const float smoke = FirstSeconds(samples, [](const Sample& s) { return s.farSmoke >= SMOKE_START / 100; });
        const float mid = FirstSeconds(samples, [](const Sample& s) { return s.midSmoke >= SMOKE_START / 100; });
        const auto [ceilingShare, floorShare] = RoomBLayers(result->last);
        const Sample& end = samples.back();
        // 扉の入れ替わりの流れの簡単な理論: 中立面が扉の中ほどなら上半分の平均の速さ = Cd × (2/3) × √(g' H)・
        // g' = g (1 − T基準 / T)(400 K と 293 K)・H = 扉の高さ
        const float reduced = GRAVITY * (1.0f - static_cast<float>(REFERENCE_TEMPERATURE) / HOT_TEMPERATURE);
        const float theory = DOOR_DISCHARGE * (2.0f / 3.0f) * std::sqrt(reduced * DOOR_HEIGHT);
        Log(Channel::Gpu, Level::Info,
            "| {} | 熱い煙 | 煙の先が 5 m {:.2f} s・奥の壁 {:.2f} s | 扉の上 {:+.2f}・下 {:+.2f} "
            "m/s(0.5〜3 s の平均)・上 {:+.2f}(1〜5 s)| 理論 {:.2f} m/s・比 {:.2f}(0.5〜3 s)/ {:.2f}(1〜5 s)| "
            "20 s の部屋 B 天井 {:.3f}・床 {:.3f} | 市松 {:.3f} | 静まる {:.2f} s | 20 s の |u| {:.3f}・p' 最大 {:.2f} |",
            variant.name, mid, smoke, top, bottom, lateTop, theory, top / theory, lateTop / theory, ceilingShare,
            floorShare, end.checker, SettleSeconds(samples), end.maxSpeed, end.maxAbsPressure);
        ExpectConserved(*result, std::format("{} 熱い煙", variant.name));
        return {};
    }

    // 閉じた熱い部屋(場面 1 で扉を開けない): 釣り合った静水圧のまま静かか
    std::expected<void, std::string> ClosedHotRoom(Context& context, World& world, const Variant& variant,
                                                   const Paths& paths) {
        auto result = RunRoom(context, world, variant, RoomRun{.scene = 1, .openDoor = false, .seconds = 30.0f}, paths);
        if (!result)
            return std::unexpected(result.error());

        const auto& samples = result->samples;
        float lastSecondSpeed = 0;
        for (size_t tick = samples.size() - 60; tick < samples.size(); ++tick)
            lastSecondSpeed = std::max(lastSecondSpeed, samples[tick].maxSpeed);

        float peakSpeed = 0;
        for (const Sample& sample : samples)
            peakSpeed = std::max(peakSpeed, sample.maxSpeed);

        Log(Channel::Gpu, Level::Info,
            "| {} | 閉じた熱い部屋 30 s | |u| の最大 {:.4f}・最後の 1 s {:.4f} m/s | "
            "最後の |Δp'| {:.5f} | p' 最大 {:.2f}(初め {:.2f})| 静まる {:.2f} s |",
            variant.name, peakSpeed, lastSecondSpeed, samples.back().maxPressureStep, samples.back().maxAbsPressure,
            samples.front().maxAbsPressure, SettleSeconds(samples));
        Log(Channel::Gpu, Level::Info, "| {} | 閉じた熱い部屋 30 s | 初めと終わりがビット単位で同じ: {} |", variant.name,
            result->first.bytes == result->last.bytes ? "はい" : "いいえ");
        return {};
    }

    // 爆風(場面 4): 一瞬の押しの後に柔らかい圧が広げる
    std::expected<void, std::string> BlastScene(Context& context, World& world, const Variant& variant,
                                                const Paths& paths, bool images) {
        RoomRun run{.scene = 4, .blast = true, .seconds = 8.0f, .pressureRange = 30.0f};
        if (images) {
            run.frameSeconds = Frames({0.0f, 0.1f, 0.25f, 0.5f, 1.0f, 2.0f, 4.0f, 8.0f});
            run.imageLabel = std::format("blast_{}", variant.name);
        }

        auto result = RunRoom(context, world, variant, run, paths);
        if (!result)
            return std::unexpected(result.error());

        const auto& samples = result->samples;
        float peakPressure = 0;
        for (const Sample& sample : samples)
            peakPressure = std::max(peakPressure, sample.maxAbsPressure);

        const float arrival = FirstSeconds(samples, [](const Sample& s) { return s.farPressure > 0.1f; });
        Log(Channel::Gpu, Level::Info,
            "| {} | 爆風 | 押しの直後の |u| 最大 {:.1f} m/s | p' の最大 {:.1f} | "
            "部屋 B の奥の壁 |p'| > 0.1 {:.2f} s | 静まる {:.2f} s | 8 s の p' 平均 "
            "{:.3f} |",
            variant.name, samples.front().maxSpeed, peakPressure, arrival, SettleSeconds(samples),
            samples.back().meanPressure);
        ExpectConserved(*result, std::format("{} 爆風", variant.name));
        return {};
    }

    // 静かな部屋(場面 3・同じ温度・扉は開いている): 10 分間 u と p' が全部 0
    // のまま(ビット単位で動かない)
    std::expected<void, std::string> QuietRoom(Context& context, World& world, const Variant& variant) {
        if (!InitWorld(context, world, variant, 3))
            return std::unexpected("初めの段に失敗");

        auto before = ReadWorld(context, world);
        if (!before)
            return std::unexpected(before.error());

        for (uint32_t done = 0; done < 36000; done += 600) {
            if (auto ran = RunTicks(context, world, 600, false); !ran)
                return std::unexpected(ran.error());
        }

        auto after = ReadWorld(context, world);
        if (!after)
            return std::unexpected(after.error());

        Expect(before->bytes == after->bytes, std::format("{} 静かな部屋: 10 分(36000 刻み)でビット単位で同じ(u・p' "
                                                          "は 0 のまま)",
                                                          variant.name));
        return {};
    }

    // 同じ場面を 2 回回してビット単位で同じか
    std::expected<void, std::string> Repeatable(Context& context, World& world, const Variant& variant,
                                                const Paths& paths) {
        const RoomRun run{.scene = 1, .seconds = 5.0f};
        auto first = RunRoom(context, world, variant, run, paths);
        auto second = RunRoom(context, world, variant, run, paths);
        if (!first || !second)
            return std::unexpected("場面を回せない");

        Expect(first->last.bytes == second->last.bytes,
               std::format("{} 熱い煙 300 刻みを 2 回: ビット単位で同じ", variant.name));
        return {};
    }

    // --- 測る(大きい格子)---
    double Median(std::vector<double> values) {
        rng::sort(values);
        return values.empty() ? 0.0 : values[values.size() / 2];
    }

    std::expected<void, std::string> MeasureCost(Context& context, World& world, const Variant& variant) {
        constexpr uint32_t WARM_TICKS = 10;
        constexpr uint32_t MEASURED_TICKS = 30;
        if (!InitWorld(context, world, variant, 0))
            return std::unexpected("初めの段に失敗");
        if (auto warm = RunTicks(context, world, WARM_TICKS, false); !warm)
            return std::unexpected(warm.error());

        auto stamps = RunTicks(context, world, MEASURED_TICKS, true);
        if (!stamps)
            return std::unexpected(stamps.error());

        const uint32_t perTick = 1 + 3 * variant.substeps;
        std::vector<double> tickTimes;
        std::vector<std::vector<double>> stageTimes(3);
        for (uint32_t tick = 0; tick < MEASURED_TICKS; ++tick) {
            const uint64_t* tickStamps = stamps->data() + size_t{tick} * perTick;
            tickTimes.push_back(static_cast<double>(tickStamps[perTick - 1] - tickStamps[0]) /
                                context.ticksPerMillisecond);
            double stage[3] = {};
            for (uint32_t index = 1; index < perTick; ++index)
                stage[(index - 1) % 3] += static_cast<double>(tickStamps[index] - tickStamps[index - 1]) /
                                          context.ticksPerMillisecond;
            for (uint32_t index = 0; index < 3; ++index)
                stageTimes[index].push_back(stage[index]);
        }

        const double tickMs = Median(tickTimes);
        const double cells = static_cast<double>(world.CellCount());
        Log(Channel::Gpu, Level::Info,
            "| {} | c̃ {:.0f} m/s・小刻み {} | {}×{}×{} 頁({:.1f} 万セル) | {:.3f} | "
            "**{:.2f}** | {:.2f} / {:.2f} / {:.2f} |",
            variant.name, variant.soundSpeed, variant.substeps, world.pages[0], world.pages[1], world.pages[2],
            cells / 1.0e4, tickMs, tickMs * 1.0e6 / cells, Median(stageTimes[0]) * 1.0e6 / cells,
            Median(stageTimes[1]) * 1.0e6 / cells, Median(stageTimes[2]) * 1.0e6 / cells);
        return {};
    }

    // --- 組 ---
    // β(p' を 0 へ。design-cells §3.1 の形)/ α(発散の減衰。3D の市松の揺れを消す)/ γ(u の抵抗。部屋の大きさの揺れと渦を消す)を
    // c̃ 15・30 で。α は c̃ dt / dx = 0.5 では α ≤ 1/6 で安定(λ(1 + 2α) ≤ 4・λ = 3。1 回目の α 0.3 は市松が育った。T-1431)
    // T-1433(C-2b): γ = 0 で「圧の揺れだけを静める」形を比べる。
    //   osc = η(揺れの成分 q = p' − p̄ を 0 へ・p̄ は時定数 τ で p' を追う。止まった状態は q = 0 なので触らない)
    //   s2 / s3 = 小刻みを分けて α を強める(c̃ dt / dx が小さいほど α の上限 (4/λ − 1)/2 が上がる。s2: α ≤ 2.2・s3: α ≤ 5.5)
    constexpr Variant VARIANTS[] = {
        {.name = "c15-beta", .soundSpeed = 15.0f, .substeps = 1, .relaxPerSecond = 1.0f},
        {.name = "c15-alpha", .soundSpeed = 15.0f, .substeps = 1, .divergenceDamping = 0.12f},
        {.name = "c15-drag", .soundSpeed = 15.0f, .substeps = 1, .divergenceDamping = 0.12f, .dragPerSecond = 1.5f},
        {.name = "c15-osc3",
         .soundSpeed = 15.0f,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 3.0f,
         .memorySeconds = 1.0f},
        {.name = "c15-osc4",
         .soundSpeed = 15.0f,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 4.0f,
         .memorySeconds = 1.0f},
        {.name = "c15-osc6",
         .soundSpeed = 15.0f,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 6.0f,
         .memorySeconds = 0.5f},
        {.name = "c15-osc8",
         .soundSpeed = 15.0f,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 8.0f,
         .memorySeconds = 1.0f},
        {.name = "c15-osc2-t1",
         .soundSpeed = 15.0f,
         .substeps = 1,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 2.0f,
         .memorySeconds = 1.0f},
        {.name = "c15-osc2-t07",
         .soundSpeed = 15.0f,
         .substeps = 1,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 2.0f,
         .memorySeconds = 0.7f},
        {.name = "c15-osc3-t07",
         .soundSpeed = 15.0f,
         .substeps = 1,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 3.0f,
         .memorySeconds = 0.7f},
        {.name = "c15-osc4-t06",
         .soundSpeed = 15.0f,
         .substeps = 1,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 4.0f,
         .memorySeconds = 0.6f},
        {.name = "c15-osc2-t15",
         .soundSpeed = 15.0f,
         .substeps = 1,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 2.0f,
         .memorySeconds = 1.5f},
        {.name = "c15-osc15-t2",
         .soundSpeed = 15.0f,
         .substeps = 1,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 1.5f,
         .memorySeconds = 2.0f},
        {.name = "c30-osc3-t05",
         .soundSpeed = 30.0f,
         .substeps = 2,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 3.0f,
         .memorySeconds = 0.5f},
        {.name = "c30-osc2-t1",
         .soundSpeed = 30.0f,
         .substeps = 2,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 2.0f,
         .memorySeconds = 1.0f},
        {.name = "c30-osc4-t07",
         .soundSpeed = 30.0f,
         .substeps = 2,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 4.0f,
         .memorySeconds = 0.7f},
        {.name = "c15-s2a15", .soundSpeed = 15.0f, .substeps = 2, .divergenceDamping = 1.5f},
        {.name = "c15-s3a3", .soundSpeed = 15.0f, .substeps = 3, .divergenceDamping = 3.0f},
        {.name = "c30-osc4",
         .soundSpeed = 30.0f,
         .substeps = 2,
         .divergenceDamping = 0.12f,
         .oscillationPerSecond = 4.0f,
         .memorySeconds = 1.0f},
    };

    bool Listed(const std::vector<std::string>& names, std::string_view name) {
        return rng::find(names, name) != names.end();
    }

    std::vector<std::string> SplitNames(std::string_view text) {
        std::vector<std::string> names;
        size_t start = 0;
        while (start <= text.size()) {
            const size_t end = std::min(text.find(',', start), text.size());
            if (end > start)
                names.emplace_back(text.substr(start, end - start));
            start = end + 1;
        }

        return names;
    }

    struct BenchArguments {
        uint32_t pages[3] = {32, 32, 16};
        fs::path out = "c2_images";
        std::vector<std::string> only;    // 空なら全部の組
        std::vector<std::string> images;  // 画像を出す組
        std::vector<std::string> cost;    // 費用を測る組(空なら c15-drag)
        bool skipRooms = false;
        bool skipCost = false;
    };

    BenchArguments TakeBenchArguments(std::vector<char*>& arguments) {
        BenchArguments bench;
        for (size_t index = 1; index < arguments.size();) {
            const std::string_view name = arguments[index];
            if (name == "--pages" && index + 3 < arguments.size()) {
                for (uint32_t axis = 0; axis < 3; ++axis)
                    bench.pages[axis] = std::clamp<uint32_t>((uint32_t)std::stoul(arguments[index + 1 + axis]), 1, 64);
                arguments.erase(arguments.begin() + (std::ptrdiff_t)index,
                                arguments.begin() + (std::ptrdiff_t)index + 4);
            } else if (name == "--out" && index + 1 < arguments.size()) {
                bench.out = arguments[index + 1];
                arguments.erase(arguments.begin() + (std::ptrdiff_t)index,
                                arguments.begin() + (std::ptrdiff_t)index + 2);
            } else if ((name == "--only" || name == "--images" || name == "--cost") && index + 1 < arguments.size()) {
                (name == "--only" ? bench.only : (name == "--images" ? bench.images : bench.cost)) =
                    SplitNames(arguments[index + 1]);
                arguments.erase(arguments.begin() + (std::ptrdiff_t)index,
                                arguments.begin() + (std::ptrdiff_t)index + 2);
            } else if (name == "--skip-rooms" || name == "--skip-cost") {
                (name == "--skip-rooms" ? bench.skipRooms : bench.skipCost) = true;
                arguments.erase(arguments.begin() + (std::ptrdiff_t)index);
            } else {
                ++index;
            }
        }

        return bench;
    }

    std::expected<void, std::string> RunRooms(Context& context, const Paths& paths, const BenchArguments& bench) {
        auto world = CreateWorld(context, ROOM_PAGES, true);
        if (!world)
            return std::unexpected(world.error());

        Log(Channel::Gpu, Level::Info, "部屋 2 つ(各 10 × 3 × 5 m)と扉(1 × 2 m)・dx 0.5 m・1 刻み 1/60 s");
        for (const Variant& variant : VARIANTS) {
            if (!bench.only.empty() && !Listed(bench.only, variant.name))
                continue;

            const bool images = Listed(bench.images, variant.name);
            if (auto done = PressureScene(context, *world, variant, paths, images); !done)
                return done;
            if (auto done = SmokeScene(context, *world, variant, paths, images); !done)
                return done;
            if (auto done = ClosedHotRoom(context, *world, variant, paths); !done)
                return done;
            if (auto done = BlastScene(context, *world, variant, paths, images); !done)
                return done;
        }

        for (const Variant& variant : VARIANTS) {
            if (!bench.only.empty() && !Listed(bench.only, variant.name))
                continue;
            if (auto done = QuietRoom(context, *world, variant); !done)
                return done;
            if (auto done = Repeatable(context, *world, variant, paths); !done)
                return done;
        }

        return {};
    }

    int Run(std::vector<char*> arguments) {
        const BenchArguments bench = TakeBenchArguments(arguments);
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_soft_pressure_bench [--warp] [--queue direct|compute] "
                "[--pages x y z] [--out フォルダ] "
                "[--only 組,..] [--images 組,..] [--cost 組,..] [--skip-rooms] [--skip-cost]");
            return 2;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_soft_pressure_bench: {}", device.error());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), options->queueType);
        if (!queue)
            return 1;

        auto context = CreateContext(device->Get(), *queue);
        if (!context) {
            Log(Channel::Gpu, Level::Error, "gpu_soft_pressure_bench: {}", context.error());
            return 1;
        }

        std::error_code error;
        fs::create_directories(bench.out, error);
        const Paths paths{.imageFolder = bench.out};
        if (!bench.skipRooms) {
            if (auto rooms = RunRooms(*context, paths, bench); !rooms) {
                Log(Channel::Gpu, Level::Error, "gpu_soft_pressure_bench: {}", rooms.error());
                return 1;
            }
        }

        if (!bench.skipCost) {
            auto world = CreateWorld(*context, bench.pages, false);
            if (!world) {
                Log(Channel::Gpu, Level::Error, "gpu_soft_pressure_bench: {}", world.error());
                return 1;
            }

            Log(Channel::Gpu, Level::Info,
                "| 組 | 音速 | 格子 | ms/刻み(中央値) | ns/セル/刻み | ② / ③ / ④ の "
                "ns/セル |");
            Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|");
            std::vector<std::string> costNames = bench.cost;
            if (costNames.empty())
                costNames.emplace_back("c15-drag");

            for (const Variant& variant : VARIANTS) {
                if (!Listed(costNames, variant.name))
                    continue;
                if (auto measured = MeasureCost(*context, *world, variant); !measured) {
                    Log(Channel::Gpu, Level::Error, "gpu_soft_pressure_bench: {}", measured.error());
                    return 1;
                }
            }
        }

        if (failureCount != 0)
            Log(Channel::Gpu, Level::Error, "gpu_soft_pressure_bench: 確かめ {} 件が合わない", failureCount);

        return failureCount == 0 ? 0 : 1;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
