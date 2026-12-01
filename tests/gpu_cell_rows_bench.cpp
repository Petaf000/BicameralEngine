// gpu_cell_rows_bench.cpp — 反応の新しい行(shaders/bench/cell_rows.hlsli)を GPU で回して、反応の段の ns/セル/刻み を測る捨てる試作
// (T-1449 = C-4。design-cells §7 の C-4 の合格「反応しないセル ≤ 0.5 ns・燃えるセル ≤ 40 ns」と、§2.3 の 3「④ に入れる / 分ける」の比べ)。
// shaders/bench/cell_rows.hlsl の段を木なしの一様な格子(全部の頁が起きている)で回し、タイムスタンプで段ごとの時間を取る。
// 結果は Markdown の表の行としてログに出す(docs/perf.md に貼る)。
//
// 先に小さい格子(4 × 4 × 4 頁)で確かめる(合わなければ終了コード 1):
//   反応だけの段(CrReact・readOwnC = 1)を 60 刻み回した GPU の頁・箱・帳簿・数えが、同じ関数を CPU で回した結果とビット単位で同じ
//   (整数だけの関数なので、決まった順の同じ式なら機械によらず同じになる = 共通コードへ移せる形の確かめ)
// 行の表は tests/cell_rows_table.h でベイクする(網羅の検査も通す)。物質と値は測るための仮(ゲームの中身ではない。D-006)。
// ctest には登録しない。走らせ方: `job.py run -Preset release -Exe gpu_cell_rows_bench [-- --pages 32 32 16]`。
#include <array>
#include <bit>
#include <tuple>
#include <utility>

#include "cell_rows_table.h"
#include "core/aliases.h"
#include "core/log.h"
#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"

using namespace bicameral;
using namespace bicameral::cell_rows_test;

namespace {

    // --- シェーダーの定数(cell_rows.hlsl と同じ)---
    constexpr uint32_t PAGE_BYTES = 24576;
    constexpr uint32_t PLANE_A = 0;
    constexpr uint32_t PLANE_B = 4096;
    constexpr uint32_t PLANE_C = 12288;
    constexpr uint32_t PLANE_D = 16384;
    constexpr uint32_t PLANE_E = 20480;
    constexpr uint32_t CELLS_PER_PAGE = 512;
    constexpr uint32_t ROOT_CONSTANTS = 8;
    constexpr uint32_t MAX_QUERIES = 512;
    constexpr uint32_t SEED = 0x1234567u;

    constexpr uint32_t KELVIN = 16;
    constexpr uint32_t MELT = 4370;
    constexpr uint32_t BOIL = 5970;

    // --- 行の表(測るための仮の値)---
    SpeciesDefinition Species(std::string name, Phase phase, uint32_t conductivity, bool pushed = false) {
        LookDefinition look{.colorRgb = 0x808080, .transparencyPermille = phase == Phase::Gas ? 500u : 0u};
        return {
            .name = std::move(name), .phase = phase, .pushed = pushed, .look = look, .conductivityQ16 = conductivity};
    }

    TermDefinition Term(std::string species, uint32_t coefficient = CR_COEF_ONE, bool ledger = false) {
        return {.species = std::move(species), .coefficient = coefficient, .ledger = ledger};
    }

    TableDefinition BenchTable() {
        TableDefinition table;
        table.species = {Species("ash", Phase::Granular, 2000),  Species("fuel_gas", Phase::Gas, 1000),
                         Species("ice", Phase::Solid, 6000),     Species("mist", Phase::Gas, 1000),
                         Species("murk", Phase::Liquid, 3000),   Species("o2_deficit", Phase::Gas, 1000),
                         Species("poison", Phase::Gas, 1000),    Species("push_x", Phase::Gas, 1000, true),
                         Species("rock", Phase::Solid, 9000),    Species("smoke", Phase::Gas, 1000),
                         Species("soil", Phase::Granular, 4000), Species("steam", Phase::Gas, 1000),
                         Species("water", Phase::Liquid, 3000),  Species("wood", Phase::Solid, 1500)};

        auto& rows = table.rows;
        rows.push_back({.name = "melt",
                        .inputs = {Term("ice")},
                        .outputs = {Term("water")},
                        .lowTemperature = MELT,
                        .fullTemperature = MELT + 5 * KELVIN,
                        .rateA = 2048,
                        .heat = -400});
        rows.push_back({.name = "freeze",
                        .inputs = {Term("water")},
                        .outputs = {Term("ice")},
                        .highTemperature = MELT - KELVIN,
                        .rateA = 2048,
                        .heat = 400});
        rows.push_back({.name = "boil",
                        .inputs = {Term("water")},
                        .outputs = {Term("steam", 512)},
                        .lowTemperature = BOIL,
                        .rateA = 1024,
                        .heat = -800});
        rows.push_back({.name = "steam_fade",
                        .inputs = {Term("steam")},
                        .outputs = {Term("steam", CR_COEF_ONE, true)},
                        .highTemperature = BOIL - 10 * KELVIN,
                        .rateA = 512});
        rows.push_back({.name = "fog",
                        .inputs = {Term("water")},
                        .outputs = {Term("mist")},
                        .lowTemperature = MELT,
                        .highTemperature = MELT + 30 * KELVIN,
                        .neighborFace = 1,
                        .neighborWhat = CR_NEIGHBOR_WARMER_AT_MOST,
                        .neighborValue = -5 * static_cast<int32_t>(KELVIN),
                        .rateB = 600});
        rows.push_back({.name = "mist_clear",
                        .inputs = {Term("mist")},
                        .outputs = {Term("mist", CR_COEF_ONE, true)},
                        .lowTemperature = MELT + 31 * KELVIN,
                        .rateA = 1024});
        rows.push_back({.name = "erode",
                        .inputs = {Term("soil"), Term("water")},
                        .outputs = {Term("murk", 512)},
                        .speedFlags = CR_ROW_SPEED_AT_LEAST,
                        .speedBits = 0x3C00,
                        .rateB = 1200});
        rows.push_back({.name = "settle",
                        .inputs = {Term("murk")},
                        .outputs = {Term("soil", 128), Term("water", 128)},
                        .speedFlags = CR_ROW_SPEED_AT_MOST,
                        .speedBits = 0x3800,
                        .rateA = 1024});
        rows.push_back({.name = "burn",
                        .inputs = {Term("wood")},
                        .outputs = {Term("ash", 64), Term("smoke"), Term("o2_deficit")},
                        .lowTemperature = 600 * KELVIN,
                        .partner = "o2_deficit",
                        .partnerMax = 54000,
                        .rateB = 1200,
                        .heat = 600});
        rows.push_back({.name = "pyrolysis",
                        .inputs = {Term("wood")},
                        .outputs = {Term("ash", 64), Term("fuel_gas")},
                        .lowTemperature = 500 * KELVIN,
                        .fullTemperature = 800 * KELVIN,
                        .rateA = 40});
        rows.push_back({.name = "fuel_burn",
                        .inputs = {Term("fuel_gas")},
                        .outputs = {Term("smoke"), Term("o2_deficit")},
                        .lowTemperature = 700 * KELVIN,
                        .partner = "o2_deficit",
                        .partnerMax = 54000,
                        .rateA = 2048,
                        .heat = 900});
        rows.push_back({.name = "smoke_fade",
                        .inputs = {Term("smoke")},
                        .outputs = {Term("smoke", CR_COEF_ONE, true)},
                        .rateA = 100});
        rows.push_back({.name = "poison_fade",
                        .inputs = {Term("poison")},
                        .outputs = {Term("poison", CR_COEF_ONE, true)},
                        .rateA = 60});
        rows.push_back({.name = "o2_recover",
                        .inputs = {Term("o2_deficit")},
                        .outputs = {Term("o2_deficit", CR_COEF_ONE, true)},
                        .rateA = 200});
        rows.push_back(
            {.name = "push_rock", .inputs = {Term("push_x"), Term("rock")}, .outputs = {Term("soil")}, .rateB = 60});
        rows.push_back(
            {.name = "push_soil", .inputs = {Term("push_x"), Term("soil")}, .outputs = {Term("murk")}, .rateB = 60});
        rows.push_back({.name = "push_water",
                        .inputs = {Term("push_x"), Term("water")},
                        .outputs = {Term("steam")},
                        .rateB = 60,
                        .heat = 100});
        rows.push_back({.name = "push_smoke",
                        .inputs = {Term("push_x"), Term("smoke")},
                        .outputs = {Term("fuel_gas")},
                        .rateB = 60});
        return table;
    }

    // 場面の物質(cell_rows.hlsl の SceneCell の sceneIds の順): 土・水・木・灰・煙・湯気・燃える気体・毒・酸素の不足・霧・氷
    std::vector<uint32_t> SceneSpecies(const BakedTable& table) {
        std::vector<uint32_t> ids;
        for (const char* name :
             {"soil", "water", "wood", "ash", "smoke", "steam", "fuel_gas", "poison", "o2_deficit", "mist", "ice"})
            ids.push_back(table.Id(name));
        return ids;
    }

    // --- 段 ---
    enum class Mode : uint8_t { Heat, FusedCopy, Fused, Separate, ReactOnly };

    const char* ModeName(Mode mode) {
        switch (mode) {
            case Mode::Heat: return "伝導だけ(基準)";
            case Mode::FusedCopy: return "伝導 + 読み書きだけ(行を当てない)";
            case Mode::Fused: return "伝導 + 反応を 1 段(④ の終わりに)";
            case Mode::Separate: return "伝導 → 反応の段を分ける";
            case Mode::ReactOnly: return "反応だけ";
        }

        return "";
    }

    uint32_t StageCount(Mode mode) {
        return mode == Mode::Separate ? 2u : 1u;
    }

    struct Context {
        ID3D12Device5* device = nullptr;
        gpu::ImmediateQueue* queue = nullptr;
        ComPtr<ID3D12RootSignature> rootSignature;
        gpu::RootSignatureLayout layout;
        ComPtr<ID3D12PipelineState> init;
        ComPtr<ID3D12PipelineState> heat;
        ComPtr<ID3D12PipelineState> heatCopy;
        ComPtr<ID3D12PipelineState> heatReact;
        ComPtr<ID3D12PipelineState> react;
        gpu::ResidentBuffer tables[3];  // 物質・行・場面の物質
        bool uploaded = false;
        ComPtr<ID3D12QueryHeap> queryHeap;
        ComPtr<ID3D12Resource> timestampReadback;
        double ticksPerMillisecond = 0;
    };

    struct World {
        uint32_t pagesX = 0;
        uint32_t pagesY = 0;
        uint32_t pagesZ = 0;
        uint32_t scene = 0;
        uint32_t readIndex = 0;
        uint32_t tick = 0;
        ComPtr<ID3D12Resource> pages[2];
        ComPtr<ID3D12Resource> boxes;
        ComPtr<ID3D12Resource> ledger;
        ComPtr<ID3D12Resource> stats;

        [[nodiscard]] uint64_t PageCount() const { return uint64_t{pagesX} * pagesY * pagesZ; }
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

    std::expected<Context, std::string> CreateContext(ID3D12Device5* device, gpu::ImmediateQueue& queue,
                                                      const BakedTable& table) {
        Context context{.device = device, .queue = &queue};
        context.layout = {.uavCount = 5, .rootConstantCount = ROOT_CONSTANTS, .srvCount = 3};
        context.rootSignature = gpu::CreateRootSignature(device, context.layout);
        if (!context.rootSignature)
            return std::unexpected("ルート署名を作れない");

        const std::pair<ComPtr<ID3D12PipelineState>*, const char*> pipelines[] = {
            {&context.init, "cell_rows_init"},          {&context.heat, "cell_rows_heat"},
            {&context.heatCopy, "cell_rows_heat_copy"}, {&context.heatReact, "cell_rows_heat_react"},
            {&context.react, "cell_rows_react"},
        };
        for (const auto& [target, name] : pipelines) {
            auto pipeline = LoadPipeline(context, name);
            if (!pipeline)
                return std::unexpected(pipeline.error());

            *target = *pipeline;
        }

        const std::vector<uint32_t> sceneIds = SceneSpecies(table);
        context.tables[0] = gpu::CreateResidentBuffer(device, std::as_bytes(std::span(table.species)));
        context.tables[1] = gpu::CreateResidentBuffer(device, std::as_bytes(std::span(table.rows)));
        context.tables[2] = gpu::CreateResidentBuffer(device, std::as_bytes(std::span(sceneIds)));
        context.timestampReadback = gpu::CreateBuffer(device, uint64_t{MAX_QUERIES} * 8, gpu::BufferKind::Readback);
        const D3D12_QUERY_HEAP_DESC heapDesc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = MAX_QUERIES};
        if (!context.tables[0].Valid() || !context.tables[1].Valid() || !context.tables[2].Valid() ||
            !context.timestampReadback || FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&context.queryHeap))))
            return std::unexpected("表・クエリのヒープを作れない");

        uint64_t frequency = 0;
        if (FAILED(queue.Native()->GetTimestampFrequency(&frequency)))
            return std::unexpected("タイムスタンプの周波数を得られない");

        context.ticksPerMillisecond = static_cast<double>(frequency) / 1000.0;
        return context;
    }

    std::expected<World, std::string> CreateWorld(const Context& context, uint32_t pagesX, uint32_t pagesY,
                                                  uint32_t pagesZ) {
        World world{.pagesX = pagesX, .pagesY = pagesY, .pagesZ = pagesZ};
        for (auto& pages : world.pages)
            pages = gpu::CreateBuffer(context.device, world.PageCount() * PAGE_BYTES, gpu::BufferKind::UnorderedAccess);

        world.boxes = gpu::CreateBuffer(context.device, world.CellCount() * 4, gpu::BufferKind::UnorderedAccess);
        world.ledger = gpu::CreateBuffer(context.device, 256 * 4, gpu::BufferKind::UnorderedAccess);
        world.stats = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::UnorderedAccess);
        if (!world.pages[0] || !world.pages[1] || !world.boxes || !world.ledger || !world.stats)
            return std::unexpected("世界のバッファを作れない");

        return world;
    }

    void Bind(const Context& context, ID3D12GraphicsCommandList* list, const World& world, bool readOwnC) {
        const uint32_t read = world.readIndex;
        list->SetComputeRootSignature(context.rootSignature.Get());
        list->SetComputeRootUnorderedAccessView(0, world.pages[read]->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(1, world.pages[1 - read]->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, world.boxes->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(3, world.ledger->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(4, world.stats->GetGPUVirtualAddress());

        const uint32_t constants[ROOT_CONSTANTS] = {world.pagesX, world.pagesY, world.pagesZ,       world.scene,
                                                    world.tick,   SEED,         readOwnC ? 1u : 0u, 0};
        list->SetComputeRoot32BitConstants(context.layout.RootConstantIndex(), ROOT_CONSTANTS, constants, 0);
        for (uint32_t index = 0; index < 3; ++index)
            list->SetComputeRootShaderResourceView(context.layout.SrvIndex(index),
                                                   context.tables[index].buffer->GetGPUVirtualAddress());
    }

    void Stage(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline, const World& world) {
        list->SetPipelineState(pipeline);
        list->Dispatch(world.pagesX, world.pagesY, world.pagesZ);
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

    void RecordTick(Recorder& recorder, World& world, Mode mode) {
        const Context& context = *recorder.context;
        ID3D12GraphicsCommandList* list = recorder.list;
        Bind(context, list, world, mode == Mode::ReactOnly);
        recorder.Stamp();
        switch (mode) {
            case Mode::Heat: Stage(list, context.heat.Get(), world); break;
            case Mode::FusedCopy: Stage(list, context.heatCopy.Get(), world); break;
            case Mode::Fused: Stage(list, context.heatReact.Get(), world); break;
            case Mode::ReactOnly: Stage(list, context.react.Get(), world); break;
            case Mode::Separate:
                Stage(list, context.heat.Get(), world);
                recorder.Stamp();
                Stage(list, context.react.Get(), world);
                break;
        }
        recorder.Stamp();

        world.readIndex = 1 - world.readIndex;
        ++world.tick;
    }

    bool InitWorld(Context& context, World& world, uint32_t scene) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        if (!context.uploaded) {
            gpu::RecordResidentUploads(list, std::span(context.tables));
            context.uploaded = true;
        }

        world.scene = scene;
        world.readIndex = 0;
        world.tick = 0;
        Bind(context, list, world, false);
        Stage(list, context.init.Get(), world);
        return context.queue->ExecuteAndWait();
    }

    std::expected<std::vector<uint64_t>, std::string> RunTicks(Context& context, World& world, Mode mode,
                                                               uint32_t ticks, bool timing) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return std::unexpected("コマンドリストを始められない");

        Recorder recorder{.context = &context, .list = list, .timing = timing};
        for (uint32_t tick = 0; tick < ticks; ++tick)
            RecordTick(recorder, world, mode);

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
        std::vector<uint8_t> pages;
        std::vector<uint32_t> boxes;
        std::vector<uint32_t> ledger;
        std::vector<uint32_t> stats;
    };

    std::expected<Snapshot, std::string> ReadWorld(const Context& context, const World& world) {
        Snapshot snapshot;
        snapshot.pages.resize(world.PageCount() * PAGE_BYTES);
        snapshot.boxes.resize(world.CellCount());
        snapshot.ledger.resize(256);
        snapshot.stats.resize(64);
        const std::pair<ID3D12Resource*, std::span<std::byte>> sources[] = {
            {world.pages[world.readIndex].Get(), std::as_writable_bytes(std::span(snapshot.pages))},
            {world.boxes.Get(), std::as_writable_bytes(std::span(snapshot.boxes))},
            {world.ledger.Get(), std::as_writable_bytes(std::span(snapshot.ledger))},
            {world.stats.Get(), std::as_writable_bytes(std::span(snapshot.stats))},
        };

        std::vector<ComPtr<ID3D12Resource>> readbacks;
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return std::unexpected("読み戻しを始められない");

        for (const auto& [source, target] : sources) {
            readbacks.push_back(gpu::CreateBuffer(context.device, target.size(), gpu::BufferKind::Readback));
            if (!readbacks.back())
                return std::unexpected("読み戻しを作れない");
            gpu::RecordCopyToReadback(list, source, readbacks.back().Get());
        }

        if (!context.queue->ExecuteAndWait())
            return std::unexpected("読み戻しに失敗");

        for (size_t index = 0; index < std::size(sources); ++index) {
            if (!gpu::ReadBuffer(readbacks[index].Get(), sources[index].second))
                return std::unexpected("読み戻せない");
        }

        return snapshot;
    }

    // --- CPU で同じ関数を回す(反応だけの段。確かめ)---
    template <typename T>
    T LoadAt(const std::vector<uint8_t>& bytes, uint64_t offset) {
        T value{};
        std::memcpy(&value, bytes.data() + offset, sizeof(T));
        return value;
    }

    template <typename T>
    void StoreAt(std::vector<uint8_t>& bytes, uint64_t offset, T value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(T));
    }

    struct CpuWorld {
        const World* shape = nullptr;
        std::vector<uint8_t> read;
        std::vector<uint8_t> write;
        std::vector<uint32_t> boxes;
        std::vector<uint32_t> ledger = std::vector<uint32_t>(256, 0);
        std::vector<uint32_t> stats = std::vector<uint32_t>(64, 0);
        uint32_t tick = 0;

        [[nodiscard]] uint32_t Slot(uint32_t x, uint32_t y, uint32_t z) const {
            const uint32_t page = ((z >> 3) * shape->pagesY + (y >> 3)) * shape->pagesX + (x >> 3);
            return page * 512 + ((z & 7) * 8 + (y & 7)) * 8 + (x & 7);
        }

        [[nodiscard]] static uint64_t Address(uint32_t slot, uint32_t plane, uint32_t stride) {
            return uint64_t{slot >> 9} * PAGE_BYTES + plane + (slot & 511) * stride;
        }

        [[nodiscard]] CrCell Load(uint32_t slot) const {
            CrCell cell{};
            const auto ids = LoadAt<uint64_t>(read, Address(slot, PLANE_A, 8));
            for (uint32_t index = 0; index < CR_SLOTS; ++index) {
                cell.ids[index] = static_cast<uint32_t>((ids >> (index * 8)) & 0xFF);
                cell.amounts[index] = LoadAt<uint16_t>(read, Address(slot, PLANE_B, 16) + index * 2);
            }
            cell.temperature = LoadAt<uint16_t>(read, Address(slot, PLANE_C, 8));
            return cell;
        }
    };

    uint32_t SpeedBitsOf(const std::vector<uint8_t>& bytes, uint64_t address) {
        uint32_t bits = 0;
        for (uint32_t axis = 0; axis < 3; ++axis)
            bits = std::max<uint32_t>(bits, LoadAt<uint16_t>(bytes, address + axis * 2) & 0x7FFFu);
        return bits;
    }

    void CpuReactTick(const BakedTable& table, CpuWorld& world) {
        const World& shape = *world.shape;
        const int offsets[6][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {-1, 0, 0}, {0, -1, 0}, {0, 0, -1}};
        const uint32_t size[3] = {shape.pagesX * 8, shape.pagesY * 8, shape.pagesZ * 8};
        for (uint32_t z = 0; z < size[2]; ++z) {
            for (uint32_t y = 0; y < size[1]; ++y) {
                for (uint32_t x = 0; x < size[0]; ++x) {
                    const uint32_t slot = world.Slot(x, y, z);
                    CrCell start = world.Load(slot);
                    start.liquidSpeedBits = SpeedBitsOf(world.read, CpuWorld::Address(slot, PLANE_E, 8));
                    start.gasSpeedBits = SpeedBitsOf(world.read, CpuWorld::Address(slot, PLANE_D, 8));

                    uint32_t flags = 0;
                    for (uint32_t index = 0; index < CR_SLOTS; ++index) {
                        if (start.ids[index] != 0)
                            flags |= (table.species[start.ids[index]].x >> 8) & 0xFF;
                    }

                    CrNeighbors neighbors{};
                    for (uint32_t face = 0; face < 6; ++face) {
                        const int nx = static_cast<int>(x) + offsets[face][0];
                        const int ny = static_cast<int>(y) + offsets[face][1];
                        const int nz = static_cast<int>(z) + offsets[face][2];
                        const bool inside = nx >= 0 && ny >= 0 && nz >= 0 && nx < static_cast<int>(size[0]) &&
                                            ny < static_cast<int>(size[1]) && nz < static_cast<int>(size[2]);
                        neighbors.temperatures[face] = start.temperature;
                        if (!inside)
                            continue;

                        const uint32_t neighbor = world.Slot(nx, ny, nz);
                        neighbors.temperatures[face] = world.Load(neighbor).temperature;
                        if ((flags & CR_SPECIES_NEIGHBOR_FILL) != 0)
                            neighbors.fills[face] = CrFill(table.View(), world.Load(neighbor));
                    }

                    const uint32_t boxWord = world.boxes[slot];
                    const CrBox box{.species = boxWord & 0xFF, .amount = boxWord >> 16, .face = (boxWord >> 8) & 0xFF};
                    const uint32_t noise = CrMix(slot ^ (world.tick * 0x632BE5ABu) ^ SEED);
                    const CrResult result = CrStepCell(table.View(), start, neighbors, box, noise);

                    uint64_t ids = 0;
                    for (uint32_t index = 0; index < CR_SLOTS; ++index) {
                        ids |= uint64_t{result.cell.ids[index]} << (index * 8);
                        StoreAt<uint16_t>(world.write, CpuWorld::Address(slot, PLANE_B, 16) + index * 2,
                                          static_cast<uint16_t>(result.cell.amounts[index]));
                    }
                    StoreAt<uint64_t>(world.write, CpuWorld::Address(slot, PLANE_A, 8), ids);
                    const uint32_t c = LoadAt<uint32_t>(world.read, CpuWorld::Address(slot, PLANE_C, 8));
                    StoreAt<uint32_t>(world.write, CpuWorld::Address(slot, PLANE_C, 8),
                                      (c & 0xFFFF0000u) | result.cell.temperature);
                    StoreAt<uint32_t>(world.write, CpuWorld::Address(slot, PLANE_C, 8) + 4,
                                      LoadAt<uint32_t>(world.read, CpuWorld::Address(slot, PLANE_C, 8) + 4));
                    world.boxes[slot] = result.box.species | (result.box.face << 8) | (result.box.amount << 16);
                    for (uint32_t entry = 0; entry < CR_LEDGER_SLOTS; ++entry)
                        world.ledger[result.ledgerSpecies[entry]] += result.ledgerSpecies[entry] != 0
                                                                         ? result.ledgerAmounts[entry]
                                                                         : 0;
                    world.stats[0] += result.rowsApplied;
                    world.stats[1] += result.rowsWaited;
                    world.stats[2] += result.evicted;
                }
            }
        }

        std::swap(world.read, world.write);
        ++world.tick;
    }

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        Log(Channel::Gpu, condition ? Level::Info : Level::Error, "{} {}", condition ? "OK  " : "FAILED", text);
        if (!condition)
            ++failureCount;
    }

    std::expected<void, std::string> CheckAgainstCpu(Context& context, const BakedTable& table) {
        constexpr uint32_t TICKS = 60;
        auto world = CreateWorld(context, 4, 4, 4);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, 2))
            return std::unexpected("初めの段に失敗");

        auto start = ReadWorld(context, *world);
        if (!start)
            return std::unexpected(start.error());

        CpuWorld cpu{.shape = &*world, .read = start->pages, .write = start->pages, .boxes = start->boxes};
        for (uint32_t tick = 0; tick < TICKS; ++tick)
            CpuReactTick(table, cpu);

        if (auto run = RunTicks(context, *world, Mode::ReactOnly, TICKS, false); !run)
            return std::unexpected(run.error());

        auto end = ReadWorld(context, *world);
        if (!end)
            return std::unexpected(end.error());

        Expect(end->pages == cpu.read,
               "反応だけの段 60 刻み: GPU の頁(A B C D E)が CPU と同じ関数の結果とビット単位で同じ");
        Expect(end->boxes == cpu.boxes, "溢れの箱が CPU と同じ");
        Expect(end->ledger == cpu.ledger, "帳簿へ出た量(物質ごと)が CPU と同じ");
        Expect(rng::equal(end->stats | views::take(3), cpu.stats | views::take(3)),
               "当てた行・待った行・箱へ移した数が CPU と同じ");
        Log(Channel::Gpu, Level::Info, "      当てた行 {}・待った行 {}・箱へ移した {}(32³ セル・60 刻み)",
            end->stats[0], end->stats[1], end->stats[2]);
        Expect(end->stats[2] > 0 && end->stats[1] > 0,
               "場面に 9 種目が出来るセルがある(箱へ移す・箱が埋まって待つ道を通る)");
        return {};
    }

    // --- 測る ---
    double Median(std::vector<double> values) {
        rng::sort(values);
        return values.empty() ? 0.0 : values[values.size() / 2];
    }

    std::expected<void, std::string> Measure(Context& context, World& world, Mode mode, uint32_t scene,
                                             const char* sceneName) {
        constexpr uint32_t WARM_TICKS = 10;
        constexpr uint32_t MEASURED_TICKS = 30;
        if (!InitWorld(context, world, scene))
            return std::unexpected("初めの段に失敗");
        if (auto warm = RunTicks(context, world, mode, WARM_TICKS, false); !warm)
            return std::unexpected(warm.error());

        auto stamps = RunTicks(context, world, mode, MEASURED_TICKS, true);
        if (!stamps)
            return std::unexpected(stamps.error());

        const uint32_t stages = StageCount(mode);
        const uint32_t perTick = stages + 1;
        std::vector<double> tickTimes;
        std::vector<std::vector<double>> stageTimes(stages);
        for (uint32_t tick = 0; tick < MEASURED_TICKS; ++tick) {
            const uint64_t* tickStamps = stamps->data() + size_t{tick} * perTick;
            tickTimes.push_back(static_cast<double>(tickStamps[stages] - tickStamps[0]) / context.ticksPerMillisecond);
            for (uint32_t stage = 0; stage < stages; ++stage)
                stageTimes[stage].push_back(static_cast<double>(tickStamps[stage + 1] - tickStamps[stage]) /
                                            context.ticksPerMillisecond);
        }

        auto snapshot = ReadWorld(context, world);
        if (!snapshot)
            return std::unexpected(snapshot.error());

        const double tickMs = Median(tickTimes);
        const double cells = static_cast<double>(world.CellCount());
        std::string breakdown;
        for (uint32_t stage = 0; stage < stages; ++stage)
            breakdown += std::format("{}{:.3f}", stage == 0 ? "" : " / ", Median(stageTimes[stage]) * 1.0e6 / cells);

        const double cellTicks = cells * (WARM_TICKS + MEASURED_TICKS);
        Log(Channel::Gpu, Level::Info,
            "| {} | {} | {}×{}×{} 頁({:.0f} 万セル) | {:.3f} | **{:.3f}** | {} | {:.2f} / {:.3f} / {:.4f} |",
            ModeName(mode), sceneName, world.pagesX, world.pagesY, world.pagesZ, cells / 1.0e4, tickMs,
            tickMs * 1.0e6 / cells, breakdown, snapshot->stats[0] / cellTicks, snapshot->stats[1] / cellTicks,
            snapshot->stats[2] / cellTicks);
        return {};
    }

    struct BenchArguments {
        uint32_t pages[3] = {32, 32, 16};
        bool skipCheck = false;
        bool checkOnly = false;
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
            } else if (name == "--skip-check" || name == "--check-only") {
                (name == "--skip-check" ? bench.skipCheck : bench.checkOnly) = true;
                arguments.erase(arguments.begin() + (std::ptrdiff_t)index);
            } else {
                ++index;
            }
        }

        return bench;
    }

    std::expected<void, std::string> MeasureAll(Context& context, const BenchArguments& bench) {
        auto world = CreateWorld(context, bench.pages[0], bench.pages[1], bench.pages[2]);
        if (!world)
            return std::unexpected(world.error());

        Log(Channel::Gpu, Level::Info,
            "| 段 | 場面 | 格子 | ms/刻み(中央値) | ns/セル/刻み | 段ごとの ns/セル | 当てた行 / 待った行 / 箱へ(1 "
            "セル 1 刻み当たり) |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|");
        const std::pair<uint32_t, const char*> scenes[] = {
            {3, "空気だけ(中身 0)"},
            {0, "反応しないセル(土 + 水・293 K・行は見るが条件が合わない)"},
            {1, "燃えるセル(7 種・900 K・6 行が当たる)"},
            {2, "森の火(16 に 1 つ燃える・16 に 1 つ 9 種目)"},
        };
        for (const auto& [scene, sceneName] : scenes) {
            for (const Mode mode : {Mode::Heat, Mode::FusedCopy, Mode::Fused, Mode::Separate}) {
                if (auto measured = Measure(context, *world, mode, scene, sceneName); !measured)
                    return measured;
            }
        }

        return {};
    }

    int Run(std::vector<char*> arguments) {
        const BenchArguments bench = TakeBenchArguments(arguments);
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_cell_rows_bench [--warp] [--queue direct|compute] [--pages x y z] [--skip-check] "
                "[--check-only]");
            return 2;
        }

        auto table = Bake(BenchTable());
        if (!table) {
            for (const Finding& finding : table.error())
                Log(Channel::Gpu, Level::Error, "ベイク: {}", finding.text);
            return 1;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_rows_bench: {}", device.error());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), options->queueType);
        if (!queue)
            return 1;

        auto context = CreateContext(device->Get(), *queue, *table);
        if (!context) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_rows_bench: {}", context.error());
            return 1;
        }

        if (!bench.skipCheck) {
            if (auto check = CheckAgainstCpu(*context, *table); !check) {
                Log(Channel::Gpu, Level::Error, "gpu_cell_rows_bench: {}", check.error());
                return 1;
            }
        }

        if (!bench.checkOnly) {
            if (auto measured = MeasureAll(*context, bench); !measured) {
                Log(Channel::Gpu, Level::Error, "gpu_cell_rows_bench: {}", measured.error());
                return 1;
            }
        }

        if (failureCount != 0)
            Log(Channel::Gpu, Level::Error, "gpu_cell_rows_bench: 確かめ {} 件が合わない", failureCount);

        return failureCount == 0 ? 0 : 1;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
