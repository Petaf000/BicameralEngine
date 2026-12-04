// cell_edit.cpp — 置く筆のコマンドを作る・読む(sim/cell_edit.h。T-0222・T-0245・T-1564)。
#include "sim/cell_edit.h"

#include <algorithm>
#include <iterator>

#include "core/aliases.h"

namespace bicameral::sim {

    Command MakeCellPlaceCommand(uint64_t targetTick, uint32_t sequence, const CellEditPlaceShape& shape,
                                 std::span<const SpeciesAmount> contents) {
        Command command{.targetTick = targetTick,
                        .sequence = sequence,
                        .type = static_cast<uint16_t>(WORLD_COMMAND_TYPE_CELL_PLACE),
                        .size = CELL_EDIT_PLACE_PAYLOAD_WORDS * 4};

        // 範囲の外の値は、当てないコマンドになる値にして書く(CellEditDecodePlace が飛ばす)
        const uint32_t mode = shape.replace ? CELL_EDIT_PLACE_MODE_REPLACE : CELL_EDIT_PLACE_MODE_ADD;
        const auto count = static_cast<uint32_t>(contents.size());
        const bool inside = shape.x < CELL_EDIT_GRID_SIZE && shape.y < CELL_EDIT_GRID_SIZE &&
                            shape.z < CELL_EDIT_GRID_SIZE;
        // 形の大きさ 2・3 は 4 ビット(上限を超える値は 0xF にして当てないコマンドに)。格子の外は x = 0xFF
        const uint32_t sizes = (std::min(shape.size2, 0xFu) << 24) | (std::min(shape.size3, 0xFu) << 28);
        command.payload[CELL_EDIT_PLACE_WORD_CENTER] = inside ? shape.x | (shape.y << 8) | (shape.z << 16) | sizes
                                                              : 0xFFu;
        command.payload[CELL_EDIT_PLACE_WORD_SHAPE] = std::min(shape.radius, 0xFFu) | (mode << 8) |
                                                      (std::min(count, 0xFFu) << 16) |
                                                      (std::min(shape.kind, 0xFFu) << 24);
        command.payload[CELL_EDIT_PLACE_WORD_TEMPERATURE] = shape.temperatureMilliKelvin;

        const uint32_t written = std::min(count, CELL_EDIT_PLACE_MAX_SPECIES);
        for (uint32_t i = 0; i < written; ++i) {
            const uint32_t word = CELL_EDIT_PLACE_WORD_ENTRIES + (CELL_EDIT_PLACE_WORDS_PER_ENTRY * i);
            command.payload[word] = contents[i].species;
            command.payload[word + 1] = static_cast<uint32_t>(contents[i].amount);
            command.payload[word + 2] = static_cast<uint32_t>(contents[i].amount >> 32);
        }

        return command;
    }

    CellEditPlace DecodeCellPlaceCommand(const Command& command, uint32_t speciesCount) {
        CellEditPlacePayload payload{};
        rng::copy(command.payload, std::begin(payload.words));

        return CellEditDecodePlace(payload, speciesCount);
    }

}  // namespace bicameral::sim
