// gpu_cell_page_bench.cpp — 新しい 48 B のセルの頁(8³・5 枚の面の SoA)の上で 温度だけ / 液体だけ の 1 刻みの費用を測る捨てる試作
// (T-1408 = C-1a・C-1b。design-cells §7)。shaders/bench/cell_page.hlsl の段を、木なしの一様な格子(全部の頁が起きている)で回し、
// タイムスタンプで 1 刻みと段ごとの時間を取って ns/セル/刻み にする。結果は Markdown の表の行としてログに出す(docs/perf.md に貼る)。
//
// 先に小さい格子(4 × 4 × 4 頁)で確かめる(合わなければ終了コード 1):
//   - 頁の面の並びがシェーダーの定数と state_field.hlsli の SfPlaceOnPage の答えで同じ(C-0 の並びをそのまま使っている)
//   - 温度: 値がはじめの最小〜最大に収まる(6 面の重みの和 ≤ 7/8 で振動しない)
//   - 液体(崩れる水・柱の圧 2 つの形): 物質ごとの量の和がビット単位で同じ・枠が足りず落ちた包み 0
//   - 静かな池(2 つの形): 量がビット単位で変わらず、面の速さが全部 0(柱の圧の遅れで揺れが出ない)
// ctest には登録しない(合否の無い計測が主)。走らせ方: `job.py run -Preset release -Exe gpu_cell_page_bench [-- --pages 32 32 16]`。
#include <array>
#include <bit>
#include <cmath>
#include <tuple>
#include <utility>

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

    // --- シェーダーの定数(cell_page.hlsl と同じ)---
    constexpr uint32_t PAGE_BYTES = 24576;
    constexpr uint32_t PLANE_A = 0;
    constexpr uint32_t PLANE_B = 4096;
    constexpr uint32_t PLANE_C = 12288;
    constexpr uint32_t PLANE_E = 20480;
    constexpr uint32_t CELLS_PER_PAGE = 512;
    constexpr uint32_t SUBSTANCE_COUNT = 256;
    constexpr uint32_t ROOT_CONSTANTS = 8;
    constexpr uint32_t MAX_QUERIES = 512;

    constexpr float CELL_EDGE_METERS = 0.5f;
    constexpr float TICK_SECONDS = 1.0f / 60.0f;
    constexpr float GRAVITY = 9.81f;

    // --- C-0 の並びと同じか(state_field.hlsli の登録の順の計算)---
    bool LayoutMatchesShader() {
        using namespace bicameral::state_field;
        constexpr uint32_t truth = SF_FLAG_HASHED | SF_FLAG_PAGE_PLANE;
        const SfFieldDesc fields[] = {
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U8, SF_PHASE_NONE, SF_SCALE_SAME, truth, 8),
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_VOLUME, truth | SF_FLAG_CONSERVED, 8),
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1),
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 3),
            SfMakeFieldDesc(SF_PLACE_FACE, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 3),
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1),
            SfMakeFieldDesc(SF_PLACE_FACE, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 3),
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1),
        };
        const uint32_t expected[] = {PLANE_A, PLANE_B, PLANE_C, PLANE_C, 16384, 16384, PLANE_E, PLANE_E};

        SfPlaneCursor cursor = SfMakePlaneCursor();
        bool same = true;
        for (size_t index = 0; index < std::size(fields); ++index) {
            same = same && SfDescValid(fields[index]) &&
                   SfPlaneSlotOf(cursor, fields[index]).pageOffsetBytes == expected[index];
            cursor = SfPlaceOnPage(cursor, fields[index]);
        }

        return same && SfPlanePageBytes(cursor) == PAGE_BYTES;
    }

    // --- 物質の表(x 相・y 伝わりやすさ Q16・z 熱の容量・w 密度 Q8)。値は測るための仮(ゲームの中身ではない)---
    std::vector<uint32_t> SubstanceTable() {
        std::vector<uint32_t> table(size_t{SUBSTANCE_COUNT} * 4, 0);
        const auto set = [&](uint32_t id, uint32_t phase, uint32_t conductivity, uint32_t capacity, uint32_t density) {
            table[id * 4 + 0] = phase;
            table[id * 4 + 1] = conductivity;
            table[id * 4 + 2] = capacity;
            table[id * 4 + 3] = density;
        };

        set(1, 1, 6000, 2, 0);    // 固い物 1
        set(2, 1, 1000, 3, 0);    // 固い物 2
        set(3, 1, 9000, 1, 0);    // 固い物 3(6 面 × 9000 / 65536 ≤ 7/8)
        set(4, 3, 3000, 4, 256);  // 液体 1
        set(5, 3, 1500, 2, 230);  // 液体 2(軽い)

        return table;
    }

    // --- 段 ---
    enum class Mode : uint8_t { Heat, LiquidDelay, LiquidScan };

    const char* ModeName(Mode mode) {
        switch (mode) {
            case Mode::Heat: return "温度だけ(C-1a)";
            case Mode::LiquidDelay: return "液体だけ・柱の圧は頁ごとに 1 刻み遅れ(C-1b)";
            case Mode::LiquidScan: return "液体だけ・柱の圧は全体の走査(比べ)";
        }

        return "";
    }

    struct Pipelines {
        ComPtr<ID3D12PipelineState> init;
        ComPtr<ID3D12PipelineState> initBottom;
        ComPtr<ID3D12PipelineState> heat;
        ComPtr<ID3D12PipelineState> faceDelay;
        ComPtr<ID3D12PipelineState> faceScan;
        ComPtr<ID3D12PipelineState> limit;
        ComPtr<ID3D12PipelineState> applyDelay;
        ComPtr<ID3D12PipelineState> applyScan;
        ComPtr<ID3D12PipelineState> columnScan;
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
        uint32_t pagesX = 0;
        uint32_t pagesY = 0;
        uint32_t pagesZ = 0;
        uint32_t scene = 0;
        uint32_t readIndex = 0;
        ComPtr<ID3D12Resource> pages[2];
        ComPtr<ID3D12Resource> limits;
        ComPtr<ID3D12Resource> bottoms[2];
        ComPtr<ID3D12Resource> columnHead;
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

    std::expected<Context, std::string> CreateContext(ID3D12Device5* device, gpu::ImmediateQueue& queue) {
        Context context{.device = device, .queue = &queue};
        context.layout = {.uavCount = 7, .rootConstantCount = ROOT_CONSTANTS, .srvCount = 1};
        context.rootSignature = gpu::CreateRootSignature(device, context.layout);
        if (!context.rootSignature)
            return std::unexpected("ルート署名を作れない");

        const std::pair<ComPtr<ID3D12PipelineState>*, const char*> pipelines[] = {
            {&context.pipelines.init, "cell_page_init"},
            {&context.pipelines.initBottom, "cell_page_init_bottom"},
            {&context.pipelines.heat, "cell_page_heat"},
            {&context.pipelines.faceDelay, "cell_page_liquid_face"},
            {&context.pipelines.faceScan, "cell_page_liquid_face_scan"},
            {&context.pipelines.limit, "cell_page_liquid_limit"},
            {&context.pipelines.applyDelay, "cell_page_liquid_apply"},
            {&context.pipelines.applyScan, "cell_page_liquid_apply_scan"},
            {&context.pipelines.columnScan, "cell_page_column_scan"},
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

    std::expected<World, std::string> CreateWorld(const Context& context, uint32_t pagesX, uint32_t pagesY,
                                                  uint32_t pagesZ) {
        World world{.pagesX = pagesX, .pagesY = pagesY, .pagesZ = pagesZ};
        const uint64_t pageBytes = world.PageCount() * PAGE_BYTES;
        for (auto& pages : world.pages)
            pages = gpu::CreateBuffer(context.device, pageBytes, gpu::BufferKind::UnorderedAccess);
        for (auto& bottom : world.bottoms)
            bottom = gpu::CreateBuffer(context.device, world.PageCount() * 64 * 4, gpu::BufferKind::UnorderedAccess);

        world.limits = gpu::CreateBuffer(context.device, world.CellCount() * 4, gpu::BufferKind::UnorderedAccess);
        world.columnHead = gpu::CreateBuffer(context.device, world.CellCount() * 4, gpu::BufferKind::UnorderedAccess);
        world.stats = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::UnorderedAccess);
        if (!world.pages[0] || !world.pages[1] || !world.bottoms[0] || !world.bottoms[1] || !world.limits ||
            !world.columnHead || !world.stats)
            return std::unexpected("世界のバッファを作れない");

        return world;
    }

    uint32_t FloatBits(float value) {
        return std::bit_cast<uint32_t>(value);
    }

    void Bind(const Context& context, ID3D12GraphicsCommandList* list, const World& world) {
        const uint32_t read = world.readIndex;
        const uint32_t write = 1 - read;
        list->SetComputeRootSignature(context.rootSignature.Get());
        list->SetComputeRootUnorderedAccessView(0, world.pages[read]->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(1, world.pages[write]->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, world.limits->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(3, world.bottoms[read]->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(4, world.bottoms[write]->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(5, world.columnHead->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(6, world.stats->GetGPUVirtualAddress());

        const uint32_t constants[ROOT_CONSTANTS] = {world.pagesX,
                                                    world.pagesY,
                                                    world.pagesZ,
                                                    world.scene,
                                                    FloatBits(TICK_SECONDS / CELL_EDGE_METERS),
                                                    FloatBits(GRAVITY * TICK_SECONDS),
                                                    0x1234567u,
                                                    0};
        list->SetComputeRoot32BitConstants(context.layout.RootConstantIndex(), ROOT_CONSTANTS, constants, 0);
        list->SetComputeRootShaderResourceView(context.layout.SrvIndex(0),
                                               context.substances.buffer->GetGPUVirtualAddress());
    }

    void Barrier(ID3D12GraphicsCommandList* list) {
        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        list->ResourceBarrier(1, &barrier);
    }

    void Stage(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pipeline, uint32_t x, uint32_t y, uint32_t z) {
        list->SetPipelineState(pipeline);
        list->Dispatch(x, y, z);
        Barrier(list);
    }

    // --- 刻み ---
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

    uint32_t StageCount(Mode mode) {
        return mode == Mode::Heat ? 1u : (mode == Mode::LiquidDelay ? 3u : 4u);
    }

    void RecordTick(Recorder& recorder, World& world, Mode mode) {
        const Pipelines& pipelines = recorder.context->pipelines;
        ID3D12GraphicsCommandList* list = recorder.list;
        Bind(*recorder.context, list, world);
        recorder.Stamp();

        const uint32_t x = world.pagesX;
        const uint32_t y = world.pagesY;
        const uint32_t z = world.pagesZ;
        if (mode == Mode::Heat) {
            Stage(list, pipelines.heat.Get(), x, y, z);
            recorder.Stamp();
        } else {
            const bool scan = mode == Mode::LiquidScan;
            if (scan) {
                Stage(list, pipelines.columnScan.Get(), x, 1, z);
                recorder.Stamp();
            }

            Stage(list, scan ? pipelines.faceScan.Get() : pipelines.faceDelay.Get(), x, y, z);
            recorder.Stamp();
            Stage(list, pipelines.limit.Get(), x, y, z);
            recorder.Stamp();
            Stage(list, scan ? pipelines.applyScan.Get() : pipelines.applyDelay.Get(), x, y, z);
            recorder.Stamp();
        }

        world.readIndex = 1 - world.readIndex;
    }

    bool InitWorld(Context& context, World& world, uint32_t scene) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        if (!context.substancesUploaded) {
            gpu::RecordResidentUploads(list, std::span(&context.substances, 1));
            context.substancesUploaded = true;
        }

        world.scene = scene;
        world.readIndex = 0;
        Bind(context, list, world);
        Stage(list, context.pipelines.init.Get(), world.pagesX, world.pagesY, world.pagesZ);
        Stage(list, context.pipelines.initBottom.Get(), world.pagesX, 1, world.pagesZ);

        return context.queue->ExecuteAndWait();
    }

    // ticks 刻み進める。timing なら段ごとの時刻を返す(刻み × (段 + 1))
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

    // --- 読み戻して数える ---
    struct Snapshot {
        std::vector<uint8_t> pages;
        uint32_t dropped = 0;
    };

    std::expected<Snapshot, std::string> ReadWorld(const Context& context, const World& world) {
        const uint64_t bytes = world.PageCount() * PAGE_BYTES;
        const ComPtr<ID3D12Resource> readback = gpu::CreateBuffer(context.device, bytes, gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> statsReadback = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::Readback);
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!readback || !statsReadback || list == nullptr)
            return std::unexpected("読み戻しを作れない");

        gpu::RecordCopyToReadback(list, world.pages[world.readIndex].Get(), readback.Get());
        gpu::RecordCopyToReadback(list, world.stats.Get(), statsReadback.Get());
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("読み戻しに失敗");

        Snapshot snapshot;
        snapshot.pages.resize(bytes);
        uint32_t stats[64] = {};
        if (!gpu::ReadBuffer(readback.Get(), std::as_writable_bytes(std::span(snapshot.pages))) ||
            !gpu::ReadBuffer(statsReadback.Get(), std::as_writable_bytes(std::span(stats))))
            return std::unexpected("読み戻せない");

        snapshot.dropped = stats[0];
        return snapshot;
    }

    float HalfToFloat(uint32_t bits) {
        const uint32_t sign = (bits >> 15) & 1;
        const uint32_t exponent = (bits >> 10) & 31;
        const uint32_t mantissa = bits & 1023;
        float value = exponent == 0 ? std::ldexp(static_cast<float>(mantissa), -24)
                                    : std::ldexp(static_cast<float>(mantissa | 1024), static_cast<int>(exponent) - 25);
        return sign != 0 ? -value : value;
    }

    struct Tally {
        std::array<uint64_t, SUBSTANCE_COUNT> amountById{};
        uint32_t minTemperature = 0xFFFFFFFFu;
        uint32_t maxTemperature = 0;
        float maxSpeed = 0;
    };

    template <typename T>
    T LoadAt(const std::vector<uint8_t>& bytes, uint64_t offset) {
        T value{};
        std::memcpy(&value, bytes.data() + offset, sizeof(T));
        return value;
    }

    Tally Count(const Snapshot& snapshot, uint64_t pageCount) {
        Tally tally;
        for (uint64_t page = 0; page < pageCount; ++page) {
            for (uint32_t local = 0; local < CELLS_PER_PAGE; ++local) {
                const uint64_t base = page * PAGE_BYTES;
                const uint64_t ids = LoadAt<uint64_t>(snapshot.pages, base + PLANE_A + local * 8);
                for (uint32_t slot = 0; slot < 8; ++slot) {
                    const auto id = static_cast<uint32_t>((ids >> (slot * 8)) & 0xFF);
                    const uint32_t amount = LoadAt<uint16_t>(snapshot.pages, base + PLANE_B + local * 16 + slot * 2);
                    tally.amountById[id] += amount;
                }

                const uint32_t temperature = LoadAt<uint16_t>(snapshot.pages, base + PLANE_C + local * 8);
                tally.minTemperature = std::min(tally.minTemperature, temperature);
                tally.maxTemperature = std::max(tally.maxTemperature, temperature);
                for (uint32_t axis = 0; axis < 3; ++axis) {
                    const uint32_t bits = LoadAt<uint16_t>(snapshot.pages, base + PLANE_E + local * 8 + axis * 2);
                    tally.maxSpeed = std::max(tally.maxSpeed, std::abs(HalfToFloat(bits)));
                }
            }
        }

        return tally;
    }

    // --- 確かめ(小さい格子)---
    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        Log(Channel::Gpu, condition ? Level::Info : Level::Error, "{} {}", condition ? "OK  " : "FAILED", text);
        if (!condition)
            ++failureCount;
    }

    bool SameAmounts(const Tally& a, const Tally& b) {
        for (uint32_t id = 1; id < SUBSTANCE_COUNT; ++id) {
            if (a.amountById[id] != b.amountById[id])
                return false;
        }

        return true;
    }

    std::expected<Snapshot, std::string> CheckLiquid(Context& context, World& world, Mode mode, uint32_t scene,
                                                     uint32_t ticks) {
        if (!InitWorld(context, world, scene))
            return std::unexpected("初めの段に失敗");

        auto before = ReadWorld(context, world);
        if (!before)
            return std::unexpected(before.error());

        const Tally start = Count(*before, world.PageCount());
        float peakSpeed = 0;
        for (uint32_t done = 0; done < ticks; done += 60) {
            if (auto run = RunTicks(context, world, mode, 60, false); !run)
                return std::unexpected(run.error());

            auto middle = ReadWorld(context, world);
            if (!middle)
                return std::unexpected(middle.error());

            peakSpeed = std::max(peakSpeed, Count(*middle, world.PageCount()).maxSpeed);
        }

        auto after = ReadWorld(context, world);
        if (!after)
            return std::unexpected(after.error());

        const Tally end = Count(*after, world.PageCount());
        const std::string name = ModeName(mode);
        if (scene != 2) {
            const std::string sceneName = scene == 1 ? "崩れる水" : "全部の面が流れる水";
            Expect(SameAmounts(start, end), name + ": " + sceneName + "の物質ごとの量の和がビット単位で同じ");
            Expect(after->dropped == 0, name + ": 枠が足りず落ちた包み 0");
            Log(Channel::Gpu, Level::Info,
                "      液体 1 {} → {}・液体 2 {} → {}・速さの最大 {:.2f} m/s(途中の最大 {:.2f})・温度 {}〜{}",
                start.amountById[4], end.amountById[4], start.amountById[5], end.amountById[5], end.maxSpeed, peakSpeed,
                end.minTemperature, end.maxTemperature);
        } else {
            Expect(before->pages == after->pages,
                   name + ": 静かな池は " + std::to_string(ticks) + " 刻みでビット単位で同じ");
            Expect(peakSpeed == 0.0f, name + ": 静かな池の面の速さは全部 0");
        }

        return std::move(*after);
    }

    // 柱の圧の 2 つの形の違い: 量の違うセルの数と、液体の量の差の絶対値の和 ÷ 液体の和
    void CompareColumnForms(const Snapshot& delayed, const Snapshot& scanned, uint64_t pageCount) {
        uint64_t differentCells = 0;
        uint64_t absoluteDifference = 0;
        uint64_t total = 0;
        for (uint64_t cell = 0; cell < pageCount * CELLS_PER_PAGE; ++cell) {
            const uint64_t base = (cell / CELLS_PER_PAGE) * PAGE_BYTES + PLANE_B + (cell % CELLS_PER_PAGE) * 16;
            bool different = false;
            for (uint32_t slot = 0; slot < 8; ++slot) {
                const int64_t a = LoadAt<uint16_t>(delayed.pages, base + slot * 2);
                const int64_t b = LoadAt<uint16_t>(scanned.pages, base + slot * 2);
                different = different || a != b;
                absoluteDifference += static_cast<uint64_t>(a > b ? a - b : b - a);
                total += static_cast<uint64_t>(a);
            }

            differentCells += different ? 1 : 0;
        }

        Log(Channel::Gpu, Level::Info,
            "      柱の圧の遅れ と 全体の走査 の違い(崩れる水 600 刻み): 量の違うセル {} / {}・量の差の和 ÷ 量の和 "
            "{:.4f}",
            differentCells, pageCount * CELLS_PER_PAGE,
            static_cast<double>(absoluteDifference) / static_cast<double>(total));
    }

    std::expected<void, std::string> CheckAll(Context& context) {
        Expect(LayoutMatchesShader(),
               "頁の面の並び = SfPlaceOnPage の答え(A 0・B 4096・C 12288・D 16384・E 20480・24 KB)");

        auto world = CreateWorld(context, 4, 4, 4);
        if (!world)
            return std::unexpected(world.error());

        // 温度: はじめの最小〜最大に収まる
        if (!InitWorld(context, *world, 0))
            return std::unexpected("初めの段に失敗");

        auto before = ReadWorld(context, *world);
        if (auto run = RunTicks(context, *world, Mode::Heat, 300, false); !run)
            return std::unexpected(run.error());

        auto after = ReadWorld(context, *world);
        if (!before || !after)
            return std::unexpected("読み戻せない");

        const Tally start = Count(*before, world->PageCount());
        const Tally end = Count(*after, world->PageCount());
        Expect(end.minTemperature >= start.minTemperature && end.maxTemperature <= start.maxTemperature &&
                   end.maxTemperature - end.minTemperature < start.maxTemperature - start.minTemperature,
               "温度は 300 刻みで初めの範囲に収まり、幅が縮む");
        Log(Channel::Gpu, Level::Info, "      温度 {}〜{} → {}〜{}(1/16 K)", start.minTemperature, start.maxTemperature,
            end.minTemperature, end.maxTemperature);

        std::vector<Snapshot> dams;
        for (const Mode mode : {Mode::LiquidDelay, Mode::LiquidScan}) {
            auto dam = CheckLiquid(context, *world, mode, 1, 600);
            if (!dam)
                return std::unexpected(dam.error());

            dams.push_back(std::move(*dam));
            if (auto pool = CheckLiquid(context, *world, mode, 2, 300); !pool)
                return std::unexpected(pool.error());
            if (auto flowing = CheckLiquid(context, *world, mode, 3, 300); !flowing)
                return std::unexpected(flowing.error());
        }

        CompareColumnForms(dams[0], dams[1], world->PageCount());

        return {};
    }

    // --- 測る(大きい格子)---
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

        const double tickMs = Median(tickTimes);
        const double cells = static_cast<double>(world.CellCount());
        std::string breakdown;
        for (uint32_t stage = 0; stage < stages; ++stage)
            breakdown += std::format("{}{:.2f}", stage == 0 ? "" : " / ", Median(stageTimes[stage]) * 1.0e6 / cells);

        Log(Channel::Gpu, Level::Info, "| {} | {} | {}×{}×{} 頁({:.1f} 万セル) | {:.3f} | **{:.2f}** | {} |",
            ModeName(mode), sceneName, world.pagesX, world.pagesY, world.pagesZ, cells / 1.0e4, tickMs,
            tickMs * 1.0e6 / cells, breakdown);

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

    int Run(std::vector<char*> arguments) {
        const BenchArguments bench = TakeBenchArguments(arguments);
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_cell_page_bench [--warp] [--queue direct|compute] [--pages x y z] [--skip-check] "
                "[--check-only]");
            return 2;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_page_bench: {}", device.error());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), options->queueType);
        if (!queue)
            return 1;

        auto context = CreateContext(device->Get(), *queue);
        if (!context) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_page_bench: {}", context.error());
            return 1;
        }

        if (!bench.skipCheck) {
            if (auto check = CheckAll(*context); !check) {
                Log(Channel::Gpu, Level::Error, "gpu_cell_page_bench: {}", check.error());
                return 1;
            }
        }

        if (!bench.checkOnly) {
            auto world = CreateWorld(*context, bench.pages[0], bench.pages[1], bench.pages[2]);
            if (!world) {
                Log(Channel::Gpu, Level::Error, "gpu_cell_page_bench: {}", world.error());
                return 1;
            }

            Log(Channel::Gpu, Level::Info, "| 段 | 場面 | 格子 | ms/刻み(中央値) | ns/セル/刻み | 段ごとの ns/セル |");
            Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|");
            const std::tuple<Mode, uint32_t, const char*> runs[] = {
                {Mode::Heat, 0, "固い物 3 種のまだら"},
                {Mode::LiquidDelay, 1, "崩れる水(刻み 10〜40)"},
                {Mode::LiquidScan, 1, "崩れる水(刻み 10〜40)"},
                {Mode::LiquidDelay, 3, "全部の面が流れる水(下 3/4)"},
                {Mode::LiquidScan, 3, "全部の面が流れる水(下 3/4)"},
                {Mode::LiquidDelay, 2, "静かな池"},
                {Mode::LiquidScan, 2, "静かな池"},
            };
            for (const auto& [mode, scene, sceneName] : runs) {
                if (auto measured = Measure(*context, *world, mode, scene, sceneName); !measured) {
                    Log(Channel::Gpu, Level::Error, "gpu_cell_page_bench: {}", measured.error());
                    return 1;
                }
            }
        }

        if (failureCount != 0)
            Log(Channel::Gpu, Level::Error, "gpu_cell_page_bench: 確かめ {} 件が合わない", failureCount);

        return failureCount == 0 ? 0 : 1;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
