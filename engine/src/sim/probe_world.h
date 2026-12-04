// probe_world.h — 仮の世界(ProbeSim・64³)を世界の口 sim::World の裏に入れる包み(R-1・T-1405・ADR-0547。design-rehome §3)。
//
// 中身は変えない: 包みは ProbeSim を呼ぶだけで、口の型と仮の世界の型を写し替える(下の自由関数。GPU なしで試せる)。
// 窓の試験(window_*)のハッシュ列が変わらないことで、frame_loop を口へ組み替えた所(R-2〜R-5)を確かめる。
// 仮の世界を退かせる時(R-13b・D-513)に、この包みごと消す。
// 口に載らない仮の世界だけの道具(覗き窓〔D-724 で止める〕・トレース・物理の突き合わせ・伝導のグラフのカウンタ)は、
// 移る間だけ Probe() と LastProbeReadback() と SetProbeExtractHook() から使う(面に沿っての印は T-1441 で見る体積の区画へ移した)。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <utility>
#include <vector>

#include "sim/probe_sim.h"
#include "sim/world.h"
#include "sim/world_command.h"

namespace bicameral::sim {

    // 仮の世界のセル 1 辺(0.5 m。物理の格子 = 物理の座標 / 0.5 m・原点は同じ。probe_sim.hlsli の PROBE_PHYSICS_CELL_SHIFT)
    inline constexpr uint32_t PROBE_CELL_SIZE_MM = 500;
    // 置く形の大きさ(半径・半幅。sim::WorldPlace の size*Mm)の上限: これ以下なら仮の世界が大きさで断らない(8 セル。筆のパネルの上限。
    // 口にはまだこの値の欄が無い = T-1442「土台に足りないもの」)
    inline constexpr uint32_t PROBE_MAX_PLACE_SIZE_MM = CELL_EDIT_PLACE_MAX_RADIUS * PROBE_CELL_SIZE_MM;

    // --- 型の写し替え(GPU なしで試せる。tests/world_port_test)---
    [[nodiscard]] WorldTickSummary ToWorldSummary(const ProbeTickHash& hash);
    [[nodiscard]] WorldEvent ToWorldEvent(const ProbeEvent& event);
    [[nodiscard]] WorldFrameReadback ToWorldReadback(const ProbeFrameReadback& readback);
    [[nodiscard]] WorldViewVolume ProbeViewVolume();
    // 表の差し替えの写し替え(storage に並べて、その span を返す)
    [[nodiscard]] std::span<const ProbeTableSwap> ToProbeTableSwaps(std::span<const WorldTableSwap> swaps,
                                                                    std::vector<ProbeTableSwap>& storage);
    // 世界の長さのコマンド(sim/world_command.h の型 16・17)を仮の世界の古い型(1 つつく・4 置く。64³ のセル)へ直す(R-4a・T-1440)。
    // 点は入るセルへ(格子の外は当てないコマンドに)・大きさはセルの数へ丸め・量はセル 1 個の体積を掛ける。ほかの型はそのまま
    // (古い型 1〜4 の再生ファイルもそのまま流れる)
    [[nodiscard]] ProbeCommand ToProbeCommand(const Command& command);
    [[nodiscard]] std::span<const ProbeCommand> ToProbeCommands(std::span<const Command> commands,
                                                                std::vector<ProbeCommand>& storage);
    // 64³ のセル(0.5 m・原点 0)と熱のキャッシュ(1 世代)への問い合わせの答え(T-1529。ProbeWorld と CPU の参照が同じ足し方。T-1537)
    [[nodiscard]] std::vector<uint64_t> AnswerProbeQueries(std::span<const WorldQuery> queries,
                                                           std::span<const reaction::RxCell> cells,
                                                           std::span<const reaction::HcThermalCache> thermal);

    class ProbeWorld final : public World {
    public:
        explicit ProbeWorld(ProbeSim&& sim) : m_sim(std::move(sim)) {}

        // --- 移る間だけ(口に載らない仮の世界の道具)---
        [[nodiscard]] ProbeSim& Probe() { return m_sim; }
        [[nodiscard]] const ProbeSim& Probe() const { return m_sim; }
        // 最後に読んだフレームの仮の世界の読み戻しの全部(伝導のグラフのカウンタ・トレース・放射の置き場)
        [[nodiscard]] const ProbeFrameReadback& LastProbeReadback() const { return m_lastReadback; }
        // 抽出の後に、口のフックより前に呼ぶ仮の世界のフック(世界のセルを読むもの: 覗き窓)。次の記録から効く
        void SetProbeExtractHook(
            std::function<void(ID3D12GraphicsCommandList10* list, const ProbeExtractContext& context)> hook) {
            m_probeExtractHook = std::move(hook);
        }

        // --- World ---
        [[nodiscard]] uint32_t FrameSlotCount() const override { return ProbeSim::FRAME_SLOT_COUNT; }
        [[nodiscard]] uint32_t MaxUnitsPerFrame() const override { return ProbeSim::MAX_UNITS_PER_FRAME; }
        [[nodiscard]] uint32_t UnitsPerTick() const override { return m_sim.UnitsPerTick(); }
        [[nodiscard]] uint64_t NextApplyTick(uint64_t tick, uint32_t unit) const override {
            return ProbeSim::NextApplyTick(tick, unit);
        }
        [[nodiscard]] uint32_t FreeCommandSlots() const override { return m_sim.FreeCommandSlots(); }

        [[nodiscard]] ID3D12CommandList* RecordFrame(uint32_t slot, const WorldFrameInput& input) override;
        [[nodiscard]] WorldFrameReadback ReadFrame(uint32_t slot) override;

        [[nodiscard]] bool CreateSavePoints(ID3D12Device5* device, uint32_t count) override {
            return m_sim.CreateSavePoints(device, count);
        }
        [[nodiscard]] uint32_t SavePointCount() const override { return m_sim.SavePointCount(); }
        [[nodiscard]] uint64_t SavePointTick(uint32_t index) const override { return m_sim.SavePointTick(index); }
        void DiscardSavePointsAfter(uint64_t tick) override { m_sim.DiscardSavePointsAfter(tick); }
        [[nodiscard]] uint64_t SavePointBytes() const override { return m_sim.SavePointBytes(); }

        [[nodiscard]] const BakedReactionTable& Table() const override { return m_sim.Table(); }
        [[nodiscard]] std::expected<void, std::string> CheckTableSwap(const BakedReactionTable& table) const override {
            return m_sim.CheckRegionTableSwap(table);
        }

        // 固い物の印の区画は仮の世界を作った時の値(ProbeSimOptions::viewSolidMark。エディタの時だけ。T-1441)
        [[nodiscard]] WorldViewVolume ViewVolume() const override {
            WorldViewVolume volume = ProbeViewVolume();
            volume.solidMark = m_sim.ViewSolidMark();
            return volume;
        }
        [[nodiscard]] ID3D12Resource* ViewTarget(uint32_t target) const override { return m_sim.Extraction(target); }

    private:
        // 問い合わせ(T-1529): 抽出のフックの中で S(tick) のセルと熱を読み戻しへ写す(抽出の書き先は input.extractionTarget)
        void RecordQueryCopy(ID3D12GraphicsCommandList10* list, uint64_t tick);
        [[nodiscard]] std::vector<uint64_t> AnswerQueries();

        ProbeSim m_sim;
        ProbeFrameReadback m_lastReadback;

        // --- 問い合わせ(T-1529。同時に 1 つ)---
        std::vector<WorldQuery> m_queries;
        uint32_t m_querySlot = WORLD_NO_SAVE_POINT;  // 答えを待っている枠
        ComPtr<ID3D12Resource> m_queryCells;         // 1 世代のセル(読み戻し。最初の問い合わせで作る)
        ComPtr<ID3D12Resource> m_queryThermal;       // 1 世代の熱のキャッシュ

        std::function<void(ID3D12GraphicsCommandList10*, const ProbeExtractContext&)> m_probeExtractHook;
        std::vector<ProbeTableSwap> m_swapStorage;   // RecordFrame の中だけ使う(割り当てを使い回す)
        std::vector<ProbeCommand> m_commandStorage;  // 同じ(世界の長さのコマンドを直した列)
    };

}  // namespace bicameral::sim
