// world_port_test.cpp — 世界の口(sim/world_port・sim/probe_world。R-1・T-1405・ADR-0547)の型の写し替えを CPU だけで確かめる。
// 仮の世界の要約・出来事・読み戻しが口の型へ欠けずに写る(世界のハッシュ = 再生ファイルに入れる値が同じ)・場所はセルの中心の mm・
// 見る体積の点 ↔ セル・表の差し替えの写し替え。失敗すると条件と行を表示して 1 を返す(ctest が落ちる)。
#include <array>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "sim/probe_world.h"

namespace {

    using namespace bicameral;
    using sim::ProbeEvent;
    using sim::ProbeTickHash;
    using sim::WorldEventType;
    using sim::WorldPointMm;

    int failureCount = 0;

    void Expect(bool condition, const char* text, int line) {
        if (condition)
            return;

        std::printf("FAILED line %d: %s\n", line, text);
        ++failureCount;
    }

#define EXPECT(condition) Expect((condition), #condition, __LINE__)

    ProbeTickHash MakeHash(uint64_t tick) {
        return {.tick = tick,
                .hash = 0x0123456789ABCDEFull + tick,
                .energy = 1000000000000ull + tick,
                .sourceEnergy = 7 * tick,
                .scheduledBlocks = static_cast<uint32_t>(tick % 97),
                .bodyHash = 0xFEDCBA9876543210ull - tick,
                .limits = {.productsHeld = 3, .candidatesLimited = 5},
                .physicsHeatEnergy = -static_cast<int64_t>(tick)};
    }

    // 要約: 全部の欄が写り、世界のハッシュ(再生ファイルに入れる値)が仮の世界と同じ
    void TestSummary() {
        for (uint64_t tick : {0ull, 1ull, 4096ull, 0xFFFFFFFFFFull}) {
            const ProbeTickHash hash = MakeHash(tick);
            const sim::WorldTickSummary summary = sim::ToWorldSummary(hash);
            EXPECT(summary.tick == hash.tick);
            EXPECT(summary.WorldHash() == hash.WorldHash());
            EXPECT(summary.cellHash == hash.hash);
            EXPECT(summary.bodyHash == hash.bodyHash);
            EXPECT(summary.energy == hash.energy);
            EXPECT(summary.sourceEnergy == hash.sourceEnergy);
            EXPECT(summary.bodyHeatEnergy == hash.physicsHeatEnergy);
            EXPECT(summary.scheduledBlocks == hash.scheduledBlocks);
            EXPECT(summary.productsHeld == hash.limits.productsHeld);
            EXPECT(summary.candidatesLimited == hash.limits.candidatesLimited);
        }
    }

    // 出来事: 種類・場所(セルの中心の mm)・元の語
    void TestEvents() {
        const uint32_t place = 3u | (10u << 8) | (63u << 16);
        const WorldPointMm center = {.x = 3 * 500 + 250, .y = 10 * 500 + 250, .z = 63 * 500 + 250};

        const sim::WorldEvent poke = sim::ToWorldEvent(
            {.tick = 9, .type = sim::PROBE_EVENT_POKE_APPLIED, .place = place});
        EXPECT(poke.type == WorldEventType::PokeApplied);
        EXPECT(poke.tick == 9);
        EXPECT(poke.place.has_value() && *poke.place == center);
        EXPECT(poke.detail == place);
        EXPECT(poke.rawType == sim::PROBE_EVENT_POKE_APPLIED);

        const sim::WorldEvent placed = sim::ToWorldEvent(
            {.tick = 2, .type = sim::PROBE_EVENT_PLACE_APPLIED, .place = place});
        EXPECT(placed.type == WorldEventType::PlaceApplied);
        EXPECT(placed.place.has_value() && *placed.place == center);

        const sim::WorldEvent late = sim::ToWorldEvent({.tick = 4, .type = sim::PROBE_EVENT_COMMAND_LATE, .place = 2});
        EXPECT(late.type == WorldEventType::CommandLate);
        EXPECT(!late.place.has_value());
        EXPECT(late.detail == 2);

        const sim::WorldEvent pushed = sim::ToWorldEvent(
            {.tick = 5, .type = sim::PROBE_EVENT_BODY_PUSHED, .place = sim::PROBE_PUSH_NOTHING});
        EXPECT(pushed.type == WorldEventType::BodyPushed);
        EXPECT(!pushed.place.has_value());
        EXPECT(pushed.detail == UINT32_MAX);

        const sim::WorldEvent unknown = sim::ToWorldEvent({.tick = 6, .type = 77, .place = 1});
        EXPECT(unknown.type == WorldEventType::Unknown);
        EXPECT(unknown.rawType == 77);
    }

    // 読み戻し: 刻みの順・出来事の順・GPU の時間がそのまま
    void TestReadback() {
        sim::ProbeFrameReadback probe;
        probe.hashes = {MakeHash(10), MakeHash(11), MakeHash(12)};
        probe.events = {{.tick = 10, .type = sim::PROBE_EVENT_COMMAND_LATE, .place = 1},
                        {.tick = 11, .type = sim::PROBE_EVENT_POKE_APPLIED, .place = 1u | (2u << 8) | (3u << 16)}};
        probe.droppedEventCount = 4;
        probe.unitGpuTicks = {100, 200, 300, 400};
        probe.firstUnit = 2;
        probe.gpuBeginTimestamp = 1000;
        probe.gpuEndTimestamp = 5000;
        probe.debugAssertCount = 1;

        const sim::WorldFrameReadback world = sim::ToWorldReadback(probe);
        EXPECT(world.summaries.size() == 3);
        for (size_t index = 0; index < world.summaries.size() && index < probe.hashes.size(); ++index)
            EXPECT(world.summaries[index].WorldHash() == probe.hashes[index].WorldHash());

        EXPECT(world.events.size() == 2);
        EXPECT(world.events.size() == 2 && world.events[0].type == WorldEventType::CommandLate);
        EXPECT(world.events.size() == 2 && world.events[1].tick == 11);
        EXPECT(world.droppedEventCount == 4);
        EXPECT(world.unitGpuTicks == probe.unitGpuTicks);
        EXPECT(world.firstUnit == 2);
        EXPECT(world.gpuBeginTimestamp == 1000 && world.gpuEndTimestamp == 5000);
        EXPECT(world.debugAssertCount == 1);
    }

    // 見る体積: 仮の世界の形・点 → セル・セル → 中心
    void TestViewVolume() {
        const sim::WorldViewVolume volume = sim::ProbeViewVolume();
        EXPECT(volume.cellsPerSide == sim::PROBE_GRID_SIZE);
        EXPECT(volume.cellSizeMm == 500);
        EXPECT(volume.targetCount == sim::PROBE_EXTRACTION_COUNT);
        EXPECT(volume.originMm == WorldPointMm{});

        const auto inside = volume.CellOf({.x = 0, .y = 499, .z = 31999});
        EXPECT(inside.has_value() && (*inside)[0] == 0 && (*inside)[1] == 0 && (*inside)[2] == 63);
        EXPECT(!volume.CellOf({.x = -1, .y = 0, .z = 0}).has_value());
        EXPECT(!volume.CellOf({.x = 0, .y = 32000, .z = 0}).has_value());

        for (uint32_t cell : {0u, 1u, 31u, 63u}) {
            const WorldPointMm center = volume.CellCenter(cell, 63 - cell, cell);
            const auto back = volume.CellOf(center);
            EXPECT(back.has_value() && (*back)[0] == cell && (*back)[1] == 63 - cell && (*back)[2] == cell);
        }

        sim::WorldViewVolume shifted = volume;
        shifted.originMm = {.x = -16000, .y = 0, .z = 1000};
        const auto shiftedCell = shifted.CellOf({.x = -15500, .y = 250, .z = 1000});
        EXPECT(shiftedCell.has_value() && (*shiftedCell)[0] == 1 && (*shiftedCell)[1] == 0 && (*shiftedCell)[2] == 0);
    }

    // 表の差し替え: 刻みと表がそのまま・storage を使い回す
    void TestTableSwaps() {
        static const sim::BakedReactionTable table{};
        const sim::BakedReactionTable* first = &table;
        const std::vector<sim::WorldTableSwap> swaps = {{.tick = 5, .table = first}, {.tick = 9, .table = nullptr}};
        std::vector<sim::ProbeTableSwap> storage = {{.tick = 99, .table = nullptr}};
        const auto probe = sim::ToProbeTableSwaps(swaps, storage);
        EXPECT(probe.size() == 2);
        EXPECT(probe.size() == 2 && probe[0].tick == 5 && probe[0].table == first);
        EXPECT(probe.size() == 2 && probe[1].tick == 9 && probe[1].table == nullptr);
        EXPECT(sim::ToProbeTableSwaps({}, storage).empty());
    }

    // --- 世界の長さのコマンド(R-4a・T-1440)---

    // 見る体積のセルの形 → 世界の長さの置くコマンド(editor/brush_panel の PlaceCommand と同じ写し方)
    sim::Command WorldPlaceFromCells(const sim::CellEditPlaceShape& shape,
                                     std::span<const sim::SpeciesAmount> contents) {
        const sim::WorldViewVolume volume = sim::ProbeViewVolume();
        const uint32_t cell = volume.cellSizeMm;
        sim::WorldPlace place{.center = volume.CellCenter(shape.x, shape.y, shape.z),
                              .size1Mm = shape.radius * cell,
                              .size2Mm = shape.size2 * cell,
                              .replace = shape.replace,
                              .temperatureMilliKelvin = shape.temperatureMilliKelvin};
        if (shape.kind == sim::CELL_EDIT_PLACE_SHAPE_CYLINDER) {
            place.kind = sim::WorldPlaceKind::Cylinder;
            place.axis = shape.size3;
        } else {
            place.kind = static_cast<sim::WorldPlaceKind>(shape.kind);
            place.size3Mm = shape.size3 * cell;
        }

        std::vector<sim::WorldPlaceAmount> amounts;
        for (const sim::SpeciesAmount& amount : contents)
            amounts.push_back({.species = amount.species,
                               .micromolesPerCubicMeter = sim::DensityFromCellAmount(amount.amount, cell)});

        return sim::MakeWorldPlaceCommand(7, 3, place, amounts);
    }

    void TestWorldCommands() {
        // 量の単位: 0.5 m のセル 1 個 = 1/8 m³(行き来で同じ)
        EXPECT(sim::DensityFromCellAmount(1000, 500) == 8000);
        EXPECT(sim::CellAmountFromDensity(8000, 500) == 1000);
        EXPECT(sim::CellAmountFromDensity(sim::DensityFromCellAmount(123456789, 500), 500) == 123456789);
        EXPECT(sim::DensityFromCellAmount(5, 1000) == 5);
        EXPECT(sim::DensityFromCellAmount(UINT64_MAX, 500) == UINT64_MAX);  // 飽和

        // つつく: 点 → 入るセル(格子の外は当てない値)
        const sim::Command poke = sim::MakeWorldPokeCommand(4, 2, {.x = 10250, .y = 16250, .z = 16749});
        EXPECT(sim::DecodeWorldPoke(poke) == (WorldPointMm{.x = 10250, .y = 16250, .z = 16749}));
        EXPECT(!sim::DecodeWorldPlace(poke));
        EXPECT(sim::ToProbeCommand(poke) == sim::MakePokeCommand(4, 2, 20, 32, 33));
        EXPECT(sim::ToProbeCommand(sim::MakeWorldPokeCommand(0, 0, {.x = -1})) ==
               sim::MakePokeCommand(0, 0, sim::PROBE_GRID_SIZE, sim::PROBE_GRID_SIZE, sim::PROBE_GRID_SIZE));

        // 置く: セルの形から作った世界の長さのコマンドが、仮の世界で前と同じ語になる(当たらない値も当たらないまま)
        const std::array<sim::SpeciesAmount, 2> two = {
            {{.species = 3, .amount = 1500000}, {.species = 7, .amount = 1}}};
        const std::array<sim::SpeciesAmount, 4> four = {{{.species = 1, .amount = 1},
                                                         {.species = 2, .amount = 2},
                                                         {.species = 3, .amount = 3},
                                                         {.species = 4, .amount = 4}}};
        const std::array<sim::CellEditPlaceShape, 8> shapes = {{
            {.x = 20, .y = 32, .z = 32, .radius = 3},
            {.x = 20, .y = 32, .z = 32, .radius = 1, .replace = false, .temperatureMilliKelvin = 900000},
            {.x = 0, .y = 0, .z = 0, .radius = 0},
            {.x = 63, .y = 63, .z = 40, .radius = sim::CELL_EDIT_PLACE_MAX_RADIUS},
            {.x = 20, .y = 32, .z = 32, .radius = sim::CELL_EDIT_PLACE_MAX_RADIUS + 1},  // 半径が上限を超える
            {.x = 10, .y = 11, .z = 12, .radius = 2, .kind = sim::CELL_EDIT_PLACE_SHAPE_BOX, .size2 = 4, .size3 = 1},
            {.x = 10,
             .y = 11,
             .z = 12,
             .radius = 2,
             .kind = sim::CELL_EDIT_PLACE_SHAPE_CYLINDER,
             .size2 = 5,
             .size3 = 2},
            {.x = sim::PROBE_GRID_SIZE, .y = 0, .z = 0, .radius = 1},  // 格子の外
        }};
        for (const sim::CellEditPlaceShape& shape : shapes) {
            EXPECT(sim::ToProbeCommand(WorldPlaceFromCells(shape, two)) == sim::MakeCellPlaceCommand(7, 3, shape, two));
            EXPECT(sim::ToProbeCommand(WorldPlaceFromCells(shape, four)) ==
                   sim::MakeCellPlaceCommand(7, 3, shape, four));
        }

        const auto decoded = sim::DecodeWorldPlace(WorldPlaceFromCells(shapes[5], two));
        EXPECT(decoded.has_value());
        EXPECT(decoded && decoded->count == 2 && decoded->place.kind == sim::WorldPlaceKind::Box);
        EXPECT(decoded && decoded->place.center == (WorldPointMm{.x = 5250, .y = 5750, .z = 6250}));
        EXPECT(decoded && decoded->place.size2Mm == 2000 && decoded->place.size3Mm == 500);
        EXPECT(decoded && decoded->amounts[0].micromolesPerCubicMeter == 12000000);

        // ほかの型(押す・表の印・古い型)はそのまま
        const sim::Command table = sim::MakeTableCommand(9, 1, 0x123456789ull);
        EXPECT(sim::ToProbeCommand(table) == table);
        const sim::Command old = sim::MakeCellPlaceCommand(1, 1, shapes[0], two);
        EXPECT(sim::ToProbeCommand(old) == old);

        // 物質の付け替え: 消えた物質の行は落とし、残りを詰める
        sim::SpeciesRemap remap;
        remap.newIds = {0, 0, 0, 5, 0, 0, 0, 0};  // 3 → 5・7 は消える
        const sim::Command remapped = sim::RemapWorldPlaceCommand(WorldPlaceFromCells(shapes[0], two), remap);
        const auto after = sim::DecodeWorldPlace(remapped);
        EXPECT(after && after->count == 1 && after->amounts[0].species == 5 &&
               after->amounts[0].micromolesPerCubicMeter == 12000000);
        EXPECT(sim::RemapWorldPlaceCommand(table, remap) == table);
    }

}  // namespace

int main() {
    TestSummary();
    TestEvents();
    TestReadback();
    TestViewVolume();
    TestTableSwaps();
    TestWorldCommands();

    if (failureCount > 0) {
        std::printf("world_port: %d 件失敗\n", failureCount);
        return 1;
    }

    std::printf("world_port: OK\n");
    return 0;
}
