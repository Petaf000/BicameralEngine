// gpu_liquid_pages_test.cpp — 液体の陰解法の圧力(C3)をセルのページの上で回す試験と測り(T-1476・T-1454・D-728・ADR-0567)。
// shaders/sim/liquid_pressure.hlsl の入口を、一様な輪 1 つ・スリープなしのページ(8³・48 B)で回す。ページのプールの番号と
// ウェイクしている一覧の順はわざと位置の順と変えてある(部分和をページの番号の位置に置く決まりが一覧の順に依らないことを見る)。
//
// 確かめる(合わなければ終了コード 1。ctest の gpu_liquid_pages):
//   - ページの面の並び: 面 C の液体の P の暖めた始まり(f16)が登録の計算(SfPlaceOnPage)で C の 2 B 目(LQ_WARM_OFFSET)
//   - 定在波(0.5 m・深さ 2.25 m・λ 8 m)の周期 ÷ 理論 ±10 %・毎ティックの液体の総量がビット単位で同じ
//   - 面の速さを f16(面 E)で持つ時と f32 で持つ時で、周期と 1 周期で残る振れが ±1 % 以内
//   - 池(16 m・左 2 m / 右 1 m)が 30 秒で柱の差 2 % 以内に静まる・総量
//   - 深い水(縦 64 セル・λ 16 m)の射影の外 ≤ 0.02(T-1454 表 1 の物差し)
//   - 3 次元の波を 2 回流して量・面の速さ・P がビット単位で同じ・一覧の順を変えても同じ(D-709)
// 測り(--measure): 液体 約 39 万セル(22×2×22 ページ)の ms/ティック(中央値 30 ティック)。--int で解きの数の形 (b) も。
// 走らせ方: `job.py test -Filter gpu_liquid_pages` / `job.py run -Preset release -Exe gpu_liquid_pages_test -- --measure [--int]`
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <expected>
#include <format>
#include <numeric>
#include <string>
#include <vector>

#include "common/state_field.hlsli"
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

    // --- シェーダーの定数(liquid_pressure.hlsli と同じ)---
    constexpr uint32_t PAGE_BYTES = 24576;
    constexpr uint32_t PAGE_CELLS = 512;
    constexpr uint32_t PLANE_A = 0;
    constexpr uint32_t PLANE_B = 4096;
    constexpr uint32_t PLANE_C = 12288;
    constexpr uint32_t PLANE_E = 20480;
    constexpr uint32_t WARM_OFFSET = 2;
    constexpr uint32_t FULL = 60000;
    constexpr uint32_t LIQUID_ID = 3;
    constexpr uint32_t WALL_ID = 1;
    constexpr uint32_t COLUMN_GROUP = 64;
    constexpr uint32_t UAV_COUNT = 18;
    constexpr uint32_t ROOT_CONSTANTS = 12;
    constexpr uint32_t REDUCE_MODE_CONSTANT = 7;
    constexpr uint32_t FLAGS_CONSTANT = 11;
    constexpr uint32_t FLAG_VELOCITY_F32 = 1;
    constexpr uint32_t ITERATIONS = 8;
    constexpr uint32_t MAX_QUERIES = 1024;
    constexpr float WET_DEPTH_METERS = 0.001f;  // 濡れの線(T-1464 の仮。液体の表の値)

    constexpr double GRAVITY = 9.80665;
    constexpr double TICK_SECONDS = 1.0 / 60.0;
    constexpr double PI = 3.14159265358979323846;

    enum class Entry : uint8_t {
        Capture,
        Predict,
        Assemble,
        Residual,
        Direction,
        Update,
        Reduce,
        Velocity,
        Outflow,
        Apply,
        Settle,
        Count
    };

    constexpr const char* ENTRY_NAMES[] = {"capture", "predict",  "assemble", "residual", "direction", "update",
                                           "reduce",  "velocity", "outflow",  "apply",    "settle"};

    enum class Solve : uint8_t { Float32, Int64 };

    const char* SolveName(Solve solve) {
        return solve == Solve::Float32 ? "(c) 32bit" : "(b) 64bit 整数";
    }

    // --- ページの面の並び: 面 C の液体の P の暖めた始まりの置き場を登録から計算する(司令塔の一旦の決定 2026-12-03)---
    bool LayoutMatches() {
        using namespace bicameral::state_field;
        constexpr uint32_t truth = SF_FLAG_HASHED | SF_FLAG_PAGE_PLANE;
        const SfFieldDesc fields[] = {
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U8, SF_PHASE_NONE, SF_SCALE_SAME, truth, 8),  // A 物質 ID
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_VOLUME, truth | SF_FLAG_CONSERVED,
                            8),                                                                   // B 量
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1),  // C 温度
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth,
                            1),  // C 液体の P の暖めた始まり
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 2),  // C 余り
            SfMakeFieldDesc(SF_PLACE_FACE, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 3),  // D 気体の面の速さ
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1),  // D 圧のずれ
            SfMakeFieldDesc(SF_PLACE_FACE, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 3),  // E 液体の面の速さ
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1),  // E 印
        };
        constexpr uint32_t WARM_FIELD = 3;
        constexpr uint32_t E_FIELD = 7;

        SfPlaneCursor cursor = SfMakePlaneCursor();
        bool same = true;
        for (uint32_t index = 0; index < std::size(fields); ++index) {
            const SfPlaneSlot slot = SfPlaneSlotOf(cursor, fields[index]);
            same = same && SfDescValid(fields[index]);
            if (index == WARM_FIELD)
                same = same && slot.pageOffsetBytes == PLANE_C && slot.cellOffsetBytes == WARM_OFFSET;
            if (index == E_FIELD)
                same = same && slot.pageOffsetBytes == PLANE_E && slot.cellOffsetBytes == 0;

            cursor = SfPlaceOnPage(cursor, fields[index]);
        }

        return same && SfPlanePageBytes(cursor) == PAGE_BYTES;
    }

    // --- 場面(輪のページの数・柱ごとの水の高さから量)---
    struct Scene {
        uint32_t pagesX = 2;
        uint32_t pagesY = 1;
        uint32_t pagesZ = 1;
        double dx = 0.5;
        uint32_t frictionShift = 14;
        uint32_t listStride = 1;        // ウェイクしている一覧の並べ方(位置の順を何個飛びで回るか。互いに素な数)
        std::vector<uint32_t> amounts;  // 量(x + X (z + Z y))

        [[nodiscard]] uint32_t X() const { return pagesX * 8; }
        [[nodiscard]] uint32_t Y() const { return pagesY * 8; }
        [[nodiscard]] uint32_t Z() const { return pagesZ * 8; }
        [[nodiscard]] uint32_t PageCount() const { return pagesX * pagesY * pagesZ; }
        [[nodiscard]] uint64_t CellCount() const { return uint64_t{PageCount()} * PAGE_CELLS; }
        [[nodiscard]] uint32_t ColumnCount() const { return X() * Z(); }
        [[nodiscard]] uint64_t Index(uint32_t x, uint32_t y, uint32_t z) const {
            return x + uint64_t{X()} * (z + uint64_t{Z()} * y);
        }
        // ページの位置 → プールの番号(わざと逆順)
        [[nodiscard]] uint32_t SlotOf(uint32_t coord) const { return PageCount() - 1 - coord; }
        [[nodiscard]] uint64_t Address(uint32_t x, uint32_t y, uint32_t z, uint32_t plane, uint32_t stride) const {
            const uint32_t coord = (x / 8) + pagesX * ((z / 8) + pagesZ * (y / 8));
            const uint32_t local = ((z % 8) * 8 + (y % 8)) * 8 + (x % 8);
            return uint64_t{SlotOf(coord)} * PAGE_BYTES + plane + uint64_t{local} * stride;
        }
    };

    template <typename DepthOf>
    void FillScene(Scene& scene, DepthOf depthOf) {
        scene.amounts.assign(uint64_t{scene.X()} * scene.Y() * scene.Z(), 0);
        for (uint32_t z = 0; z < scene.Z(); ++z) {
            for (uint32_t x = 0; x < scene.X(); ++x) {
                const double height = depthOf((x + 0.5) * scene.dx, (z + 0.5) * scene.dx);
                for (uint32_t y = 0; y < scene.Y(); ++y) {
                    const double fill = std::clamp((height - y * scene.dx) / scene.dx, 0.0, 1.0);
                    scene.amounts[scene.Index(x, y, z)] = static_cast<uint32_t>(std::lround(fill * FULL));
                }
            }
        }
    }

    std::vector<std::byte> BuildPages(const Scene& scene) {
        std::vector<std::byte> pages(uint64_t{scene.PageCount()} * PAGE_BYTES, std::byte{0});
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    const uint32_t amount = scene.amounts[scene.Index(x, y, z)];
                    if (amount == 0)
                        continue;

                    std::memcpy(&pages[scene.Address(x, y, z, PLANE_A, 8)], &LIQUID_ID, 4);
                    std::memcpy(&pages[scene.Address(x, y, z, PLANE_B, 16)], &amount, 4);
                }
            }
        }

        return pages;
    }

    struct Context {
        ID3D12Device5* device = nullptr;
        gpu::ImmediateQueue* queue = nullptr;
        ComPtr<ID3D12RootSignature> rootSignature;
        gpu::RootSignatureLayout layout;
        std::vector<ComPtr<ID3D12PipelineState>> pipelines[2];
        ComPtr<ID3D12QueryHeap> queryHeap;
        ComPtr<ID3D12Resource> timestampReadback;
        double ticksPerMillisecond = 0;
        uint32_t flags = 0;
        bool recordResidual = false;
    };

    struct World {
        Scene scene;
        uint32_t readIndex = 0;
        ComPtr<ID3D12Resource> pages[2];
        ComPtr<ID3D12Resource> pageOf;
        ComPtr<ID3D12Resource> awakeList;
        ComPtr<ID3D12Resource> columnEta;
        ComPtr<ID3D12Resource> velocity;
        ComPtr<ID3D12Resource> coefficients;
        ComPtr<ID3D12Resource> pressure;
        ComPtr<ID3D12Resource> residual;
        ComPtr<ID3D12Resource> directions[2];
        ComPtr<ID3D12Resource> preconditioned;
        ComPtr<ID3D12Resource> product;
        ComPtr<ID3D12Resource> partials;
        ComPtr<ID3D12Resource> scalars;
        ComPtr<ID3D12Resource> outflowTotal;
        ComPtr<ID3D12Resource> amountNext;
        ComPtr<ID3D12Resource> stats;
    };

    std::expected<Context, std::string> CreateContext(ID3D12Device5* device, gpu::ImmediateQueue& queue) {
        Context context{.device = device, .queue = &queue};
        context.layout = {.uavCount = UAV_COUNT, .rootConstantCount = ROOT_CONSTANTS};
        context.rootSignature = gpu::CreateRootSignature(device, context.layout);
        if (!context.rootSignature)
            return std::unexpected("ルート署名を作れない");

        for (uint32_t variant = 0; variant < 2; ++variant) {
            for (const char* entry : ENTRY_NAMES) {
                const std::string name = std::string("sim/liquid_pages_") + (variant == 0 ? "" : "int_") + entry +
                                         ".cso";
                const auto bytecode = gpu::LoadShader(name);
                if (!bytecode)
                    return std::unexpected(bytecode.error());

                auto pipeline = gpu::CreateComputePipeline(device, context.rootSignature.Get(), *bytecode);
                if (!pipeline)
                    return std::unexpected("パイプラインを作れない: " + name);

                context.pipelines[variant].push_back(pipeline);
            }
        }

        context.timestampReadback = gpu::CreateBuffer(device, uint64_t{MAX_QUERIES} * 8, gpu::BufferKind::Readback);
        const D3D12_QUERY_HEAP_DESC heapDesc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = MAX_QUERIES};
        if (!context.timestampReadback || FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&context.queryHeap))))
            return std::unexpected("クエリのヒープを作れない");

        uint64_t frequency = 0;
        if (FAILED(queue.Native()->GetTimestampFrequency(&frequency)))
            return std::unexpected("タイムスタンプの周波数を得られない");

        context.ticksPerMillisecond = static_cast<double>(frequency) / 1000.0;
        return context;
    }

    std::vector<uint32_t> PageOfTable(const Scene& scene) {
        std::vector<uint32_t> table(scene.PageCount());
        for (uint32_t coord = 0; coord < scene.PageCount(); ++coord)
            table[coord] = scene.SlotOf(coord);

        return table;
    }

    std::vector<uint32_t> AwakeListOf(const Scene& scene) {
        std::vector<uint32_t> list(scene.PageCount());
        for (uint32_t index = 0; index < scene.PageCount(); ++index)
            list[index] = static_cast<uint32_t>((uint64_t{index} * scene.listStride) % scene.PageCount());

        return list;
    }

    bool Upload(Context& context, ID3D12Resource* target, std::span<const std::byte> bytes) {
        const ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(context.device, bytes);
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!upload || list == nullptr)
            return false;

        list->CopyBufferRegion(target, 0, upload.Get(), 0, bytes.size());
        return context.queue->ExecuteAndWait();
    }

    std::expected<World, std::string> CreateWorld(Context& context, Scene scene) {
        World world{.scene = std::move(scene)};
        const uint64_t cells = world.scene.CellCount();
        const auto make = [&](uint64_t bytes) {
            return gpu::CreateBuffer(context.device, std::max<uint64_t>(bytes, 256), gpu::BufferKind::UnorderedAccess);
        };

        world.pages[0] = make(uint64_t{world.scene.PageCount()} * PAGE_BYTES);
        world.pages[1] = make(uint64_t{world.scene.PageCount()} * PAGE_BYTES);
        world.pageOf = make(uint64_t{world.scene.PageCount()} * 4);
        world.awakeList = make(uint64_t{world.scene.PageCount()} * 4);
        world.columnEta = make(uint64_t{world.scene.ColumnCount()} * 4);
        world.velocity = make(cells * 12);
        world.coefficients = make(cells * 16);
        world.pressure = make(cells * 8);
        world.residual = make(cells * 8);
        world.directions[0] = make(cells * 8);
        world.directions[1] = make(cells * 8);
        world.preconditioned = make(cells * 8);
        world.product = make(cells * 8);
        world.partials = make(uint64_t{world.scene.PageCount()} * 8);
        world.scalars = make(256);
        world.outflowTotal = make(cells * 4);
        world.amountNext = make(cells * 4);
        world.stats = make(256);
        const ID3D12Resource* const buffers[] = {
            world.pages[0].Get(),   world.pages[1].Get(),      world.pageOf.Get(),        world.awakeList.Get(),
            world.columnEta.Get(),  world.velocity.Get(),      world.coefficients.Get(),  world.pressure.Get(),
            world.residual.Get(),   world.directions[0].Get(), world.directions[1].Get(), world.preconditioned.Get(),
            world.product.Get(),    world.partials.Get(),      world.scalars.Get(),       world.outflowTotal.Get(),
            world.amountNext.Get(), world.stats.Get()};
        if (rng::any_of(buffers, [](const ID3D12Resource* buffer) { return buffer == nullptr; }))
            return std::unexpected("世界のバッファを作れない");

        const std::vector<std::byte> pages = BuildPages(world.scene);
        const std::vector<uint32_t> pageOf = PageOfTable(world.scene);
        const std::vector<uint32_t> awake = AwakeListOf(world.scene);
        if (!Upload(context, world.pages[0].Get(), pages) || !Upload(context, world.pages[1].Get(), pages) ||
            !Upload(context, world.pageOf.Get(), std::as_bytes(std::span(pageOf))) ||
            !Upload(context, world.awakeList.Get(), std::as_bytes(std::span(awake))))
            return std::unexpected("初めの量を送れない");

        return world;
    }

    // --- 記録 ---
    struct Recorder {
        const Context* context = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        Solve solve = Solve::Float32;
        uint32_t queries = 0;
        bool timing = false;

        void Stamp() {
            if (timing && queries < MAX_QUERIES)
                list->EndQuery(context->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queries++);
        }

        void Dispatch(Entry entry, uint32_t groups) {
            const auto variant = static_cast<uint32_t>(solve);
            list->SetPipelineState(context->pipelines[variant][static_cast<uint32_t>(entry)].Get());
            list->Dispatch(groups, 1, 1);

            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

        void Constant(uint32_t value, uint32_t index) {
            list->SetComputeRoot32BitConstant(context->layout.RootConstantIndex(), value, index);
        }
    };

    void BindDirections(const Recorder& recorder, const World& world, uint32_t iteration) {
        recorder.list->SetComputeRootUnorderedAccessView(9, world.directions[iteration % 2]->GetGPUVirtualAddress());
        recorder.list->SetComputeRootUnorderedAccessView(10,
                                                         world.directions[(iteration + 1) % 2]->GetGPUVirtualAddress());
    }

    void Bind(const Recorder& recorder, const World& world) {
        ID3D12GraphicsCommandList* list = recorder.list;
        list->SetComputeRootSignature(recorder.context->rootSignature.Get());
        ID3D12Resource* const buffers[UAV_COUNT] = {world.pages[world.readIndex].Get(),
                                                    world.pages[1 - world.readIndex].Get(),
                                                    world.pageOf.Get(),
                                                    world.awakeList.Get(),
                                                    world.columnEta.Get(),
                                                    world.velocity.Get(),
                                                    world.coefficients.Get(),
                                                    world.pressure.Get(),
                                                    world.residual.Get(),
                                                    world.directions[0].Get(),
                                                    world.directions[1].Get(),
                                                    world.preconditioned.Get(),
                                                    world.product.Get(),
                                                    world.partials.Get(),
                                                    world.scalars.Get(),
                                                    world.outflowTotal.Get(),
                                                    world.amountNext.Get(),
                                                    world.stats.Get()};
        for (uint32_t slot = 0; slot < UAV_COUNT; ++slot)
            list->SetComputeRootUnorderedAccessView(slot, buffers[slot]->GetGPUVirtualAddress());

        const Scene& scene = world.scene;
        const float damp = static_cast<float>(1.0 - std::ldexp(1.0, -static_cast<int>(scene.frictionShift)));
        const uint32_t constants[ROOT_CONSTANTS] = {scene.pagesX,
                                                    scene.pagesY,
                                                    scene.pagesZ,
                                                    scene.PageCount(),
                                                    std::bit_cast<uint32_t>(static_cast<float>(scene.dx)),
                                                    std::bit_cast<uint32_t>(damp),
                                                    std::bit_cast<uint32_t>(WET_DEPTH_METERS),
                                                    0,
                                                    scene.PageCount(),
                                                    LIQUID_ID,
                                                    WALL_ID,
                                                    recorder.context->flags};
        list->SetComputeRoot32BitConstants(recorder.context->layout.RootConstantIndex(), ROOT_CONSTANTS, constants, 0);
    }

    uint32_t ColumnGroups(const World& world) {
        return (world.scene.ColumnCount() + COLUMN_GROUP - 1) / COLUMN_GROUP;
    }

    void Reduce(Recorder& recorder, uint32_t mode) {
        recorder.Constant(mode, REDUCE_MODE_CONSTANT);
        recorder.Dispatch(Entry::Reduce, 1);
    }

    // 段の区切り(時刻): 予測 + 組み立て + 残差 / 解き / 面の速さ / 移し + オーバーフロー
    constexpr uint32_t STAGES = 4;
    constexpr const char* STAGE_NAMES[STAGES] = {"組み立て", "解き", "速さ", "移し"};

    void RecordTick(Recorder& recorder, World& world) {
        const uint32_t groups = world.scene.PageCount();
        Bind(recorder, world);
        recorder.Stamp();

        recorder.Dispatch(Entry::Predict, groups);
        recorder.Dispatch(Entry::Assemble, groups);
        BindDirections(recorder, world, 0);
        recorder.Dispatch(Entry::Residual, groups);
        Reduce(recorder, 0);
        recorder.Stamp();

        for (uint32_t iteration = 0; iteration < ITERATIONS; ++iteration) {
            BindDirections(recorder, world, iteration);
            recorder.Dispatch(Entry::Direction, groups);
            Reduce(recorder, 1);
            recorder.Dispatch(Entry::Update, groups);
            if (iteration + 1 < ITERATIONS)
                Reduce(recorder, 2);
            else if (recorder.context->recordResidual)
                Reduce(recorder, 3);
        }

        recorder.Stamp();
        recorder.Dispatch(Entry::Velocity, groups);
        recorder.Stamp();

        recorder.Dispatch(Entry::Outflow, groups);
        recorder.Dispatch(Entry::Apply, groups);
        recorder.Dispatch(Entry::Settle, ColumnGroups(world));
        recorder.Stamp();
        world.readIndex = 1 - world.readIndex;
    }

    bool InitWorld(Context& context, World& world, Solve solve) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        Recorder recorder{.context = &context, .list = list, .solve = solve};
        Bind(recorder, world);
        recorder.Dispatch(Entry::Capture, world.scene.PageCount());
        recorder.Dispatch(Entry::Settle, ColumnGroups(world));
        world.readIndex = 1 - world.readIndex;
        return context.queue->ExecuteAndWait();
    }

    std::expected<std::vector<uint64_t>, std::string> RunTicks(Context& context, World& world, Solve solve,
                                                               uint32_t ticks, bool timing) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return std::unexpected("コマンドリストを始められない");

        Recorder recorder{.context = &context, .list = list, .solve = solve, .timing = timing};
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

    // --- 読み戻し ---
    struct Snapshot {
        std::vector<uint32_t> amounts;   // 世界のセルの順(Scene::Index)
        std::vector<std::byte> pages;    // 読みのページ(全部)
        std::vector<uint64_t> pressure;  // スクラッチ(everything の時)
        uint32_t lost = 0;
        uint32_t noSlot = 0;
        float dotStart = 0;
        float dotEnd = 0;
    };

    template <typename T>
    T LoadAt(const std::vector<std::byte>& bytes, uint64_t offset) {
        T value{};
        std::memcpy(&value, &bytes[offset], sizeof(T));
        return value;
    }

    uint32_t LiquidAt(const Scene& scene, const std::vector<std::byte>& pages, uint32_t x, uint32_t y, uint32_t z) {
        const uint64_t ids = LoadAt<uint64_t>(pages, scene.Address(x, y, z, PLANE_A, 8));
        for (uint32_t slot = 0; slot < 8; ++slot) {
            if (((ids >> (slot * 8)) & 0xFF) == LIQUID_ID)
                return LoadAt<uint16_t>(pages, scene.Address(x, y, z, PLANE_B, 16) + slot * 2);
        }

        return 0;
    }

    std::expected<Snapshot, std::string> ReadWorld(const Context& context, const World& world, bool everything) {
        const Scene& scene = world.scene;
        const uint64_t pageBytes = uint64_t{scene.PageCount()} * PAGE_BYTES;
        const ComPtr<ID3D12Resource> pagesBack = gpu::CreateBuffer(context.device, pageBytes,
                                                                   gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> statsBack = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> scalarsBack = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> pressureBack = everything
                                                        ? gpu::CreateBuffer(context.device, scene.CellCount() * 8,
                                                                            gpu::BufferKind::Readback)
                                                        : ComPtr<ID3D12Resource>{};
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!pagesBack || !statsBack || !scalarsBack || list == nullptr || (everything && !pressureBack))
            return std::unexpected("読み戻しを作れない");

        list->CopyBufferRegion(pagesBack.Get(), 0, world.pages[world.readIndex].Get(), 0, pageBytes);
        list->CopyBufferRegion(statsBack.Get(), 0, world.stats.Get(), 0, 256);
        list->CopyBufferRegion(scalarsBack.Get(), 0, world.scalars.Get(), 0, 256);
        if (everything)
            list->CopyBufferRegion(pressureBack.Get(), 0, world.pressure.Get(), 0, scene.CellCount() * 8);
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("読み戻しに失敗");

        Snapshot snapshot;
        snapshot.pages.resize(pageBytes);
        uint32_t stats[64] = {};
        uint32_t scalars[64] = {};
        bool read = gpu::ReadBuffer(pagesBack.Get(), snapshot.pages) &&
                    gpu::ReadBuffer(statsBack.Get(), std::as_writable_bytes(std::span(stats))) &&
                    gpu::ReadBuffer(scalarsBack.Get(), std::as_writable_bytes(std::span(scalars)));
        if (everything) {
            snapshot.pressure.resize(scene.CellCount());
            read = read && gpu::ReadBuffer(pressureBack.Get(), std::as_writable_bytes(std::span(snapshot.pressure)));
        }

        if (!read)
            return std::unexpected("読み戻せない");

        snapshot.amounts.assign(uint64_t{scene.X()} * scene.Y() * scene.Z(), 0);
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x)
                    snapshot.amounts[scene.Index(x, y, z)] = LiquidAt(scene, snapshot.pages, x, y, z);
            }
        }

        snapshot.lost = stats[0];
        snapshot.noSlot = stats[1];
        snapshot.dotStart = std::bit_cast<float>(scalars[4]);
        snapshot.dotEnd = std::bit_cast<float>(scalars[5]);
        return snapshot;
    }

    uint64_t TotalAmount(const Snapshot& snapshot) {
        return std::accumulate(snapshot.amounts.begin(), snapshot.amounts.end(), uint64_t{snapshot.lost});
    }

    // 柱(z = 0 の行)の水面の高さ(m)
    std::vector<double> RowEta(const Scene& scene, const Snapshot& snapshot) {
        std::vector<double> eta(scene.X(), 0.0);
        for (uint32_t x = 0; x < scene.X(); ++x) {
            uint64_t sum = 0;
            for (uint32_t y = 0; y < scene.Y(); ++y)
                sum += snapshot.amounts[scene.Index(x, y, 0)];

            eta[x] = static_cast<double>(sum) * scene.dx / FULL;
        }

        return eta;
    }

    // --- 確かめ ---
    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        Log(Channel::Gpu, condition ? Level::Info : Level::Error, "{} {}", condition ? "OK  " : "FAILED", text);
        if (!condition)
            ++failureCount;
    }

    double TheoryPeriod(double wavelength, double depth) {
        const double k = 2.0 * PI / wavelength;
        return 2.0 * PI / std::sqrt(GRAVITY * k * std::tanh(k * depth));
    }

    // 縦の断面の定在波(z は一様)。周期 ÷ 理論・1 周期で残る・射影の外(最後の 1 周期・T-1454 表 1 の物差し)・総量
    struct WaveResult {
        double ratio = 0;
        double decay = 0;
        double others = 0;
        bool conserved = true;
        uint32_t noSlot = 0;
    };

    std::expected<WaveResult, std::string> RunWave(Context& context, Solve solve, uint32_t pagesX, uint32_t pagesY,
                                                   double wavelength, double depth, double amplitude) {
        Scene scene{.pagesX = pagesX, .pagesY = pagesY, .pagesZ = 1, .dx = 0.5, .frictionShift = 14, .listStride = 1};
        const double k = 2.0 * PI / wavelength;
        FillScene(scene, [&](double x, double) { return depth + amplitude * std::cos(k * x); });

        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");

        const double period = TheoryPeriod(wavelength, depth);
        const auto ticks = static_cast<uint32_t>(8.0 * period / TICK_SECONDS);
        const auto lastPeriod = static_cast<uint32_t>(period / TICK_SECONDS);
        std::vector<double> basis(scene.X());
        double basisNorm = 0;
        for (uint32_t x = 0; x < scene.X(); ++x) {
            basis[x] = std::cos(k * (x + 0.5) * scene.dx);
            basisNorm += basis[x] * basis[x];
        }

        WaveResult result;
        std::vector<double> modal;
        double othersSum = 0;
        uint32_t othersCount = 0;
        uint64_t startTotal = 0;
        for (uint32_t tick = 0; tick <= ticks; ++tick) {
            if (tick > 0) {
                if (auto run = RunTicks(context, *world, solve, 1, false); !run)
                    return std::unexpected(run.error());
            }

            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            const uint64_t total = TotalAmount(*snapshot);
            startTotal = tick == 0 ? total : startTotal;
            result.conserved = result.conserved && total == startTotal;
            result.noSlot = snapshot->noSlot;

            std::vector<double> eta = RowEta(scene, *snapshot);
            double projection = 0;
            for (uint32_t x = 0; x < scene.X(); ++x) {
                eta[x] -= depth;
                projection += eta[x] * basis[x];
            }

            const double modeAmplitude = projection / basisNorm;
            modal.push_back(modeAmplitude);
            if (tick > 0 && tick + lastPeriod >= ticks) {
                double squares = 0;
                for (uint32_t x = 0; x < scene.X(); ++x)
                    squares += std::pow(eta[x] - modeAmplitude * basis[x], 2);

                othersSum += squares / scene.X();
                ++othersCount;
            }
        }

        std::vector<double> upCrossings;
        for (size_t index = 1; index < modal.size(); ++index) {
            if (modal[index - 1] < 0 && modal[index] >= 0)
                upCrossings.push_back(static_cast<double>(index - 1) +
                                      modal[index - 1] / (modal[index - 1] - modal[index]));
        }

        std::vector<double> peaks;
        for (size_t index = 1; index < upCrossings.size(); ++index) {
            double peak = 0;
            for (auto tick = static_cast<size_t>(upCrossings[index - 1]);
                 tick <= static_cast<size_t>(upCrossings[index]) && tick < modal.size(); ++tick)
                peak = std::max(peak, std::abs(modal[tick]));

            peaks.push_back(peak);
        }

        if (upCrossings.size() >= 2)
            result.ratio = (upCrossings.back() - upCrossings.front()) / static_cast<double>(upCrossings.size() - 1) *
                           TICK_SECONDS / period;
        if (peaks.size() >= 2)
            result.decay = std::pow(peaks.back() / peaks.front(), 1.0 / static_cast<double>(peaks.size() - 1));

        result.others = othersCount == 0 ? 0.0 : std::sqrt(othersSum / othersCount) / amplitude;
        return result;
    }

    std::expected<void, std::string> CheckWaves(Context& context, Solve solve) {
        const std::string name = SolveName(solve);
        context.flags = 0;
        auto wave = RunWave(context, solve, 2, 1, 8.0, 2.25, 0.05);
        if (!wave)
            return std::unexpected(wave.error());

        Expect(wave->conserved, std::format("{}: 定在波の液体の総量が毎ティックビット単位で同じ", name));
        Expect(wave->noSlot == 0, std::format("{}: 枠が足りず入れられない液体が無い", name));
        Expect(std::abs(wave->ratio - 1.0) < 0.1,
               std::format("{}: 定在波(0.5 m・深さ 2.25 m・λ 8 m)の周期 ÷ 理論 {:.4f}(±10 %)・1 周期で残る {:.4f}",
                           name, wave->ratio, wave->decay));

        context.flags = FLAG_VELOCITY_F32;
        auto wide = RunWave(context, solve, 2, 1, 8.0, 2.25, 0.05);
        context.flags = 0;
        if (!wide)
            return std::unexpected(wide.error());

        Expect(std::abs(wave->ratio / wide->ratio - 1.0) <= 0.01 && std::abs(wave->decay / wide->decay - 1.0) <= 0.01,
               std::format("{}: 面の速さ f16 と f32 で周期 {:.4f} / {:.4f}・1 周期で残る {:.4f} / {:.4f}(±1 %)", name,
                           wave->ratio, wide->ratio, wave->decay, wide->decay));

        auto deep = RunWave(context, solve, 4, 9, 16.0, (64 - 0.5) * 0.5, 0.05);
        if (!deep)
            return std::unexpected(deep.error());

        Expect(deep->conserved, std::format("{}: 深い水の液体の総量が毎ティックビット単位で同じ", name));
        Expect(deep->others <= 0.02,
               std::format("{}: 深い水(縦 64 セル・λ 16 m)の射影の外 {:.4f}(≤ 0.02)・周期 ÷ 理論 {:.4f}", name,
                           deep->others, deep->ratio));
        return {};
    }

    // 池が静まる(16 m・左 2 m / 右 1 m・摩擦の段 7・30 秒)
    std::expected<void, std::string> CheckPond(Context& context, Solve solve) {
        Scene scene{.pagesX = 4, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 3};
        FillScene(scene, [](double x, double) { return x < 8.0 ? 2.0 : 1.0; });

        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");

        auto first = ReadWorld(context, *world, false);
        if (!first)
            return std::unexpected(first.error());

        const uint64_t startTotal = TotalAmount(*first);
        bool conserved = true;
        std::vector<double> eta;
        for (uint32_t second = 0; second < 30; ++second) {
            if (auto run = RunTicks(context, *world, solve, 60, false); !run)
                return std::unexpected(run.error());

            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            conserved = conserved && TotalAmount(*snapshot) == startTotal;
            eta = RowEta(scene, *snapshot);
        }

        const auto [low, high] = rng::minmax_element(eta);
        const double mean = std::accumulate(eta.begin(), eta.end(), 0.0) / static_cast<double>(eta.size());
        const double spread = (*high - *low) / mean * 100.0;
        Expect(conserved, std::format("{}: 池の液体の総量が 30 秒の毎秒ビット単位で同じ", SolveName(solve)));
        Expect(spread < 2.0,
               std::format("{}: 池が静まる(30 秒後の柱の水の差 {:.3f} %・線 2 %)", SolveName(solve), spread));
        return {};
    }

    // 3 次元の波(縦 16 層)。columns × columns の柱
    Scene CostScene(uint32_t pagesSide, uint32_t listStride) {
        Scene scene{.pagesX = pagesSide,
                    .pagesY = 2,
                    .pagesZ = pagesSide,
                    .dx = 0.5,
                    .frictionShift = 14,
                    .listStride = listStride};
        const double k = 2.0 * PI / 8.0;
        FillScene(scene, [&](double x, double z) { return 6.25 + 0.2 * std::cos(k * x) * std::cos(k * z); });
        return scene;
    }

    // 2 回流してビット単位で同じ・一覧の順を変えても同じ(D-709・部分和はページの番号の位置)
    std::expected<void, std::string> CheckRepeat(Context& context, Solve solve) {
        Snapshot runs[3];
        const uint32_t strides[3] = {1, 1, 7};
        for (uint32_t run = 0; run < 3; ++run) {
            auto world = CreateWorld(context, CostScene(4, strides[run]));
            if (!world)
                return std::unexpected(world.error());
            if (!InitWorld(context, *world, solve))
                return std::unexpected("初めの段に失敗");

            auto start = ReadWorld(context, *world, false);
            if (auto ticks = RunTicks(context, *world, solve, 120, false); !ticks)
                return std::unexpected(ticks.error());

            auto end = ReadWorld(context, *world, true);
            if (!start || !end)
                return std::unexpected("読み戻せない");

            if (run == 0)
                Expect(TotalAmount(*start) == TotalAmount(*end),
                       std::format("{}: 3 次元の波(32×16×32)120 ティックの液体の総量がビット単位で同じ",
                                   SolveName(solve)));
            runs[run] = std::move(*end);
        }

        Expect(runs[0].pages == runs[1].pages && runs[0].pressure == runs[1].pressure,
               std::format("{}: 2 回流してページ(量・面の速さ・P の暖めた始まり)と P がビット単位で同じ",
                           SolveName(solve)));
        Expect(runs[0].pages == runs[2].pages && runs[0].pressure == runs[2].pressure,
               std::format("{}: ウェイクしている一覧の順を変えてもビット単位で同じ", SolveName(solve)));
        return {};
    }

    // --- 測り(--measure)---
    std::expected<void, std::string> Measure(Context& context, uint32_t pagesSide, Solve solve) {
        auto world = CreateWorld(context, CostScene(pagesSide, 1));
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");
        if (auto warm = RunTicks(context, *world, solve, 10, false); !warm)
            return std::unexpected(warm.error());

        constexpr uint32_t TICKS = 30;
        auto stamps = RunTicks(context, *world, solve, TICKS, true);
        if (!stamps)
            return std::unexpected(stamps.error());

        auto snapshot = ReadWorld(context, *world, false);
        if (!snapshot)
            return std::unexpected(snapshot.error());

        uint64_t liquid = 0;
        for (const uint32_t amount : snapshot->amounts)
            liquid += amount != 0 ? 1 : 0;

        std::vector<double> totals;
        std::vector<double> stages[STAGES];
        const uint32_t perTick = STAGES + 1;
        for (uint32_t tick = 0; tick < TICKS && (tick + 1) * perTick <= stamps->size(); ++tick) {
            const uint64_t* at = stamps->data() + tick * perTick;
            totals.push_back(static_cast<double>(at[STAGES] - at[0]) / context.ticksPerMillisecond);
            for (uint32_t stage = 0; stage < STAGES; ++stage)
                stages[stage].push_back(static_cast<double>(at[stage + 1] - at[stage]) / context.ticksPerMillisecond);
        }

        const auto median = [](std::vector<double> values) {
            rng::sort(values);
            return values.empty() ? 0.0 : values[values.size() / 2];
        };
        std::string split;
        for (uint32_t stage = 0; stage < STAGES; ++stage)
            split += std::format("{} {:.3f} ", STAGE_NAMES[stage], median(stages[stage]));

        const double total = median(totals);
        Log(Channel::Gpu, Level::Info, "| {} | {}×{}×{} ページ | {} | {} | {:.3f} | {:.2f} | {}|", SolveName(solve),
            pagesSide, 2, pagesSide, world->scene.CellCount(), liquid, total,
            total * 1e6 / static_cast<double>(std::max<uint64_t>(liquid, 1)), split);
        return {};
    }

    struct Arguments {
        bool measure = false;
        bool withInt = false;
    };

    Arguments TakeArguments(std::vector<char*>& arguments) {
        Arguments taken;
        std::erase_if(arguments, [&](const char* argument) {
            const std::string_view name = argument;
            if (name == "--measure")
                taken.measure = true;
            else if (name == "--int")
                taken.withInt = true;
            else
                return false;

            return true;
        });
        return taken;
    }

    std::expected<void, std::string> RunAll(Context& context, const Arguments& arguments) {
        Expect(LayoutMatches(), "面 C の液体の P の暖めた始まり(f16)= 登録の計算で C の 2 B 目・ページ 24 KB");
        std::vector<Solve> solves = {Solve::Float32};
        if (arguments.withInt)
            solves.push_back(Solve::Int64);

        for (const Solve solve : solves) {
            if (auto waves = CheckWaves(context, solve); !waves)
                return waves;
            if (auto pond = CheckPond(context, solve); !pond)
                return pond;
            if (auto repeat = CheckRepeat(context, solve); !repeat)
                return repeat;
        }

        if (!arguments.measure)
            return {};

        Log(Channel::Gpu, Level::Info,
            "| 解き | 輪 | セル | 液体のセル | ms/ティック(中央値) | ns/液体のセル | 段ごとの ms |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|");
        for (const Solve solve : solves) {
            for (const uint32_t side : {11u, 22u}) {
                if (auto measured = Measure(context, side, solve); !measured)
                    return measured;
            }
        }

        return {};
    }

    int Run(std::vector<char*> arguments) {
        const Arguments taken = TakeArguments(arguments);
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_liquid_pages_test [--warp] [--queue direct|compute] [--no-gbv] [--measure] [--int]");
            return 2;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pages_test: {}", device.error());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), options->queueType);
        if (!queue)
            return 1;

        auto context = CreateContext(device->Get(), *queue);
        if (!context) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pages_test: {}", context.error());
            return 1;
        }

        if (auto all = RunAll(*context, taken); !all) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pages_test: {}", all.error());
            return 1;
        }

        if (failureCount != 0)
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pages_test: 確かめ {} 件が合わない", failureCount);

        return failureCount == 0 ? 0 : 1;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
