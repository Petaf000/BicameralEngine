// gpu_world_reference.cpp — 新しい世界 GpuWorld の CPU の参照の 1 刻み(gpu_world.h の StepGpuWorldReference。T-1538)。
//
// GpuWorld の 1 刻み(単位 0 = コマンドを当てる・単位 1 = 刻む)を CPU で同じ順にたどる。世界の長さのコマンドは
// ToGpuWorldBoxCommand で箱のセルの形へ直し、つつく・置くは shaders/sim/gpu_world.hlsl の GwApplyBoxCellCommand と同じ範囲と式
// (common/cell_edit.hlsli の CellEditPokeEnergy・CellEditApplyPlace)、ほかは実験室の箱の ApplyLabCommands。
// 当てた根をつついてから StepNest(LabStepOptions)。D-709: GPU とはビット一致を求めず、許容誤差で比べる(遊びの指標の参照など)。
// 浮動小数点は使わない(engine/src/sim は検査の対象)。
#include <algorithm>
#include <array>
#include <optional>
#include <span>

#include "sim/cell_edit.h"
#include "sim/gpu_world.h"
#include "sim/lab_box.h"
#include "sim/multires_nest_internal.h"

using namespace bicameral::multires;
using namespace bicameral::reaction;

namespace bicameral::sim {

    namespace {

        // 箱のセル (x, y, z)(レベル 0)につつき・置くを当てる(gpu_world.hlsl の GwApplyBoxCell と同じ)。当てたら true
        bool ApplyBoxCell(MultiresNest& nest, const ReactionTableView& table, lab::LabBoxShape shape,
                          std::array<uint32_t, 3> cell, const CellEditPlace* place) {
            const uint32_t slot = lab::LabRootSlot(shape, cell[0] / MR_BLOCK_EDGE, cell[1] / MR_BLOCK_EDGE,
                                                   cell[2] / MR_BLOCK_EDGE);
            const uint32_t local = MrCellIndex(cell[0] % MR_BLOCK_EDGE, cell[1] % MR_BLOCK_EDGE,
                                               cell[2] % MR_BLOCK_EDGE);
            const MrBlock block = nest.blocks[slot];
            if (MrIsUniform(block) || MrIsCoveredCell(block, local))
                return false;

            const RxCell before = nest_detail::LoadCellAt(nest, slot, local);
            RxCell after = before;
            if (place == nullptr) {
                after.energy = before.energy + CellEditPokeEnergy(table, before);
            } else {
                const CellEditPlaced placed = CellEditApplyPlace(table, before, *place);
                if (placed.applied == 0)
                    return false;

                after = placed.cell;
            }

            nest_detail::StoreCellAt(nest, slot, local, after);

            // --- 改造の帳簿(GwApplyBoxCell と同じ。つつきの熱も明示的な湧き出し = 改造の入)---
            AddWorldLedgerCell(nest, WL_REASON_EDIT, WL_DIRECTION_OUT, block.level, before);
            AddWorldLedgerCell(nest, WL_REASON_EDIT, WL_DIRECTION_IN, block.level, after);

            return true;
        }

        // 箱のセルの形のつつく・置く 1 つ(gpu_world.hlsl の GwApplyBoxCellCommand を 1 スレッドで)。当てたセルの根を返す
        uint64_t ApplyBoxCellCommand(MultiresNest& nest, const BakedReactionTable& table, lab::LabBoxShape shape,
                                     const Command& command) {
            const ReactionTableView view = table.View();
            const std::array<uint32_t, 3> boxCells = GpuWorldBoxCells(shape);
            const auto rootBit = [&](uint32_t x, uint32_t y, uint32_t z) {
                return lab::LabRootBit(
                    lab::LabRootSlot(shape, x / MR_BLOCK_EDGE, y / MR_BLOCK_EDGE, z / MR_BLOCK_EDGE));
            };

            // --- つつく: 1 セル ---
            if (command.type == gpuworld::GW_COMMAND_TYPE_POKE_CELL) {
                const std::array<uint32_t, 3> cell = {command.payload[0], command.payload[1], command.payload[2]};
                if (cell[0] >= boxCells[0] || cell[1] >= boxCells[1] || cell[2] >= boxCells[2])
                    return 0;

                return ApplyBoxCell(nest, view, shape, cell, nullptr) ? rootBit(cell[0], cell[1], cell[2]) : 0;
            }

            // --- 置く: 形の範囲を箱の中で切り、(z, y, x) の順(1 つのコマンドの中のセルは互いに読まない = GPU の分け方と同じ結果)---
            const CellEditPlace place = DecodeCellPlaceCommand(command, static_cast<uint32_t>(table.species.size()));
            if (place.valid == 0 || place.x >= boxCells[0] || place.y >= boxCells[1] || place.z >= boxCells[2])
                return 0;

            const auto end = [&](uint32_t center, uint32_t extent, size_t axis) {
                return std::min(CellEditPlaceEnd(center, extent), boxCells.at(axis));
            };
            uint64_t touched = 0;
            for (uint32_t z = CellEditPlaceBegin(place.z, place.extentZ); z < end(place.z, place.extentZ, 2); ++z) {
                for (uint32_t y = CellEditPlaceBegin(place.y, place.extentY); y < end(place.y, place.extentY, 1); ++y) {
                    for (uint32_t x = CellEditPlaceBegin(place.x, place.extentX); x < end(place.x, place.extentX, 0);
                         ++x) {
                        if (CellEditPlaceCovers(place, x, y, z) && ApplyBoxCell(nest, view, shape, {x, y, z}, &place))
                            touched |= rootBit(x, y, z);
                    }
                }
            }

            return touched;
        }

        // common/lab_box.hlsli の Blocks の約束(lab_box.cpp の NestBlocks と同じ)
        struct ReferenceBlocks {
            std::span<const MrBlock> blocks;

            [[nodiscard]] MrBlock Block(uint32_t slot) const { return blocks[slot]; }
        };

        // 当てた根の木の全部の枠をつつく(gpu_world.hlsl の GwPokeRoots と同じ)
        void PokeTouchedRoots(MultiresNest& nest, lab::LabBoxShape shape, uint64_t roots) {
            for (uint32_t root = 0; root < lab::LabRootCount(shape); ++root) {
                if (((roots >> root) & 1) == 0)
                    continue;

                for (uint32_t ordinal = 0; ordinal < lab::LAB_SUBTREE_SLOTS; ++ordinal) {
                    const uint32_t slot = lab::LabSubtreeSlot(ReferenceBlocks{.blocks = nest.blocks}, root, ordinal);
                    if (slot != MR_NO_BLOCK)
                        nest_detail::PokeBlock(nest, slot);
                }
            }
        }

    }  // namespace

    void StepGpuWorldReference(MultiresNest& nest, const BakedReactionTable& table, uint64_t tick,
                               std::span<const Command> commands, const GpuWorldOptions& options) {
        ApplyGpuWorldReferenceCommands(nest, table, commands, options);
        StepGpuWorldReferenceNest(nest, table, tick, options);
    }

    void ApplyGpuWorldReferenceCommands(MultiresNest& nest, const BakedReactionTable& table,
                                        std::span<const Command> commands, const GpuWorldOptions& options) {
        // --- 単位 0: 細かくする印(GpuWorld::RecordRefines と同じ組。T-1557)→ 並びの順に 1 つずつ当てる
        // (gpu_world.hlsl の ApplyWorldCommands。次のコマンドは前のコマンドが書いたセルを読む)---
        if (options.shape.refineBlocks > 0)
            static_cast<void>(ApplyLabRefines(nest, commands, options.shape));

        uint64_t touched = 0;
        for (const Command& command : commands) {
            const std::optional<Command> boxCommand = ToGpuWorldBoxCommand(command, options);
            if (!boxCommand || boxCommand->type == lab::LAB_COMMAND_TYPE_REFINE)
                continue;

            const bool boxCell = boxCommand->type == gpuworld::GW_COMMAND_TYPE_POKE_CELL ||
                                 boxCommand->type == gpuworld::GW_COMMAND_TYPE_PLACE_CELLS;
            if (boxCell)
                touched |= ApplyBoxCellCommand(nest, table, options.shape, *boxCommand);
            else
                ApplyLabCommands(nest, table, std::span(&*boxCommand, 1), options.shape);  // 当てた根は中でつつく
        }

        PokeTouchedRoots(nest, options.shape, touched);
    }

    void StepGpuWorldReferenceNest(MultiresNest& nest, const BakedReactionTable& table, uint64_t tick,
                                   const GpuWorldOptions& options) {
        // --- 単位 1: 刻む(GpuLabBox::RecordTickFromBuffer と同じ選択)---
        StepNest(nest, table, LAB_WORLD_SEED, tick, LabStepOptions(options.shape));
    }

}  // namespace bicameral::sim
