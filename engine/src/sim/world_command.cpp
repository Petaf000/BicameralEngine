// world_command.cpp — 世界の長さで書くコマンド(R-4a・T-1440。world_command.h)

#include "sim/world_command.h"

#include <algorithm>
#include <limits>

#include "common/world_command.hlsli"
#include "sim/species_remap.h"

namespace bicameral::sim {
    namespace {
        // --- payload の形(sim/command.h の 48 バイト = 12 語)---
        // つつく: [0..2] 点 x・y・z(int32 の mm)
        // 置く:   [0..2] 中心 x・y・z(int32 の mm)
        //         [3] 大きさ 1 | 大きさ 2 << 16(mm。16 bit)
        //         [4] 大きさ 3(mm。16 bit)| 形 << 16(4 bit)| 足す << 20(1 bit)| 軸 << 21(2 bit)| 材料の数 << 24(8 bit)
        //         [5] 温度(mK)
        //         [6..11] 材料 × 3: [物質 ID(16 bit)| 量の下位 16 bit << 16][量の上位 32 bit](µmol/m³。48 bit)
        constexpr uint32_t PLACE_WORD_SIZES = 3;
        constexpr uint32_t PLACE_WORD_FLAGS = 4;
        constexpr uint32_t PLACE_WORD_TEMPERATURE = 5;
        constexpr uint32_t PLACE_WORD_ENTRIES = 6;
        constexpr uint32_t PLACE_WORDS_PER_ENTRY = 2;
        constexpr uint64_t MM_PER_CUBIC_METER = 1'000'000'000;

        uint32_t ClampMm(int64_t value) {
            const int64_t clamped = std::clamp<int64_t>(value, std::numeric_limits<int32_t>::min(),
                                                        std::numeric_limits<int32_t>::max());
            return static_cast<uint32_t>(static_cast<int32_t>(clamped));
        }

        int64_t ReadMm(uint32_t word) {
            return static_cast<int32_t>(word);
        }

        void WritePoint(Command& command, const WorldPointMm& point) {
            command.payload[0] = ClampMm(point.x);
            command.payload[1] = ClampMm(point.y);
            command.payload[2] = ClampMm(point.z);
        }

        WorldPointMm ReadPoint(const Command& command) {
            return {.x = ReadMm(command.payload[0]), .y = ReadMm(command.payload[1]), .z = ReadMm(command.payload[2])};
        }

        void WriteEntry(Command& command, uint32_t index, const WorldPlaceAmount& amount) {
            const uint32_t word = PLACE_WORD_ENTRIES + (PLACE_WORDS_PER_ENTRY * index);
            const uint64_t density = std::min(amount.micromolesPerCubicMeter, WORLD_PLACE_MAX_DENSITY);
            const uint32_t species = std::min(amount.species, 0xFFFFu);
            command.payload[word] = species | static_cast<uint32_t>((density & 0xFFFFu) << 16);
            command.payload[word + 1] = static_cast<uint32_t>(density >> 16);
        }

        WorldPlaceAmount ReadEntry(const Command& command, uint32_t index) {
            const uint32_t word = PLACE_WORD_ENTRIES + (PLACE_WORDS_PER_ENTRY * index);
            const uint32_t low = command.payload[word];
            return {.species = low & 0xFFFFu,
                    .micromolesPerCubicMeter = (uint64_t{command.payload[word + 1]} << 16) | (low >> 16)};
        }

        // a × b / c(途中の積が 64 bit を超えない範囲で。超える分は飽和)
        uint64_t MulDiv(uint64_t a, uint64_t b, uint64_t c) {
            const uint64_t whole = a / c;
            const uint64_t rest = a % c;
            if (whole != 0 && b > std::numeric_limits<uint64_t>::max() / whole)
                return std::numeric_limits<uint64_t>::max();

            const uint64_t high = whole * b;
            const uint64_t low = rest * b / c;  // rest < c・b は 64 bit に収まる範囲で呼ぶ
            return high > std::numeric_limits<uint64_t>::max() - low ? std::numeric_limits<uint64_t>::max()
                                                                     : high + low;
        }

        uint64_t CellVolumeMm3(uint32_t cellSizeMm) {
            const uint64_t side = cellSizeMm;
            return side * side * side;
        }
    }  // namespace

    Command MakeWorldPokeCommand(uint64_t targetTick, uint32_t sequence, const WorldPointMm& point) {
        Command command{.targetTick = targetTick, .sequence = sequence, .type = WORLD_COMMAND_TYPE_POKE_AT, .size = 12};
        WritePoint(command, point);
        return command;
    }

    Command MakeTableCommand(uint64_t targetTick, uint32_t sequence, uint64_t version) {
        Command command{.targetTick = targetTick,
                        .sequence = sequence,
                        .type = static_cast<uint16_t>(WORLD_COMMAND_TYPE_TABLE),
                        .size = 8};

        command.payload[0] = static_cast<uint32_t>(version);
        command.payload[1] = static_cast<uint32_t>(version >> 32);

        return command;
    }

    Command MakeWorldPlaceCommand(uint64_t targetTick, uint32_t sequence, const WorldPlace& place,
                                  std::span<const WorldPlaceAmount> contents) {
        Command command{.targetTick = targetTick,
                        .sequence = sequence,
                        .type = WORLD_COMMAND_TYPE_PLACE_AT,
                        .size = COMMAND_PAYLOAD_WORDS * 4};
        WritePoint(command, place.center);

        // 範囲の外の値は、当てる側が断る値にして書く(大きさは上限に・形と軸は 4 bit・2 bit の最大に)
        const uint32_t size1 = std::min(place.size1Mm, WORLD_PLACE_MAX_SIZE_MM);
        const uint32_t size2 = std::min(place.size2Mm, WORLD_PLACE_MAX_SIZE_MM);
        const uint32_t size3 = std::min(place.size3Mm, WORLD_PLACE_MAX_SIZE_MM);
        const uint32_t kind = std::min(static_cast<uint32_t>(place.kind), 0xFu);
        const uint32_t axis = std::min(place.axis, 3u);
        const auto count = static_cast<uint32_t>(std::min<size_t>(contents.size(), 0xFFu));
        command.payload[PLACE_WORD_SIZES] = size1 | (size2 << 16);
        command.payload[PLACE_WORD_FLAGS] = size3 | (kind << 16) | ((place.replace ? 0u : 1u) << 20) | (axis << 21) |
                                            (count << 24);
        command.payload[PLACE_WORD_TEMPERATURE] = place.temperatureMilliKelvin;

        const uint32_t written = std::min(count, WORLD_PLACE_MAX_SPECIES);
        for (uint32_t i = 0; i < written; ++i)
            WriteEntry(command, i, contents[i]);

        return command;
    }

    std::optional<WorldPointMm> DecodeWorldPoke(const Command& command) {
        if (command.type != WORLD_COMMAND_TYPE_POKE_AT)
            return std::nullopt;

        return ReadPoint(command);
    }

    std::optional<WorldPlaceDecoded> DecodeWorldPlace(const Command& command) {
        if (command.type != WORLD_COMMAND_TYPE_PLACE_AT)
            return std::nullopt;

        const uint32_t sizes = command.payload[PLACE_WORD_SIZES];
        const uint32_t flags = command.payload[PLACE_WORD_FLAGS];
        WorldPlaceDecoded decoded{
            .place = {.center = ReadPoint(command),
                      .size1Mm = sizes & 0xFFFFu,
                      .size2Mm = sizes >> 16,
                      .size3Mm = flags & 0xFFFFu,
                      .axis = (flags >> 21) & 0x3u,
                      .kind = static_cast<WorldPlaceKind>((flags >> 16) & 0xFu),
                      .replace = ((flags >> 20) & 0x1u) == 0,
                      .temperatureMilliKelvin = command.payload[PLACE_WORD_TEMPERATURE]},
            .count = flags >> 24,
        };

        const uint32_t read = std::min(decoded.count, WORLD_PLACE_MAX_SPECIES);
        for (uint32_t i = 0; i < read; ++i)
            decoded.amounts[i] = ReadEntry(command, i);

        return decoded;
    }

    Command RemapWorldPlaceCommand(const Command& command, const SpeciesRemap& remap) {
        if (remap.identity)
            return command;

        const std::optional<WorldPlaceDecoded> decoded = DecodeWorldPlace(command);
        if (!decoded || decoded->count > WORLD_PLACE_MAX_SPECIES)
            return command;  // 当てられない数のコマンドは当てられないまま

        // --- 残る物質の材料だけ、新しい ID で詰め直す ---
        std::array<WorldPlaceAmount, WORLD_PLACE_MAX_SPECIES> kept{};
        uint32_t keptCount = 0;
        for (uint32_t i = 0; i < decoded->count; ++i) {
            const uint32_t oldId = decoded->amounts[i].species;
            const uint32_t newId = oldId < remap.newIds.size() ? remap.newIds[oldId] : 0;
            if (newId == 0)
                continue;

            kept[keptCount] = {.species = newId,
                               .micromolesPerCubicMeter = decoded->amounts[i].micromolesPerCubicMeter};
            keptCount += 1;
        }

        return MakeWorldPlaceCommand(command.targetTick, command.sequence, decoded->place,
                                     std::span<const WorldPlaceAmount>(kept.data(), keptCount));
    }

    uint64_t DensityFromCellAmount(uint64_t micromolesPerCell, uint32_t cellSizeMm) {
        return MulDiv(micromolesPerCell, MM_PER_CUBIC_METER, CellVolumeMm3(cellSizeMm));
    }

    uint64_t CellAmountFromDensity(uint64_t micromolesPerCubicMeter, uint32_t cellSizeMm) {
        return MulDiv(micromolesPerCubicMeter, CellVolumeMm3(cellSizeMm), MM_PER_CUBIC_METER);
    }

}  // namespace bicameral::sim
