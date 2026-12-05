// new_world_reference.h — 新しい世界(sim::GpuWorld)の CPU の参照(StepGpuWorldReference。T-1538)で場面を進める試験の部品(T-1588・R-13a-4)。
// 世界に依らない機能の CPU の試験(表のパッケージ・再生ファイルの表・ブランクの世界)を、仮の世界の ProbeReference からこれへ載せ替えた。
//
// 箱: 窓の --new-world と同じ形(frame/frame_loop の NewWorldOptions: 根 4 × 4 × 4 = 32³ セル・世界のセル 16 から・
//   表の世界の組み立て〔world_cells〕を読む)。世界のセルは 0.5 m(仮の世界の格子と同じ)なので、仮の世界のセル (x, y, z) の場面は
//   WorldCellCenter の mm で同じ場所に書ける(箱の外 = 世界のセル 16〜47 の外のコマンドは当たらない)。
// 1 刻み(GpuWorld の単位 0 + 単位 1 と同じ順): 表の差し替えの印(WORLD_COMMAND_TYPE_TABLE)があれば表を替え、物質の一覧が
//   変わる表なら箱の全部のセルを名前で付け替える(RemapLabBox = GpuWorld::RecordTableChange の CPU の参照)→ その刻みの
//   ほかのコマンドを (targetTick, sequence) の順に当てて刻む(StepGpuWorldReference)。
// 状態の要約は GpuWorld の刻みの要約と同じ関数(SummarizeGpuWorldNest。stateHash = WorldTickSummary::cellHash の作り)。
// 浮動小数点は使わない。
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

#include "common/world_command.hlsli"
#include "sim/gpu_world.h"
#include "sim/lab_box.h"
#include "sim/species_remap.h"
#include "sim/world_command.h"

namespace bicameral::sim {

    // --- 窓の --new-world と同じ箱(frame_loop の NEW_WORLD_*)---
    inline constexpr uint32_t NEW_WORLD_REFERENCE_ROOTS_PER_AXIS = 4;
    inline constexpr uint32_t NEW_WORLD_REFERENCE_BOX_ORIGIN_CELLS = 16;

    [[nodiscard]] inline GpuWorldOptions NewWorldReferenceOptions() {
        return {.shape = {.rootsX = NEW_WORLD_REFERENCE_ROOTS_PER_AXIS,
                          .rootsY = NEW_WORLD_REFERENCE_ROOTS_PER_AXIS,
                          .rootsZ = NEW_WORLD_REFERENCE_ROOTS_PER_AXIS,
                          .refineBlocks = 0},
                .start = GpuWorldStart::Layout,
                .boxOriginCells = {NEW_WORLD_REFERENCE_BOX_ORIGIN_CELLS, NEW_WORLD_REFERENCE_BOX_ORIGIN_CELLS,
                                   NEW_WORLD_REFERENCE_BOX_ORIGIN_CELLS}};
    }

    // 世界のセル (x, y, z)(0.5 m)の中心の mm
    [[nodiscard]] inline WorldPointMm WorldCellCenter(uint32_t x, uint32_t y, uint32_t z) {
        const auto center = [](uint32_t cell) {
            return (int64_t{cell} * GpuWorld::CELL_SIZE_MM) + (GpuWorld::CELL_SIZE_MM / 2);
        };

        return {.x = center(x), .y = center(y), .z = center(z)};
    }

    class NewWorldReference {
    public:
        // table は呼び手が持ち続ける(差し替えた表も同じ)
        explicit NewWorldReference(const BakedReactionTable& table,
                                   GpuWorldOptions options = NewWorldReferenceOptions())
            : m_table(&table), m_options(options), m_nest(MakeGpuWorldNest(table, options)) {}

        // 刻み tick を進める: commands は全部の刻みの分でよい((targetTick, sequence) の昇順。この刻みの分だけ当てる)。
        // newTable があれば刻みの始め(コマンドの前)にその表へ替える。物質を名前で付け替えられなければ偽(表は替えない)
        bool Advance(uint64_t tick, std::span<const Command> commands, const BakedReactionTable* newTable = nullptr) {
            bool swapped = true;
            if (newTable != nullptr)
                swapped = SwapTable(*newTable);

            std::vector<Command> now;
            for (const Command& command : commands) {
                if (command.targetTick == tick && command.type != WORLD_COMMAND_TYPE_TABLE)
                    now.push_back(command);
            }

            StepGpuWorldReference(m_nest, *m_table, tick, now, m_options);

            return swapped;
        }

        // 今の状態の要約(GpuWorld の刻みの要約と同じ関数)
        [[nodiscard]] std::expected<GpuWorldNestSummary, std::string> Summary() const {
            return SummarizeGpuWorldNest(m_nest, *m_table);
        }

        // 箱のセルへの問い合わせ(GpuWorld の問い合わせと同じ関数)
        [[nodiscard]] std::vector<uint64_t> Answer(std::span<const WorldQuery> queries) const {
            return AnswerGpuWorldQueries(m_nest, *m_table, m_options, queries);
        }

        // 箱の世界全体の物質 species の量の和(µmol。今の表の ID)
        [[nodiscard]] uint64_t SpeciesAmount(uint32_t species) const {
            const std::array<WorldQuery, 1> query = {
                WorldQuery{.kind = WorldQueryKind::SpeciesAmount, .species = species}};

            return Answer(query)[0];
        }

        // 箱の全部のセル(レベル 0。x が最も速く回る順 = lab::LabCellIndex の並び)
        [[nodiscard]] std::vector<reaction::RxCell> Cells() const {
            const std::array<uint32_t, 3> box = GpuWorldBoxCells(m_options.shape);
            std::vector<reaction::RxCell> cells;
            cells.reserve(static_cast<size_t>(box[0]) * box[1] * box[2]);
            for (uint32_t z = 0; z < box[2]; ++z) {
                for (uint32_t y = 0; y < box[1]; ++y) {
                    for (uint32_t x = 0; x < box[0]; ++x)
                        cells.push_back(LabBoxCell(m_nest, lab::LabCellIndex(x, y, z), m_options.shape));
                }
            }

            return cells;
        }

        // 最後に物質の一覧が変わる表へ替えた時の付け替えの報告(替えていなければ空)
        [[nodiscard]] const SpeciesRemapReport& LastRemapReport() const { return m_lastRemapReport; }

        [[nodiscard]] const BakedReactionTable& Table() const { return *m_table; }
        [[nodiscard]] const MultiresNest& Nest() const { return m_nest; }
        [[nodiscard]] const GpuWorldOptions& Options() const { return m_options; }

    private:
        bool SwapTable(const BakedReactionTable& next) {
            if (next.speciesNames != m_table->speciesNames) {
                const auto remap = BuildSpeciesRemap(*m_table, next);
                if (!remap)
                    return false;

                if (!remap->identity)
                    m_lastRemapReport = RemapLabBox(m_nest, *remap, next);
            }

            m_table = &next;

            return true;
        }

        const BakedReactionTable* m_table;
        GpuWorldOptions m_options;
        MultiresNest m_nest;
        SpeciesRemapReport m_lastRemapReport;
    };

}  // namespace bicameral::sim
