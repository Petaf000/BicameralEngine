// gpu_world_copy_test.cpp — スナップショットの早送り(sim/world_copy。T-0412・ADR-0198・T-1529)を新しい世界(GpuWorld)で。
//
// 確かめること(実験室の箱 8³ + 試験の燃焼の表。空気で満たし、真ん中に木 8 セル、刻み IGNITE_TICK に 1 セルへ火。gpu_world_test と同じ場面):
//   - 基準: 世界 1 つだけを TICKS 刻み流した、刻みごとの要約と、SAMPLE_INTERVAL ごとの問い合わせの答え
//   - 写しを取りながら: 別の本物を FORK_TICK まで流し、その境界の写しに同じコマンドを当てて TICKS まで早送りする
//     (早送りは本物のフレームの後ろに同じキューで。1 回に COPY_TICKS_PER_FRAME 刻み)
//       1. 本物の要約が基準と S(1)〜S(TICKS) で全部同じ(写しは本物を変えない。D-403)
//       2. 写しの要約が基準と S(FORK_TICK + 1)〜S(TICKS) で全部同じ(写し = 本物・同じ機械。D-709・design-rehome §4)
//       3. 写しの問い合わせの答えが、基準が同じ刻みに問うた答えと同じ。答えの形: 最高温度は室温以上・体積は 0.5 m のセルの倍数・
//          木のある箱の中のセルロースは世界全体と同じ(セルロースは流れない)
//   - 同じ写しを使い直す: 本物の刻み TICKS から 2 回、コマンドなしで条件「最高温度が閾値未満」まで → 2 回の止まった刻みと要約が同じ
//   - 重さの集め方(T-0413): 写しの全部の刻みに GPU の時間があり、活性のブロック数が基準の同じ刻みと同じ
//   - シェーダーの assert と debug layer のエラーが 0 件
// 前の形(仮の世界 + 積み木 + CPU リファレンス)は D-709 で CPU とのビット一致を捨て、仮の世界を退かせる(R-13)ので新しい世界で書き直した。
// 引数: gpu_test_options.h(--warp・--queue・--no-gbv)
#include <algorithm>
#include <array>
#include <expected>
#include <format>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/singleton.h"
#include "gpu/device.h"
#include "gpu/queue.h"
#include "gpu_test_options.h"
#include "reaction_test_table.h"
#include "sim/gpu_world.h"
#include "sim/lab_box.h"
#include "sim/world_copy.h"

using namespace bicameral;

namespace {

    constexpr uint64_t TICKS = 80;
    constexpr uint64_t FORK_TICK = 20;
    constexpr uint32_t TICKS_PER_FRAME = 4;
    constexpr uint64_t COPY_TICKS_PER_FRAME = 6;
    constexpr uint32_t SAMPLE_INTERVAL = 20;  // 基準のフレームの境界(4 の倍数)に揃える
    constexpr uint64_t IGNITE_TICK = 6;
    constexpr uint32_t ROOM_MILLIKELVIN = 300000;
    constexpr uint32_t IGNITE_MILLIKELVIN = 1500000;
    constexpr uint32_t HOT_MILLIKELVIN = 600000;
    constexpr uint64_t CELL_VOLUME_MM3 = uint64_t{500} * 500 * 500;
    constexpr uint64_t REUSE_LIMIT = 400;
    constexpr sim::LabCellPosition IGNITE_CELL = {.x = 3, .y = 3, .z = 3};

    struct Scene {
        std::vector<sim::Command> commands;
        std::vector<sim::WorldQuery> questions;
        sim::GpuWorldOptions options;
    };

    std::expected<Scene, std::string> MakeScene(const sim::BakedReactionTable& table) {
        const uint32_t oxygen = table.SpeciesId("oxygen");
        const uint32_t nitrogen = table.SpeciesId("nitrogen");
        const uint32_t cellulose = table.SpeciesId("cellulose");
        const std::vector<sim::LabMaterial> materials = sim::MakeLabMaterials(table);
        const auto wood = std::ranges::find_if(materials, [](const sim::LabMaterial& m) { return m.name == "木"; });
        if (wood == materials.end())
            return std::unexpected("木の材料が無い");

        Scene scene;
        const std::array<sim::SpeciesAmount, 2> atmosphere = {
            sim::SpeciesAmount{.species = oxygen, .amount = sim::LabGasMicromoles(60000, ROOM_MILLIKELVIN)},
            sim::SpeciesAmount{.species = nitrogen, .amount = sim::LabGasMicromoles(140000, ROOM_MILLIKELVIN)}};
        uint32_t sequence = 0;
        scene.commands.push_back(
            sim::MakeLabFillRegionCommand(0, sequence++, sim::LabWholeBox(), atmosphere, ROOM_MILLIKELVIN));
        for (uint32_t i = 0; i < 8; ++i) {
            const sim::LabCellPosition cell{.x = 3 + (i & 1u), .y = 3 + ((i >> 1) & 1u), .z = 3 + (i >> 2)};
            scene.commands.push_back(sim::MakeLabFillCommand(0, sequence++, cell, wood->contents, ROOM_MILLIKELVIN));
        }

        scene.commands.push_back(
            sim::MakeLabTemperatureCommand(IGNITE_TICK, sequence++, IGNITE_CELL, IGNITE_MILLIKELVIN));

        // 問い: 最高温度・HOT 以上の体積・世界全体のセルロース・木のある箱(セル 3〜4 = 1500〜2500 mm)のセルロース
        const sim::WorldQueryBox woodBox{.wholeWorld = false,
                                         .minMm = {.x = 1500, .y = 1500, .z = 1500},
                                         .maxMm = {.x = 2500, .y = 2500, .z = 2500}};
        scene.questions = {{.kind = sim::WorldQueryKind::MaxTemperature},
                           {.kind = sim::WorldQueryKind::VolumeAtOrAbove, .temperatureMilliKelvin = HOT_MILLIKELVIN},
                           {.kind = sim::WorldQueryKind::SpeciesAmount, .species = cellulose},
                           {.kind = sim::WorldQueryKind::SpeciesAmount, .box = woodBox, .species = cellulose}};
        scene.options.viewSpecies = {oxygen, cellulose, nitrogen};

        return scene;
    }

    std::vector<sim::Command> CommandsFrom(const Scene& scene, uint64_t tick) {
        std::vector<sim::Command> kept;
        std::ranges::copy_if(scene.commands, std::back_inserter(kept),
                             [&](const sim::Command& command) { return command.targetTick >= tick; });
        return kept;
    }

    // 本物を 1 フレームずつ流して待つ(枠 0 だけ。写しと同じキュー)
    struct Real {
        gpu::Queue* queue = nullptr;
        std::unique_ptr<sim::GpuWorld> world;
        uint64_t tick = 0;
        std::vector<sim::WorldTickSummary> summaries;
        std::map<uint64_t, std::vector<uint64_t>> answers;  // 問うた刻み → 答え
        uint32_t assertCount = 0;

        std::expected<void, std::string> Step(const Scene& scene, uint32_t ticks, bool ask) {
            const std::vector<sim::Command>
                commands = tick == 0 ? scene.commands
                                     : std::vector<sim::Command>{};  // 全部を最初のフレームで(リングで待つ)
            const sim::WorldFrameInput input{.firstTick = tick,
                                             .unitCount = ticks * world->UnitsPerTick(),
                                             .commands = commands,
                                             .queries = ask ? std::span<const sim::WorldQuery>(scene.questions)
                                                            : std::span<const sim::WorldQuery>{}};
            ID3D12CommandList* list = world->RecordFrame(0, input);
            if (list == nullptr || !queue->WaitCpu(queue->Submit(list)))
                return std::unexpected(std::format("本物の刻み {} のフレームを流せない", tick));

            const sim::WorldFrameReadback readback = world->ReadFrame(0);
            summaries.insert(summaries.end(), readback.summaries.begin(), readback.summaries.end());
            assertCount += readback.debugAssertCount;
            tick += ticks;
            if (ask)
                answers[tick] = readback.queryAnswers;

            return {};
        }

        std::expected<void, std::string> RunTo(const Scene& scene, uint64_t end) {
            while (tick < end) {
                const auto ticks = static_cast<uint32_t>(std::min<uint64_t>(TICKS_PER_FRAME, end - tick));
                const bool ask = (tick + ticks) % SAMPLE_INTERVAL == 0;
                if (auto stepped = Step(scene, ticks, ask); !stepped)
                    return stepped;
            }

            return {};
        }
    };

    std::expected<Real, std::string> MakeReal(ID3D12Device5* device, gpu::Queue& queue, const Scene& scene,
                                              const sim::BakedReactionTable& table) {
        auto world = sim::GpuWorld::Create(device, table, scene.options);
        if (!world)
            return std::unexpected(world.error());

        return Real{.queue = &queue, .world = std::move(*world)};
    }

    // 写しのリストを投げて待ち、Complete まで
    bool Run(gpu::Queue& queue, sim::WorldCopy& copy, const std::vector<ID3D12CommandList*>& lists) {
        if (lists.empty())
            return false;

        const bool ran = queue.WaitCpu(queue.Submit(lists));
        copy.Complete();

        return ran;
    }

    // 要約の列が基準の刻み from + 1 からと同じか
    std::expected<void, std::string> SameAs(const std::vector<sim::WorldTickSummary>& base,
                                            const std::vector<sim::WorldTickSummary>& summaries, uint64_t from,
                                            const char* label) {
        const auto expected = std::span(base).subspan(from, std::min(summaries.size(), base.size() - from));
        if (summaries.size() != expected.size() || !std::ranges::equal(expected, summaries)) {
            return std::unexpected(
                std::format("{}: 基準と違う({} 刻み・期待 {} 刻み)", label, summaries.size(), base.size() - from));
        }

        return {};
    }

    std::expected<void, std::string> CheckAnswerShape(const std::vector<uint64_t>& answers, uint64_t tick) {
        if (answers.size() != 4)
            return std::unexpected(std::format("刻み {} の答えが {} 個", tick, answers.size()));

        if (answers[0] < ROOM_MILLIKELVIN - 1000 || answers[1] % CELL_VOLUME_MM3 != 0 || answers[2] != answers[3]) {
            return std::unexpected(
                std::format("刻み {} の答えの形がおかしい(最高 {} mK・体積 {} mm³・セルロース {} / 箱 {})", tick,
                            answers[0], answers[1], answers[2], answers[3]));
        }

        return {};
    }

    std::expected<void, std::string> RunTest(ID3D12Device5* device, const sim::BakedReactionTable& table) {
        auto scene = MakeScene(table);
        auto created = gpu::Queue::Create(device, D3D12_COMMAND_LIST_TYPE_COMPUTE, L"gpu_world_copy_test");
        if (!scene || !created)
            return std::unexpected("場面かキューを作れない");

        gpu::Queue& queue = *created;

        // --- 基準 ---
        auto base = MakeReal(device, queue, *scene, table);
        if (!base)
            return std::unexpected(base.error());

        if (auto ran = base->RunTo(*scene, TICKS); !ran)
            return ran;

        for (const auto& [tick, answers] : base->answers) {
            if (auto shape = CheckAnswerShape(answers, tick); !shape)
                return shape;
        }

        // --- 本物と写し ---
        auto real = MakeReal(device, queue, *scene, table);
        auto copyWorld = sim::GpuWorld::Create(device, table, scene->options);
        if (!real || !copyWorld)
            return std::unexpected("本物か写しの世界を作れない");

        sim::WorldCopy copy = sim::WorldCopy::Create(std::move(*copyWorld), 0);
        if (!Run(queue, copy, copy.RecordInitialization()))
            return std::unexpected("写しを初期化できない");

        if (auto ran = real->RunTo(*scene, FORK_TICK); !ran)
            return ran;

        auto copyAnswers = std::make_shared<std::map<uint64_t, std::vector<uint64_t>>>();
        sim::WorldCopyQuery query{.maxTicks = TICKS - FORK_TICK,
                                  .sampleIntervalTicks = SAMPLE_INTERVAL,
                                  .commands = CommandsFrom(*scene, FORK_TICK),
                                  .questions = scene->questions,
                                  .until = [copyAnswers](const sim::WorldCopySample& sample) {
                                      if (!sample.answers.empty())
                                          (*copyAnswers)[sample.tick].assign(sample.answers.begin(),
                                                                             sample.answers.end());
                                      return false;
                                  }};
        if (!Run(queue, copy, copy.RecordStart(*real->world, FORK_TICK, std::move(query))))
            return std::unexpected("写しを取れない");

        // 本物のフレームと写しの早送りを交互に(同じキュー)
        while (!copy.Finished() || real->tick < TICKS) {
            if (real->tick < TICKS) {
                if (auto ran = real->RunTo(*scene, std::min<uint64_t>(real->tick + TICKS_PER_FRAME, TICKS)); !ran)
                    return ran;
            }

            if (!copy.Finished() && !Run(queue, copy, copy.RecordNext(COPY_TICKS_PER_FRAME)))
                return std::unexpected(std::format("写しを早送りできない(刻み {})", copy.Tick()));
        }

        const sim::WorldCopyResult& result = copy.Result();
        if (result.failed || result.endTick != TICKS)
            return std::unexpected(std::format("写しが終わらない(失敗 {}・刻み {})", result.failed, result.endTick));

        if (auto same = SameAs(base->summaries, real->summaries, 0, "写された本物"); !same)
            return same;

        if (auto same = SameAs(base->summaries, result.summaries, FORK_TICK, "写し"); !same)
            return same;

        // --- 問い合わせ: 写しが問うた刻み(20・40・60・80)の答えが基準と同じ ---
        if (copyAnswers->size() != 4)
            return std::unexpected(std::format("写しが問うた刻みが {} 個", copyAnswers->size()));

        for (const auto& [tick, answers] : *copyAnswers) {
            const auto found = base->answers.find(tick);
            if (found == base->answers.end() || found->second != answers)
                return std::unexpected(std::format("刻み {} の写しの答えが基準と違う", tick));
        }

        // --- 重さの集め方: 全部の刻みに GPU の時間・活性のブロック数は基準と同じ ---
        const bool allTimed = std::ranges::all_of(result.tickGpuTimestampTicks, [](uint64_t t) { return t > 0; });
        if (!allTimed || result.tickGpuTimestampTicks.size() != result.summaries.size())
            return std::unexpected("写しの刻みに GPU の時間が無いものがある");

        // --- 同じ写しを使い直す: 本物の刻み TICKS から 2 回、最高温度が HOT 未満まで ---
        std::array<sim::WorldCopyResult, 2> reuses;
        for (sim::WorldCopyResult& reuse : reuses) {
            sim::WorldCopyQuery cool{.maxTicks = REUSE_LIMIT,
                                     .sampleIntervalTicks = SAMPLE_INTERVAL,
                                     .questions = {{.kind = sim::WorldQueryKind::MaxTemperature}},
                                     .until = [](const sim::WorldCopySample& sample) {
                                         return !sample.answers.empty() && sample.answers[0] < HOT_MILLIKELVIN;
                                     }};
            if (!Run(queue, copy, copy.RecordStart(*real->world, TICKS, std::move(cool))))
                return std::unexpected("写しを取り直せない");

            for (uint32_t frame = 0; frame < 1000 && !copy.Finished(); ++frame) {
                if (!Run(queue, copy, copy.RecordNext(SAMPLE_INTERVAL)))
                    return std::unexpected("使い直した写しを早送りできない");
            }

            reuse = copy.Result();
        }

        if (reuses[0].failed || reuses[0].endTick != reuses[1].endTick || reuses[0].summaries != reuses[1].summaries)
            return std::unexpected(
                std::format("使い直した写しの 2 回が違う(止まった刻み {} / {})", reuses[0].endTick, reuses[1].endTick));

        const uint32_t asserts = base->assertCount + real->assertCount + result.debugAssertCount;
        if (asserts != 0)
            return std::unexpected(std::format("シェーダーの assert {} 件", asserts));

        uint64_t gpuTicks = 0;
        for (const uint64_t t : result.tickGpuTimestampTicks)
            gpuTicks += t;

        Log(Channel::Gpu, Level::Info,
            "gpu_world_copy_test: 写し = 本物(刻み {} → {})・答え 4 刻み同じ・使い直し 2 回とも刻み {} で{}。"
            "早送りの 1 刻みの GPU 時間 {} タイムスタンプ刻み・最後の答え(最高 {} mK・{} 以上の体積 {} mm³・セルロース "
            "{} µmol)",
            FORK_TICK, TICKS, reuses[0].endTick, reuses[0].reached ? "条件に着いた" : "上限",
            gpuTicks / std::max<uint64_t>(1, result.tickGpuTimestampTicks.size()), copyAnswers->rbegin()->second[0],
            HOT_MILLIKELVIN, copyAnswers->rbegin()->second[1], copyAnswers->rbegin()->second[2]);

        return {};
    }

}  // namespace

int main(int argc, char** argv) {
    std::vector<char*> arguments(argv, argv + argc);
    const std::optional<test::GpuTestOptions> options = test::ParseGpuTestOptions(std::span(arguments));
    const auto table = sim::BakeReactionTable(sim::MakeCombustionTestTable());
    if (!options || !table) {
        Log(Channel::Sim, Level::Error, "使い方: gpu_world_copy_test [--warp] [--no-gbv]");
        SingletonFinalizer::Finalize();

        return 2;
    }

    auto device = gpu::Device::Create(options->adapter, test::TestDeviceOptions(*options));
    if (!device) {
        Log(Channel::Gpu, Level::Error, "{}", device.error());
        SingletonFinalizer::Finalize();

        return 1;
    }

    const auto result = RunTest(device->Get(), *table);
    if (!result)
        Log(Channel::Gpu, Level::Error, "gpu_world_copy_test: FAILED({})", result.error());

    const bool passed = result.has_value() && test::PassesValidation(*device, "gpu_world_copy_test");
    if (passed)
        Log(Channel::Gpu, Level::Info, "gpu_world_copy_test: OK");

    SingletonFinalizer::Finalize();

    return passed ? 0 : 1;
}
