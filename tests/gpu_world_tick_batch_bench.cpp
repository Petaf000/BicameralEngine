// gpu_world_tick_batch_bench.cpp — T-1547 (a): 2 ティックを 1 本のリストにまとめた時に減る固定費を測る(捨てる測り。ctest に入れない)。
// 新しい世界の骨組み GpuWorld(sim/gpu_world)を窓のフレームのループと同じ形(枠 4 つ・待たずに投げ・フェンスで枠の数だけ遅れて読む)で回し、
// 1 本のリストに 1 ティック(unitCount = 2)と 2 ティック(unitCount = 4)を比べる。60 fps = 1 フレームに 1 ティック・
// 30 fps = 1 フレームに 2 ティック(D-305・D-656)のシミュのリストの形。
// 数えるもの(1 ティックあたり):
//   GPU の幅   = 最初のリストの始め〜最後のリストの終わり(タイムスタンプ。リストの間の空きを含む = GPU から見た費用)
//   リストの中 = 各リストの始め〜終わりの和(読み戻し・要約の写し・見る体積を含む)
//   単位の和   = 単位ごとの時間の和(当てる + 刻む + 要約。リストの頭と尻の固定の分を含まない)
//   記録の CPU = RecordFrame の時間・壁時計 = 最初の記録〜最後のフェンス
// 見る体積(描画が読む)はフレームごとに書く形と書かない形の両方。中身の法則は今の GpuMultires(反応 + 熱の伝導)のまま。
// 既定の動作・ハッシュは変えない(世界を使うだけ)。
// 走らせ方: job.py run -Preset release -Exe gpu_world_tick_batch_bench [-- --roots 1,4 --ticks 240 --warm 3 --rounds 7]
#include <algorithm>
#include <array>
#include <expected>
#include <format>
#include <span>
#include <string>
#include <vector>

#include "core/aliases.h"
#include "core/log.h"
#include "core/singleton.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu_test_options.h"
#include "reaction_test_table.h"
#include "sim/gpu_world.h"

using namespace bicameral;

namespace {

    // --- 形(1 本のリストのティックの数 × 見る体積を書くか)---
    struct Shape {
        uint32_t ticksPerList = 1;
        bool extract = false;
    };

    constexpr std::array<Shape, 4> SHAPES = {
        Shape{.ticksPerList = 1, .extract = false}, Shape{.ticksPerList = 2, .extract = false},
        Shape{.ticksPerList = 1, .extract = true}, Shape{.ticksPerList = 2, .extract = true}};

    // 1 回の走り(1 ティックあたりの ms)
    struct Sample {
        double spanMs = 0;
        double insideMs = 0;
        double unitMs = 0;
        double recordMs = 0;
        double wallMs = 0;
    };

    struct Arguments {
        std::vector<uint32_t> roots = {1, 4};
        uint32_t ticks = 240;
        uint32_t warm = 3;
        uint32_t rounds = 7;
    };

    void WaitFence(ID3D12Fence* fence, uint64_t value) {
        if (fence->GetCompletedValue() < value)
            static_cast<void>(fence->SetEventOnCompletion(value, nullptr));  // nullptr = 終わるまで待つ
    }

    double MillisecondsSince(chr::steady_clock::time_point start) {
        return chr::duration<double, std::milli>(chr::steady_clock::now() - start).count();
    }

    // 世界を続きのティックから ticks ティック進める(1 本のリストに shape.ticksPerList ティック)
    class Runner {
    public:
        Runner(sim::GpuWorld& world, ID3D12CommandQueue* queue, ID3D12Fence* fence, double ticksPerMillisecond)
            : m_world(world), m_queue(queue), m_fence(fence), m_ticksPerMillisecond(ticksPerMillisecond) {}

        std::expected<Sample, std::string> Run(Shape shape, uint32_t ticks) {
            const uint32_t slots = m_world.FrameSlotCount();
            const uint32_t frames = ticks / shape.ticksPerList;
            const uint64_t base = m_fenceValue;
            m_stamps.assign(frames, {});
            m_units.assign(frames, 0);

            double recordMs = 0;
            const auto wallStart = chr::steady_clock::now();
            for (uint32_t frame = 0; frame < frames; ++frame) {
                const uint32_t slot = frame % slots;
                if (frame >= slots) {
                    WaitFence(m_fence, base + frame - slots + 1);
                    Collect(slot, frame - slots);
                }

                const auto recordStart = chr::steady_clock::now();
                const sim::WorldFrameInput input{.firstTick = m_tick,
                                                 .unitCount = shape.ticksPerList * m_world.UnitsPerTick(),
                                                 .extract = shape.extract,
                                                 .extractionTarget = frame % m_world.ViewVolume().targetCount};
                ID3D12CommandList* list = m_world.RecordFrame(slot, input);
                recordMs += MillisecondsSince(recordStart);
                if (list == nullptr)
                    return std::unexpected(std::format("刻み {} のリストを記録できない", m_tick));

                m_queue->ExecuteCommandLists(1, &list);
                if (FAILED(m_queue->Signal(m_fence, base + frame + 1)))
                    return std::unexpected("フェンスを打てない");

                m_tick += shape.ticksPerList;
            }

            m_fenceValue = base + frames;
            WaitFence(m_fence, m_fenceValue);
            const double wallMs = MillisecondsSince(wallStart);
            for (uint32_t frame = frames - std::min(frames, slots); frame < frames; ++frame)
                Collect(frame % slots, frame);

            return Summarize(ticks, recordMs, wallMs);
        }

    private:
        void Collect(uint32_t slot, uint32_t frame) {
            const sim::WorldFrameReadback readback = m_world.ReadFrame(slot);
            m_stamps[frame] = {readback.gpuBeginTimestamp, readback.gpuEndTimestamp};
            for (const uint64_t ticks : readback.unitGpuTicks)
                m_units[frame] += ticks;
        }

        Sample Summarize(uint32_t ticks, double recordMs, double wallMs) const {
            uint64_t inside = 0;
            uint64_t units = 0;
            for (size_t frame = 0; frame < m_stamps.size(); ++frame) {
                inside += m_stamps[frame][1] - m_stamps[frame][0];
                units += m_units[frame];
            }

            const double perTick = m_ticksPerMillisecond * ticks;
            const uint64_t span = m_stamps.back()[1] - m_stamps.front()[0];
            return {.spanMs = static_cast<double>(span) / perTick,
                    .insideMs = static_cast<double>(inside) / perTick,
                    .unitMs = static_cast<double>(units) / perTick,
                    .recordMs = recordMs / ticks,
                    .wallMs = wallMs / ticks};
        }

        sim::GpuWorld& m_world;
        ID3D12CommandQueue* m_queue = nullptr;
        ID3D12Fence* m_fence = nullptr;
        double m_ticksPerMillisecond = 0;
        uint64_t m_fenceValue = 0;
        uint64_t m_tick = 0;
        std::vector<std::array<uint64_t, 2>> m_stamps;
        std::vector<uint64_t> m_units;
    };

    double Median(std::vector<double> values) {
        rng::sort(values);
        return values.empty() ? 0.0 : values[values.size() / 2];
    }

    Sample MedianOf(const std::vector<Sample>& samples) {
        const auto pick = [&](double Sample::* field) {
            std::vector<double> values;
            for (const Sample& sample : samples)
                values.push_back(sample.*field);
            return Median(values);
        };

        return {.spanMs = pick(&Sample::spanMs),
                .insideMs = pick(&Sample::insideMs),
                .unitMs = pick(&Sample::unitMs),
                .recordMs = pick(&Sample::recordMs),
                .wallMs = pick(&Sample::wallMs)};
    }

    // 箱の根 roots³ の世界で、形ごとに温めの後 rounds 回(形を交互に)走らせて中央値を出す
    std::expected<void, std::string> MeasureBox(ID3D12Device5* device, const test::GpuTestOptions& options,
                                                const sim::BakedReactionTable& table, uint32_t roots,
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

        sim::GpuWorldOptions worldOptions;
        worldOptions.listType = options.queueType;
        worldOptions.shape = {.rootsX = roots, .rootsY = roots, .rootsZ = roots, .refineBlocks = 0};
        auto created = sim::GpuWorld::Create(device, table, worldOptions);
        if (!created)
            return std::unexpected(created.error());

        Runner runner(**created, queue->Native(), fence.Get(), static_cast<double>(frequency) / 1000.0);
        std::array<std::vector<Sample>, SHAPES.size()> samples;
        for (uint32_t round = 0; round < arguments.warm + arguments.rounds; ++round) {
            for (size_t index = 0; index < SHAPES.size(); ++index) {
                auto sample = runner.Run(SHAPES[index], arguments.ticks);
                if (!sample)
                    return std::unexpected(sample.error());

                if (round >= arguments.warm)
                    samples[index].push_back(*sample);
            }
        }

        // --- 表: 形ごとの中央値と、2 ティックをまとめた時の 1 ティックあたりの減り ---
        const uint32_t cells = roots * roots * roots * 512;
        std::array<Sample, SHAPES.size()> medians;
        for (size_t index = 0; index < SHAPES.size(); ++index) {
            medians[index] = MedianOf(samples[index]);
            const Sample& m = medians[index];
            Log(Channel::Gpu, Level::Info, "| 根 {}³ | {} | {} | {} | {:.4f} | {:.4f} | {:.4f} | {:.4f} | {:.4f} |",
                roots, cells, SHAPES[index].ticksPerList, SHAPES[index].extract ? "書く" : "書かない", m.spanMs,
                m.insideMs, m.unitMs, m.recordMs, m.wallMs);
        }

        for (size_t index = 0; index + 1 < SHAPES.size(); index += 2) {
            const Sample& one = medians[index];
            const Sample& two = medians[index + 1];
            Log(Channel::Gpu, Level::Info,
                "根 {}³ 見る体積 {}: 2 ティックを 1 本にまとめた減り(1 ティックあたり)GPU の幅 {:.4f} ms・リストの中 "
                "{:.4f} "
                "ms・単位の和 {:.4f} ms・記録の CPU {:.4f} ms・壁時計 {:.4f} ms(温め {} 回の後 {} 回の中央値)",
                roots, SHAPES[index].extract ? "書く" : "書かない", one.spanMs - two.spanMs,
                one.insideMs - two.insideMs, one.unitMs - two.unitMs, one.recordMs - two.recordMs,
                one.wallMs - two.wallMs, arguments.warm, arguments.rounds);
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
            if (name == "--roots" && hasValue)
                taken.roots = ParseList(arguments[++index]);
            else if (name == "--ticks" && hasValue)
                taken.ticks = static_cast<uint32_t>(std::stoul(arguments[++index]));
            else if (name == "--warm" && hasValue)
                taken.warm = static_cast<uint32_t>(std::stoul(arguments[++index]));
            else if (name == "--rounds" && hasValue)
                taken.rounds = static_cast<uint32_t>(std::stoul(arguments[++index]));
            else
                rest.push_back(arguments[index]);
        }

        taken.ticks = std::max(taken.ticks - (taken.ticks % 2), 16u);  // 2 ティックの形で割り切れる・枠 4 つより多い
        arguments = rest;
        return taken;
    }

    int Run(std::vector<char*> arguments) {
        const Arguments taken = TakeArguments(arguments);
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_world_tick_batch_bench [--warp] [--queue direct|compute] [--no-gbv] [--roots 1,4] "
                "[--ticks 240] [--warm 3] [--rounds 7]");
            return 2;
        }

        const auto table = sim::BakeReactionTable(sim::MakeCombustionTestTable());
        const auto device = gpu::Device::Create(options->adapter, test::TestDeviceOptions(*options));
        if (!table || !device) {
            Log(Channel::Gpu, Level::Error, "gpu_world_tick_batch_bench: FAILED(表かデバイスを作れない)");
            return 1;
        }

        Log(Channel::Gpu, Level::Info,
            "| 箱 | セル | ティック / リスト | 見る体積 | GPU の幅 ms / ティック | リストの中 ms | 単位の和 ms | "
            "記録の CPU ms | "
            "壁時計 ms |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|---|---|");
        for (const uint32_t roots : taken.roots) {
            if (auto measured = MeasureBox(device->Get(), *options, *table, roots, taken); !measured) {
                Log(Channel::Gpu, Level::Error, "gpu_world_tick_batch_bench: FAILED(根 {}³: {})", roots,
                    measured.error());
                return 1;
            }
        }

        Log(Channel::Gpu, Level::Info, "gpu_world_tick_batch_bench: OK");
        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
