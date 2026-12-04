// gpu_cell_coarsen_bench.cpp — C-6「器が尽きたら粗く」の GPU の捨てる試作(T-1489。design-cells §5.4・§6.1・D-725・D-468)。
// shaders/bench/cell_coarsen.hlsl のパス(出来事 → ページ → ⑤ の制御 → 粗くする → 細かくする → 終わり)を 1 ティックずつ並べて
// 30 s(1800 ティック)を 1 つのコマンドリストで回し、CPU のモデル(cell_coarsen_order.h。GPU と同じ並び)と突き合わせる:
//   - 毎ティックの使用のページ・粗くした段数・変更(粗く / 戻す)が同じ・計器(取れない要求・行き来・HOLD など)が同じ
//   - 量(煙)がビット単位で合う: GPU のセル × 体積 + 帳簿 = 出来事で入れた量 = CPU のモデルの同じ値
//   - 同じ入力で同じ結果(GPU を 2 回)
// と、1 ティックの時間(タイムスタンプ: 出来事・ページ・制御と木・終わり)の中央と山、粗くした / 戻したティックの時間を出す。
// 場面と上限は T-1488 と同じ: 上限なし(CPU のモデルで需要の山を測り、その 1.25 倍)と その半分。
// ctest には登録しない(合否の確かめを含む計測)。走らせ方: `job.py run -Preset release -Exe gpu_cell_coarsen_bench`
// `[-- --only steady,burst,flicker]`

#include <algorithm>
#include <array>
#include <expected>
#include <format>
#include <span>
#include <string>
#include <vector>

#include "cell_coarsen_order.h"
#include "core/aliases.h"
#include "core/log.h"
#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"

using namespace bicameral;
namespace cc = ::cell_coarsen;  // 試作の CPU のモデル(bicameral::cell_coarsen = 共通の部品と分ける)

namespace {

    // --- シェーダーの定数(cell_coarsen.hlsl と同じ)---
    constexpr uint32_t SLOT_BYTES = 16;
    constexpr uint32_t SCAN_GROUP = 1024;
    constexpr uint32_t SCAN_GROUPS_MAX = 128;
    constexpr uint32_t S_LEDGER = 2;
    constexpr uint32_t S_INJECTED = 4;
    constexpr uint32_t S_SHORT_TOTAL = 7;
    constexpr uint32_t S_SHORT_TICKS = 8;
    constexpr uint32_t S_LAST_SHORT = 9;
    constexpr uint32_t S_STEPS = 13;
    constexpr uint32_t S_HOLD = 33;
    constexpr uint32_t S_COARSEN_EVENTS = 34;
    constexpr uint32_t S_RESTORE_EVENTS = 35;
    constexpr uint32_t S_OSCILLATIONS = 36;
    constexpr uint32_t S_CANNOT = 37;
    constexpr uint32_t S_PEAK_USED = 38;
    constexpr uint32_t S_PEAK_STEPS = 39;
    constexpr uint32_t S_COARSENED = 46;
    constexpr uint32_t S_REFINED = 47;
    constexpr uint32_t S_TRACE = 64;
    constexpr uint32_t STATE_WORDS = S_TRACE + 2 * cc::TICKS;
    constexpr uint32_t STAMPS_PER_TICK = 5;  // 始め・出来事の後・ページの後・制御と木の後・終わり
    constexpr uint32_t MAX_QUERIES = STAMPS_PER_TICK * cc::TICKS;

    static_assert(cc::SLOT_COUNT / SCAN_GROUP < SCAN_GROUPS_MAX);

    struct GpuConstants {
        uint32_t tick = 0;
        uint32_t cloudFirst = 0;
        uint32_t cloudCount = 0;
        uint32_t capacity = 0;
        uint32_t passLevel = 0;
        uint32_t elementBase = 0;
        uint32_t elementCount = 0;
        uint32_t padding = 0;
    };
    constexpr uint32_t ROOT_CONSTANTS = sizeof(GpuConstants) / 4;
    constexpr uint32_t CONSTANT_PASS_LEVEL = 4;  // passLevel・elementBase・elementCount の語の番号

    enum Uav : uint8_t {
        UavSlots,
        UavPool,
        UavOwners,
        UavFreeQueue,
        UavState,
        UavScan,
        UavCandidates,
        UavArgs,
        UavCount
    };

    enum Pipeline : uint8_t {
        PInit,
        PScanLocal,
        PGrant,
        PArgs,
        PEventMark,
        PEventMeasure,
        PEventApply,
        PPage,
        PControl,
        PCoarsenMark,
        PCoarsenApply,
        PRefineMark,
        PRefineApply,
        PTickEnd,
        PipelineCount
    };

    constexpr const char* PIPELINE_NAMES[PipelineCount] = {
        "cell_coarsen_init",         "cell_coarsen_scan_local",    "cell_coarsen_grant",
        "cell_coarsen_args",         "cell_coarsen_event_mark",    "cell_coarsen_event_measure",
        "cell_coarsen_event_apply",  "cell_coarsen_page",          "cell_coarsen_control",
        "cell_coarsen_coarsen_mark", "cell_coarsen_coarsen_apply", "cell_coarsen_refine_mark",
        "cell_coarsen_refine_apply", "cell_coarsen_tick_end"};

    struct Context {
        ID3D12Device5* device = nullptr;
        gpu::ImmediateQueue* queue = nullptr;
        ComPtr<ID3D12RootSignature> rootSignature;
        ComPtr<ID3D12CommandSignature> dispatchSignature;
        gpu::RootSignatureLayout layout;
        std::array<ComPtr<ID3D12PipelineState>, PipelineCount> pipelines;
        ComPtr<ID3D12QueryHeap> queryHeap;
        ComPtr<ID3D12Resource> timestampReadback;
        double ticksPerMillisecond = 0;
    };

    std::expected<Context, std::string> CreateContext(ID3D12Device5* device, gpu::ImmediateQueue& queue) {
        Context context{.device = device, .queue = &queue};
        context.layout = {.uavCount = UavCount, .rootConstantCount = ROOT_CONSTANTS, .srvCount = 1};
        context.rootSignature = gpu::CreateRootSignature(device, context.layout);
        if (!context.rootSignature)
            return std::unexpected("ルート署名を作れない");

        for (uint32_t i = 0; i < PipelineCount; ++i) {
            const auto bytecode = gpu::LoadShader(std::string("bench/") + PIPELINE_NAMES[i] + ".cso");
            if (!bytecode)
                return std::unexpected(bytecode.error());

            context.pipelines[i] = gpu::CreateComputePipeline(device, context.rootSignature.Get(), *bytecode);
            if (!context.pipelines[i])
                return std::unexpected(std::string("パイプラインを作れない: ") + PIPELINE_NAMES[i]);
        }

        const D3D12_INDIRECT_ARGUMENT_DESC argument{.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
        const D3D12_COMMAND_SIGNATURE_DESC signature{
            .ByteStride = 16, .NumArgumentDescs = 1, .pArgumentDescs = &argument, .NodeMask = 0};
        if (FAILED(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&context.dispatchSignature))))
            return std::unexpected("間接の Dispatch の署名を作れない");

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

    // --- 世界(1 回の走り = 1 つの上限)---
    struct World {
        uint32_t capacity = 0;
        GpuConstants constants;
        std::array<ComPtr<ID3D12Resource>, UavCount> uavs;
        gpu::ResidentBuffer clouds;
        ComPtr<ID3D12Resource> slotsReadback;
        ComPtr<ID3D12Resource> poolReadback;
        ComPtr<ID3D12Resource> stateReadback;
    };

    std::expected<World, std::string> CreateWorld(const Context& context, uint32_t capacity,
                                                  const cc::Schedule& schedule) {
        World world;
        world.capacity = capacity;
        world.constants.capacity = capacity;
        const uint64_t sizes[UavCount] = {uint64_t{cc::SLOT_COUNT} * SLOT_BYTES,
                                          uint64_t{capacity} * cc::PAGE_CELLS * 4,
                                          uint64_t{capacity} * 4,
                                          uint64_t{capacity} * 4,
                                          uint64_t{STATE_WORDS} * 4,
                                          (uint64_t{cc::SLOT_COUNT} * 2 + SCAN_GROUPS_MAX * 2) * 4,
                                          uint64_t{cc::SLOT_COUNT} * 4,
                                          16};
        for (uint32_t i = 0; i < UavCount; ++i) {
            world.uavs[i] = gpu::CreateBuffer(context.device, sizes[i], gpu::BufferKind::UnorderedAccess);
            if (!world.uavs[i])
                return std::unexpected("世界のバッファを作れない");
        }

        std::vector<uint32_t> words;
        for (const cc::Cloud& cloud : schedule.clouds)
            words.insert(words.end(), {cloud.xz, cloud.y, cloud.radius, cloud.amplitude});
        world.clouds = gpu::CreateResidentBuffer(context.device, std::as_bytes(std::span(words)));
        world.slotsReadback = gpu::CreateBuffer(context.device, sizes[UavSlots], gpu::BufferKind::Readback);
        world.poolReadback = gpu::CreateBuffer(context.device, sizes[UavPool], gpu::BufferKind::Readback);
        world.stateReadback = gpu::CreateBuffer(context.device, sizes[UavState], gpu::BufferKind::Readback);
        if (!world.clouds.Valid() || !world.slotsReadback || !world.poolReadback || !world.stateReadback)
            return std::unexpected("雲・読み戻しのバッファを作れない");

        return world;
    }

    // --- 記録 ---
    struct Recorder {
        const Context* context = nullptr;
        World* world = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        uint32_t queries = 0;

        void Stamp() {
            if (queries < MAX_QUERIES)
                list->EndQuery(context->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queries++);
        }

        void Barrier() {
            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

        void Dispatch(Pipeline pipeline, uint32_t groups) {
            list->SetPipelineState(context->pipelines[pipeline].Get());
            list->Dispatch(groups, 1, 1);
            Barrier();
        }

        // 一覧の数だけのグループ(引数は CcArgs・CcGrant が書く)
        void Indirect(Pipeline pipeline) {
            ID3D12Resource* args = world->uavs[UavArgs].Get();
            const D3D12_RESOURCE_BARRIER toIndirect = gpu::Transition(args, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                      D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            list->ResourceBarrier(1, &toIndirect);
            list->SetPipelineState(context->pipelines[pipeline].Get());
            list->ExecuteIndirect(context->dispatchSignature.Get(), 1, args, 0, nullptr, 0);
            const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(args, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &toUav);
            Barrier();
        }

        void SetPass(uint32_t level, uint32_t base, uint32_t count) {
            const uint32_t values[3] = {level, base, count};
            list->SetComputeRoot32BitConstants(context->layout.RootConstantIndex(), 3, values, CONSTANT_PASS_LEVEL);
        }

        void Scan(uint32_t count) { Dispatch(PScanLocal, (count + SCAN_GROUP - 1) / SCAN_GROUP); }
    };

    void Bind(Recorder& recorder) {
        ID3D12GraphicsCommandList* list = recorder.list;
        const World& world = *recorder.world;
        list->SetComputeRootSignature(recorder.context->rootSignature.Get());
        for (uint32_t i = 0; i < UavCount; ++i)
            list->SetComputeRootUnorderedAccessView(i, world.uavs[i]->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstants(recorder.context->layout.RootConstantIndex(), ROOT_CONSTANTS,
                                           &world.constants, 0);
        list->SetComputeRootShaderResourceView(recorder.context->layout.SrvIndex(0),
                                               world.clouds.buffer->GetGPUVirtualAddress());
    }

    // 木を輪の境に合わせる: 粗くする レベル 1〜3 → 細かくする レベル 3〜1(各パス: 印 → スキャン → 配る → 当てる)
    void RecordAdjust(Recorder& recorder) {
        for (uint32_t level = 1; level < cc::LEVELS; ++level) {
            const uint32_t count = cc::SLOT_OFFSET[level + 1] - cc::SLOT_OFFSET[level];
            recorder.SetPass(level, cc::SLOT_OFFSET[level], count);
            recorder.Dispatch(PCoarsenMark, (count + 63) / 64);
            recorder.Scan(count);
            recorder.Dispatch(PGrant, 1);
            recorder.Indirect(PCoarsenApply);
        }
        for (uint32_t level = cc::LEVELS - 1; level >= 1; --level) {
            const uint32_t count = cc::SLOT_OFFSET[level + 1] - cc::SLOT_OFFSET[level];
            recorder.SetPass(level, cc::SLOT_OFFSET[level], count);
            recorder.Dispatch(PRefineMark, (count + 63) / 64);
            recorder.Scan(count);
            recorder.Dispatch(PGrant, 1);
            recorder.Indirect(PRefineApply);
        }
    }

    void RecordTick(Recorder& recorder, uint32_t tick, const cc::Schedule& schedule) {
        GpuConstants& constants = recorder.world->constants;
        constants.tick = tick;
        constants.cloudFirst = schedule.first[tick];
        constants.cloudCount = schedule.count[tick];
        Bind(recorder);
        recorder.Stamp();

        if (constants.cloudCount > 0) {
            recorder.SetPass(0, 0, cc::SLOT_COUNT);
            recorder.Dispatch(PEventMark, (cc::SLOT_COUNT + 63) / 64);
            recorder.Dispatch(PArgs, 1);
            recorder.Indirect(PEventMeasure);
            recorder.Scan(cc::SLOT_COUNT);
            recorder.Dispatch(PGrant, 1);
            recorder.Indirect(PEventApply);
        }
        recorder.Stamp();

        recorder.Dispatch(PPage, recorder.world->capacity);
        recorder.Stamp();

        recorder.Dispatch(PControl, 1);
        RecordAdjust(recorder);
        recorder.Stamp();

        recorder.Dispatch(PTickEnd, 1);
        recorder.Stamp();
    }

    // --- 走らせた結果 ---
    struct GpuRun {
        std::vector<cc::TickTrace> trace;
        std::vector<uint32_t> state;
        uint64_t ledger = 0;
        uint64_t injected = 0;
        uint64_t total = 0;  // 読み戻したセル × 体積 + 帳簿
        std::vector<double> tickMs;
        std::vector<double> adjustMs;  // 制御と木
        std::vector<double> eventMs;
        std::vector<double> pageMs;
    };

    uint64_t Wide(const std::vector<uint32_t>& state, uint32_t word) {
        return uint64_t{state[word]} | (uint64_t{state[word + 1]} << 32);
    }

    uint64_t TotalOf(const std::vector<uint32_t>& slots, const std::vector<uint32_t>& pool, uint64_t ledger) {
        uint64_t total = ledger;
        for (int level = 0; level < cc::LEVELS; ++level) {
            for (uint32_t i = cc::SLOT_OFFSET[level]; i < cc::SLOT_OFFSET[level + 1]; ++i) {
                if (slots[size_t{i} * 4] != cc::Leaf)
                    continue;

                const uint32_t page = slots[size_t{i} * 4 + 1];
                uint64_t sum = uint64_t{slots[size_t{i} * 4 + 2]} * cc::PAGE_CELLS;
                if (page != cc::NO_PAGE) {
                    sum = 0;
                    for (uint32_t c = 0; c < cc::PAGE_CELLS; ++c)
                        sum += pool[size_t{page} * cc::PAGE_CELLS + c];
                }
                total += sum * cc::Weight(level);
            }
        }
        return total;
    }

    std::expected<GpuRun, std::string> RunGpu(Context& context, uint32_t capacity, const cc::Schedule& schedule) {
        auto world = CreateWorld(context, capacity, schedule);
        if (!world)
            return std::unexpected(world.error());

        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return std::unexpected("コマンドリストを始められない");

        gpu::RecordResidentUploads(list, std::span(&world->clouds, 1));
        Recorder recorder{.context = &context, .world = &*world, .list = list};
        Bind(recorder);
        recorder.Dispatch(PInit, (std::max({cc::SLOT_COUNT, capacity, STATE_WORDS}) + 63) / 64);
        RecordAdjust(recorder);
        for (uint32_t tick = 0; tick < cc::TICKS; ++tick)
            RecordTick(recorder, tick, schedule);

        list->ResolveQueryData(context.queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, recorder.queries,
                               context.timestampReadback.Get(), 0);
        gpu::RecordCopyToReadback(list, world->uavs[UavSlots].Get(), world->slotsReadback.Get());
        gpu::RecordCopyToReadback(list, world->uavs[UavPool].Get(), world->poolReadback.Get());
        gpu::RecordCopyToReadback(list, world->uavs[UavState].Get(), world->stateReadback.Get());
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("GPU での実行に失敗");

        GpuRun run;
        std::vector<uint64_t> stamps(recorder.queries);
        std::vector<uint32_t> slots(size_t{cc::SLOT_COUNT} * 4);
        std::vector<uint32_t> pool(size_t{capacity} * cc::PAGE_CELLS);
        run.state.resize(STATE_WORDS);
        if (!gpu::ReadBuffer(context.timestampReadback.Get(), std::as_writable_bytes(std::span(stamps))) ||
            !gpu::ReadBuffer(world->slotsReadback.Get(), std::as_writable_bytes(std::span(slots))) ||
            !gpu::ReadBuffer(world->poolReadback.Get(), std::as_writable_bytes(std::span(pool))) ||
            !gpu::ReadBuffer(world->stateReadback.Get(), std::as_writable_bytes(std::span(run.state))))
            return std::unexpected("読み戻せない");

        for (uint32_t tick = 0; tick < cc::TICKS; ++tick) {
            const uint32_t steps = run.state[S_TRACE + 2 * tick + 1];
            run.trace.push_back({run.state[S_TRACE + 2 * tick], steps & 0xFFu, steps >> 8});
            const uint64_t* s = &stamps[size_t{tick} * STAMPS_PER_TICK];
            const auto ms = [&](uint32_t a, uint32_t b) {
                return static_cast<double>(s[b] - s[a]) / context.ticksPerMillisecond;
            };
            run.tickMs.push_back(ms(0, 4));
            run.eventMs.push_back(ms(0, 1));
            run.pageMs.push_back(ms(1, 2));
            run.adjustMs.push_back(ms(2, 3));
        }
        run.ledger = Wide(run.state, S_LEDGER);
        run.injected = Wide(run.state, S_INJECTED);
        run.total = TotalOf(slots, pool, run.ledger);
        return run;
    }

    // --- CPU のモデル ---
    struct CpuRun {
        std::vector<cc::TickTrace> trace;
        cc::Counters counters;
        uint64_t ledger = 0;
        uint64_t injected = 0;
        bool conserved = true;
    };

    CpuRun RunCpu(uint32_t capacity, const cc::Schedule& schedule) {
        cc::Model model(capacity);
        CpuRun run;
        for (uint32_t tick = 0; tick < cc::TICKS; ++tick) {
            const auto clouds = std::span(schedule.clouds).subspan(schedule.first[tick], schedule.count[tick]);
            run.trace.push_back(model.Tick(static_cast<int>(tick), clouds));
            if (tick % 300 == 299)
                run.conserved = run.conserved && model.Total() == model.Injected();
        }
        run.counters = model.Stats();
        run.ledger = model.Ledger();
        run.injected = model.Injected();
        return run;
    }

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        if (condition)
            return;

        ++failureCount;
        Log(Channel::Gpu, Level::Error, "合わない: {}", text);
    }

    double Median(std::vector<double> values) {
        std::ranges::sort(values);
        return values.empty() ? 0.0 : values[values.size() / 2];
    }

    double Peak(const std::vector<double>& values) {
        return values.empty() ? 0.0 : std::ranges::max(values);
    }

    // 変更(1 粗くした・2 戻した)のあったティックの山(時間はそのティックの全体)
    double PeakOn(const GpuRun& run, uint32_t change) {
        double peak = 0;
        for (size_t t = 0; t < run.trace.size(); ++t) {
            if (run.trace[t].change == change)
                peak = std::max(peak, run.tickMs[t]);
        }
        return peak;
    }

    uint32_t FirstMismatch(const std::vector<cc::TickTrace>& a, const std::vector<cc::TickTrace>& b) {
        for (size_t t = 0; t < std::min(a.size(), b.size()); ++t) {
            if (!(a[t] == b[t]))
                return static_cast<uint32_t>(t);
        }
        return a.size() == b.size() ? 0xFFFFFFFFu : static_cast<uint32_t>(std::min(a.size(), b.size()));
    }

    void CompareCounters(std::string_view scene, const CpuRun& cpu, const GpuRun& gpu) {
        const cc::Counters& c = cpu.counters;
        const std::vector<uint32_t>& s = gpu.state;
        const auto same = [&](uint64_t a, uint64_t b, std::string_view what) {
            Expect(a == b, std::format("{}: {} CPU {} / GPU {}", scene, what, a, b));
        };
        same(c.shortage, s[S_SHORT_TOTAL], "取れない要求");
        same(c.shortageTicks, s[S_SHORT_TICKS], "取れないティック");
        same(static_cast<uint32_t>(c.lastShortageTick), s[S_LAST_SHORT], "最後に取れなかったティック");
        same(c.peakUsed, s[S_PEAK_USED], "使用の最大");
        same(static_cast<uint32_t>(c.coarsenSteps), s[S_STEPS], "粗くした段");
        same(static_cast<uint32_t>(c.peakSteps), s[S_PEAK_STEPS], "粗くした段の最大");
        same(static_cast<uint32_t>(c.coarsenEvents), s[S_COARSEN_EVENTS], "粗くした回数");
        same(static_cast<uint32_t>(c.restoreEvents), s[S_RESTORE_EVENTS], "戻した回数");
        same(static_cast<uint32_t>(c.oscillations), s[S_OSCILLATIONS], "行き来");
        same(static_cast<uint32_t>(c.cannotCoarsen), s[S_CANNOT], "一番粗い形で足りない");
        same(static_cast<uint32_t>(c.hold), s[S_HOLD], "HOLD");
        same(c.coarsenedBlocks, s[S_COARSENED], "粗くしたブロック");
        same(c.refinedBlocks, s[S_REFINED], "細かくしたブロック");
        same(cpu.ledger, gpu.ledger, "帳簿");
        same(cpu.injected, gpu.injected, "入れた量");
    }

    void LogRow(std::string_view scene, uint32_t capacity, const CpuRun& cpu, const GpuRun& gpu, bool exact) {
        const cc::Counters& c = cpu.counters;
        Log(Channel::Gpu, Level::Info,
            "| {} | {} | {}({:.0f} %)| {} | {:.2f} s | {}({})| {} / {} | {} | {} | {:.3f} / {:.3f} | {:.3f} / {:.3f} | "
            "{:.3f} / {:.3f} / {:.3f} | {:.3f} / {:.3f} |",
            scene, capacity, c.peakUsed, 100.0 * c.peakUsed / capacity, c.shortageTicks,
            c.lastShortageTick < 0 ? 0.0 : (c.lastShortageTick + 1) / 60.0, c.coarsenSteps, c.peakSteps,
            c.coarsenEvents, c.restoreEvents, c.oscillations, exact ? "厳密・同じ" : "合わない", Median(gpu.tickMs),
            Peak(gpu.tickMs), Median(gpu.pageMs), Peak(gpu.pageMs), Median(gpu.adjustMs), Peak(gpu.adjustMs),
            Peak(gpu.eventMs), PeakOn(gpu, 1), PeakOn(gpu, 2));
    }

    // 重いティック 5 つの内訳(出来事・ページ・制御と木。変更 1 粗くした・2 戻した・雲の数)
    void LogSlowest(std::string_view scene, uint32_t capacity, const GpuRun& run) {
        std::vector<uint32_t> order(run.tickMs.size());
        for (uint32_t t = 0; t < order.size(); ++t)
            order[t] = t;
        std::ranges::sort(order, [&](uint32_t a, uint32_t b) { return run.tickMs[a] > run.tickMs[b]; });
        std::string text;
        for (size_t i = 0; i < std::min<size_t>(5, order.size()); ++i) {
            const uint32_t t = order[i];
            text += std::format(" t{} {:.3f}(出来事 {:.3f}・ページ {:.3f}・木 {:.3f}・変更 {})", t, run.tickMs[t],
                                run.eventMs[t], run.pageMs[t], run.adjustMs[t], run.trace[t].change);
        }
        std::vector<double> sorted = run.tickMs;
        std::ranges::sort(sorted);
        Log(Channel::Gpu, Level::Info, "  {} 上限 {}: p99 {:.3f} ms・重いティック{}", scene, capacity,
            sorted[sorted.size() * 99 / 100], text);
    }

    std::expected<void, std::string> Scene(Context& context, std::string_view scene) {
        const cc::Schedule schedule = cc::MakeSchedule(scene);
        const CpuRun probe = RunCpu(20000, schedule);  // 上限なしで需要の山
        const uint32_t peak = probe.counters.peakUsed;
        for (const uint32_t capacity : {peak + peak / 4, std::max(1u, peak / 2)}) {
            const CpuRun cpu = RunCpu(capacity, schedule);
            auto gpu = RunGpu(context, capacity, schedule);
            if (!gpu)
                return std::unexpected(gpu.error());

            auto again = RunGpu(context, capacity, schedule);
            if (!again)
                return std::unexpected(again.error());

            const uint32_t mismatch = FirstMismatch(cpu.trace, gpu->trace);
            if (mismatch != 0xFFFFFFFFu)
                Log(Channel::Gpu, Level::Error,
                    "{} 上限 {}: ティック {} で違う(CPU 使用 {} 段 {} 変更 {} / GPU 使用 {} 段 {} 変更 {})", scene,
                    capacity, mismatch, cpu.trace[mismatch].used, cpu.trace[mismatch].steps, cpu.trace[mismatch].change,
                    gpu->trace[mismatch].used, gpu->trace[mismatch].steps, gpu->trace[mismatch].change);
            Expect(mismatch == 0xFFFFFFFFu,
                   std::format("{} 上限 {}: 毎ティックの使用・段数・変更が同じ", scene, capacity));
            CompareCounters(scene, cpu, *gpu);
            Expect(cpu.conserved, std::format("{} 上限 {}: CPU の量がビット単位で合う", scene, capacity));
            Expect(gpu->total == gpu->injected,
                   std::format("{} 上限 {}: GPU の量がビット単位で合う(セル + 帳簿 {} / 入れた量 {})", scene, capacity,
                               gpu->total, gpu->injected));
            Expect(gpu->trace == again->trace && gpu->ledger == again->ledger && gpu->total == again->total,
                   std::format("{} 上限 {}: GPU の 2 回が同じ", scene, capacity));
            Expect(cpu.counters.peakUsed <= capacity, std::format("{} 上限 {}: ページが上限の内", scene, capacity));
            Expect(cpu.counters.cannotCoarsen == 0,
                   std::format("{} 上限 {}: 一番粗い形で足りないティックが無い", scene, capacity));

            // 時間は 2 回目(温まった後)から
            const bool exact = mismatch == 0xFFFFFFFFu && gpu->total == gpu->injected && cpu.ledger == gpu->ledger;
            LogRow(scene, capacity, cpu, *again, exact);
            LogSlowest(scene, capacity, *again);
        }
        return {};
    }

    int Run(std::vector<char*> arguments) {
        std::vector<std::string> only;
        for (size_t i = 1; i + 1 < arguments.size(); ++i) {
            if (std::string_view(arguments[i]) != "--only")
                continue;

            const std::string list = arguments[i + 1];
            size_t start = 0;
            while (start <= list.size()) {
                const size_t comma = std::min(list.find(',', start), list.size());
                only.push_back(list.substr(start, comma - start));
                start = comma + 1;
            }
            arguments.erase(arguments.begin() + static_cast<std::ptrdiff_t>(i),
                            arguments.begin() + static_cast<std::ptrdiff_t>(i) + 2);
            break;
        }

        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_cell_coarsen_bench [--warp] [--queue direct|compute] [--only steady,burst,flicker]");
            return 2;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_coarsen_bench: {}", device.error());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), options->queueType);
        if (!queue)
            return 1;

        auto context = CreateContext(device->Get(), *queue);
        if (!context) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_coarsen_bench: {}", context.error());
            return 1;
        }

        Log(Channel::Gpu, Level::Info,
            "| 場面 | 上限 | 使用の最大 | 取れないティック | 最後に取れなかった | 粗くした段(最大)| 粗く / 戻す | "
            "行き来 | "
            "量と CPU | 1 ティック 中央 / 山(ms)| ページ 中央 / 山 | 制御と木 中央 / 山・出来事の山 | 粗くした / "
            "戻したティックの山 |");
        for (const std::string_view scene : {"steady", "burst", "flicker"}) {
            if (!only.empty() && std::ranges::find(only, scene) == only.end())
                continue;

            if (auto done = Scene(*context, scene); !done) {
                Log(Channel::Gpu, Level::Error, "gpu_cell_coarsen_bench {}: {}", scene, done.error());
                return 1;
            }
        }

        if (failureCount != 0)
            Log(Channel::Gpu, Level::Error, "gpu_cell_coarsen_bench: 確かめ {} 件が合わない", failureCount);
        else
            Log(Channel::Gpu, Level::Info, "gpu_cell_coarsen_bench: OK");

        return failureCount == 0 ? 0 : 1;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
