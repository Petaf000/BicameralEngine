// gpu_world_cell_pages_bench.cpp — T-1566: 器を持つ世界(GpuWorld)が毎ティック回す器の段 11 パスの費用を測る(捨てる測り。ctest に入れない)。
// 11 パス = 押す物質の流れの返す要求(CpsPushFlowQuiet)+ 器の段 8 パス(返す 3・見出し・取る 4)+ C-6 の制御 + 要求を 0 に
// (T-1565・ADR-0607。sim/gpu_world_cell_pages.cpp)。時間は GpuWorld のタイムスタンプ(刻む単位の始め〜器の段の終わり =
// GpuWorld::LastCellPageGpuTicks)と、刻む単位の全体(器の段 + 反応と熱 + 要約)。
// 場面(プールごと。要求はフレームの初めに写す = 法則の段の代わり。押す物質の流れのフィールドを取り、取ったページは中身が 0 なので
// 次のティックの CpsPushFlowQuiet が返す = 毎ティック K ページを返して K ページ取る):
//   器なし   = 器を持たない世界(刻む単位の比べの元)
//   静か     = 器を持つが要求が無い(固定の費用)
//   足りる   = K = プール / 16 を毎ティック取る・容量 プール / 8
//   尽きる   = K = プール / 16 を毎ティック取る・容量 プール / 32(毎ティック K / 2 を断る → C-6 が粗くし、輪が尽きて「もう粗くできない」)
//   全部     = K = プール(全部のページが毎ティック返して取る。上限の見積もり)・容量 プール
// 走らせ方: job.py run -Preset release -Exe gpu_world_cell_pages_bench [-- --pools 10000,65000 --ticks 600 --warm 120]
// 既定の動作・ハッシュは変えない(世界を使うだけ)。浮動小数点は測りの表示だけ(tests は検査の対象の外)。
#include <algorithm>
#include <array>
#include <expected>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/aliases.h"
#include "core/log.h"
#include "core/singleton.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"
#include "reaction_test_table.h"
#include "sim/gpu_world.h"

using namespace bicameral;

namespace {

    // --- 場面 ---
    struct Scene {
        const char* name = "";
        bool cellPages = false;
        uint32_t takeDivisor = 0;      // K = プール / これ(0 = 要求なし)
        uint32_t capacityDivisor = 1;  // 押す物質の流れの容量 = プール / これ
    };

    constexpr std::array<Scene, 5> SCENES = {
        Scene{.name = "器なし"},
        Scene{.name = "静か", .cellPages = true, .takeDivisor = 0, .capacityDivisor = 8},
        Scene{.name = "足りる", .cellPages = true, .takeDivisor = 16, .capacityDivisor = 8},
        Scene{.name = "尽きる", .cellPages = true, .takeDivisor = 16, .capacityDivisor = 32},
        Scene{.name = "全部", .cellPages = true, .takeDivisor = 1, .capacityDivisor = 1},
    };

    struct Arguments {
        std::vector<uint32_t> pools = {10000, 65000};
        uint32_t ticks = 600;
        uint32_t warm = 120;
    };

    // 1 回の走りの結果(ms / ティック)
    struct Result {
        std::vector<double> cellPageMs;
        std::vector<double> tickUnitMs;
        uint32_t shortageTotal = 0;
        uint32_t lastSteps = 0;
        uint32_t cannotTicks = 0;
    };

    void WaitFence(ID3D12Fence* fence, uint64_t value) {
        if (fence->GetCompletedValue() < value)
            static_cast<void>(fence->SetEventOnCompletion(value, nullptr));  // nullptr = 終わるまで待つ
    }

    double Percentile(std::vector<double> values, uint32_t percent) {
        if (values.empty())
            return 0.0;

        rng::sort(values);
        const size_t index = std::min(values.size() - 1, (values.size() * percent) / 100);
        return values[index];
    }

    // 要求を写すリスト(作っておき、毎フレームの世界のリストの前に投げ直す)
    struct RequestCopy {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Resource> upload;
    };

    std::expected<RequestCopy, std::string> MakeRequestCopy(ID3D12Device5* device, D3D12_COMMAND_LIST_TYPE type,
                                                            const sim::GpuWorld& world, uint32_t pool,
                                                            uint32_t takeCount) {
        std::vector<uint32_t> requests(pool, 0u);
        const uint32_t take = 1u << (cell_page::CPS_REQUEST_TAKE_SHIFT + cell_page::CPS_FIELD_PUSH_FLOW);
        for (uint32_t page = 0; page < takeCount; ++page)
            requests[page] = take;

        RequestCopy copy;
        copy.upload = gpu::CreateFilledUpload(device, std::as_bytes(std::span(requests)));
        if (!copy.upload || FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&copy.allocator))) ||
            FAILED(device->CreateCommandList(0, type, copy.allocator.Get(), nullptr, IID_PPV_ARGS(&copy.list))))
            return std::unexpected("要求を写すリストを作れない");

        copy.list->CopyBufferRegion(world.CellPageRequests(), 0, copy.upload.Get(), 0, uint64_t{pool} * 4);
        if (FAILED(copy.list->Close()))
            return std::unexpected("要求を写すリストを閉じられない");

        return copy;
    }

    // 世界を作って warm + ticks ティック回す(1 フレーム = 1 ティック・枠の数だけ遅れて読む = 窓のフレームのループと同じ形)
    std::expected<Result, std::string> RunScene(ID3D12Device5* device, gpu::ImmediateQueue& queue, ID3D12Fence* fence,
                                                uint64_t& fenceValue, double ticksPerMillisecond,
                                                const test::GpuTestOptions& options,
                                                const sim::BakedReactionTable& table, uint32_t pool, const Scene& scene,
                                                const Arguments& arguments) {
        sim::GpuWorldOptions worldOptions;
        worldOptions.listType = options.queueType;
        if (scene.cellPages) {
            worldOptions.cellPages.poolPages = pool;
            worldOptions.cellPages.fieldCapacity[cell_page::CPS_FIELD_PUSH_FLOW] = pool / scene.capacityDivisor;
            worldOptions.coarsen.enabled = true;
        }

        auto created = sim::GpuWorld::Create(device, table, worldOptions);
        if (!created)
            return std::unexpected(created.error());

        sim::GpuWorld& world = **created;
        std::optional<RequestCopy> copy;
        if (scene.takeDivisor > 0) {
            auto made = MakeRequestCopy(device, options.queueType, world, pool, pool / scene.takeDivisor);
            if (!made)
                return std::unexpected(made.error());

            copy = std::move(*made);
        }

        Result result;
        const uint32_t slots = world.FrameSlotCount();
        const uint32_t frames = arguments.warm + arguments.ticks;
        const uint64_t base = fenceValue;
        const auto collect = [&](uint32_t slot, uint32_t frame) {
            const sim::WorldFrameReadback readback = world.ReadFrame(slot);
            if (frame < arguments.warm)
                return;

            for (const sim::WorldTickSummary& summary : readback.summaries) {
                result.shortageTotal += summary.pageShortage;
                result.lastSteps = summary.coarsenSteps;
                result.cannotTicks += summary.coarsenChange == cell_coarsen::CC_CHANGE_CANNOT ? 1u : 0u;
            }

            for (const uint64_t ticks : world.LastCellPageGpuTicks())
                result.cellPageMs.push_back(static_cast<double>(ticks) / ticksPerMillisecond);

            if (readback.unitGpuTicks.size() == world.UnitsPerTick())
                result.tickUnitMs.push_back(static_cast<double>(readback.unitGpuTicks.back()) / ticksPerMillisecond);
        };

        for (uint32_t frame = 0; frame < frames; ++frame) {
            const uint32_t slot = frame % slots;
            if (frame >= slots) {
                WaitFence(fence, base + frame - slots + 1);
                collect(slot, frame - slots);
            }

            const sim::WorldFrameInput input{.firstTick = frame, .unitCount = world.UnitsPerTick()};
            ID3D12CommandList* list = world.RecordFrame(slot, input);
            if (list == nullptr)
                return std::unexpected(std::format("刻み {} のリストを記録できない", frame));

            // 最初のフレームは器を空の像で写すので、要求は 2 つ目のフレームから
            if (copy && frame > 0) {
                ID3D12CommandList* copyList = copy->list.Get();
                queue.Native()->ExecuteCommandLists(1, &copyList);
            }

            queue.Native()->ExecuteCommandLists(1, &list);
            if (FAILED(queue.Native()->Signal(fence, base + frame + 1)))
                return std::unexpected("フェンスを打てない");
        }

        fenceValue = base + frames;
        WaitFence(fence, fenceValue);
        for (uint32_t frame = frames - std::min(frames, slots); frame < frames; ++frame)
            collect(frame % slots, frame);

        return result;
    }

    std::expected<void, std::string> MeasurePool(ID3D12Device5* device, const test::GpuTestOptions& options,
                                                 const sim::BakedReactionTable& table, uint32_t pool,
                                                 const Arguments& arguments) {
        auto queue = gpu::ImmediateQueue::Create(device, options.queueType);
        if (!queue)
            return std::unexpected(queue.error());

        ComPtr<ID3D12Fence> fence;
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return std::unexpected("フェンスを作れない");

        uint64_t frequency = 0;
        if (FAILED(queue->Native()->GetTimestampFrequency(&frequency)))
            return std::unexpected("タイムスタンプの周波数を読めない");

        uint64_t fenceValue = 0;
        for (const Scene& scene : SCENES) {
            auto result = RunScene(device, *queue, fence.Get(), fenceValue, static_cast<double>(frequency) / 1000.0,
                                   options, table, pool, scene, arguments);
            if (!result)
                return std::unexpected(std::format("{}: {}", scene.name, result.error()));

            const uint32_t take = scene.takeDivisor > 0 ? pool / scene.takeDivisor : 0;
            const uint32_t capacity = scene.cellPages ? pool / scene.capacityDivisor : 0;
            Log(Channel::Gpu, Level::Info,
                "| {} | {} | {} | {} | {:.4f} / {:.4f} / {:.4f} | {:.4f} / {:.4f} | {} | {} | {} |", pool, scene.name,
                take, capacity, Percentile(result->cellPageMs, 50), Percentile(result->cellPageMs, 99),
                Percentile(result->cellPageMs, 100), Percentile(result->tickUnitMs, 50),
                Percentile(result->tickUnitMs, 99), result->shortageTotal, result->lastSteps, result->cannotTicks);
        }

        return {};
    }

    std::vector<uint32_t> ParseList(const std::string& text) {
        std::vector<uint32_t> values;
        size_t begin = 0;
        while (begin < text.size()) {
            const size_t end = std::min(text.find(',', begin), text.size());
            values.push_back(static_cast<uint32_t>(std::stoul(text.substr(begin, end - begin))));
            begin = end + 1;
        }

        return values;
    }

    Arguments TakeArguments(std::vector<char*>& arguments) {
        Arguments taken;
        std::vector<char*> rest;
        for (size_t index = 0; index < arguments.size(); ++index) {
            const std::string_view name = arguments[index];
            const bool hasValue = index + 1 < arguments.size();
            if (name == "--pools" && hasValue)
                taken.pools = ParseList(arguments[++index]);
            else if (name == "--ticks" && hasValue)
                taken.ticks = static_cast<uint32_t>(std::stoul(arguments[++index]));
            else if (name == "--warm" && hasValue)
                taken.warm = static_cast<uint32_t>(std::stoul(arguments[++index]));
            else
                rest.push_back(arguments[index]);
        }

        taken.ticks = std::max(taken.ticks, 16u);
        taken.warm = std::max(taken.warm, 8u);  // 枠 4 つより多い
        arguments = rest;
        return taken;
    }

    int Run(std::vector<char*> arguments) {
        const Arguments taken = TakeArguments(arguments);
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_world_cell_pages_bench [--warp] [--queue direct|compute] [--no-gbv] [--pools 10000,65000] "
                "[--ticks 600] [--warm 120]");
            return 2;
        }

        const auto table = sim::BakeReactionTable(sim::MakeCombustionTestTable());
        const auto device = gpu::Device::Create(options->adapter, test::TestDeviceOptions(*options));
        if (!table || !device) {
            Log(Channel::Gpu, Level::Error, "gpu_world_cell_pages_bench: FAILED(表かデバイスを作れない)");
            return 1;
        }

        Log(Channel::Gpu, Level::Info,
            "| プール | 場面 | 取る K / ティック | 容量 | 器の段 ms 中央 / p99 / 最大 | 刻む単位 ms 中央 / p99 | "
            "断った累計 | "
            "最後の段数 | もう粗くできない |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|---|---|");
        for (const uint32_t pool : taken.pools) {
            if (auto measured = MeasurePool(device->Get(), *options, *table, pool, taken); !measured) {
                Log(Channel::Gpu, Level::Error, "gpu_world_cell_pages_bench: FAILED(プール {}: {})", pool,
                    measured.error());
                return 1;
            }
        }

        Log(Channel::Gpu, Level::Info, "gpu_world_cell_pages_bench: OK");
        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
