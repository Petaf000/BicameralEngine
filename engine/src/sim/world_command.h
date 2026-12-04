// world_command.h — 世界の長さで書くコマンド(R-4a・T-1440・ADR-0559。設計 docs/design/25-reset/design-rehome.md §2.2)。
//
// 窓・エディタ・筆は、世界の作り(仮の世界 64³ / 新しい世界)を知らずに、この形でつつく・置くを頼む。
//   - 場所は世界の座標の整数(mm・y が上。D-518)。大きさも mm。セルの番号は書かない(輪でセルの大きさが変わるため。D-706・D-721)
//   - 置く量は体積あたり(µmol/m³)。当てる側がその場所のセルの体積を掛ける(同じ筆の運びが、細かいセルでも粗いセルでも同じ量を置く)
//   - 当てる側(世界の作り)が、その場所の今のセルへ直して当てる。仮の世界は sim/probe_world の ToProbeCommand(64³ のセルの古い型 1・4 へ)
//   - 押す(型 2・物理の座標 2^-20 m)と表の印(型 3)はもう世界に依らないので、そのまま使う
// ここは GPU を知らない(save・editor・試験からも使う)。浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include "sim/command.h"
#include "sim/world_port.h"

namespace bicameral::sim {

    struct SpeciesRemap;

    // 型の番号(古い型 1〜4 = 仮の世界のセルの形・5 は使わない。重ねない)
    inline constexpr uint16_t WORLD_COMMAND_TYPE_POKE_AT = 16;   // 点(mm)のセルを温める(明示的な湧き出し)
    inline constexpr uint16_t WORLD_COMMAND_TYPE_PLACE_AT = 17;  // 形(mm)の中を材料で置き換える・足す

    inline constexpr uint32_t WORLD_PLACE_MAX_SPECIES = 3;        // 1 つのコマンドの物質の数の上限(今の仮の世界と同じ)
    inline constexpr uint32_t WORLD_PLACE_MAX_SIZE_MM = 0xFFFFu;  // 形の大きさ(半径・半幅)の上限(65.535 m)
    inline constexpr uint64_t WORLD_PLACE_MAX_DENSITY = (uint64_t{1} << 48) - 1;  // 量(µmol/m³)の上限

    enum class WorldPlaceKind : uint32_t {
        Sphere = 0,
        Box = 1,
        Cylinder = 2,
    };

    // 置く形(世界の mm)。中心から端のセルの中心までの長さ(0 = 中心の 1 セル)
    struct WorldPlace {
        WorldPointMm center;   // 形の中心(int32 の範囲 = ±2147 km に収める。外は端に寄せる)
        uint32_t size1Mm = 0;  // 球・円柱の半径・直方体の x の半幅
        uint32_t size2Mm = 0;  // 直方体の y の半幅・円柱の軸の向きの半幅
        uint32_t size3Mm = 0;  // 直方体の z の半幅
        uint32_t axis = 0;     // 円柱の軸(0 = x・1 = y・2 = z)
        WorldPlaceKind kind = WorldPlaceKind::Sphere;
        bool replace = true;  // false なら足す
        uint32_t temperatureMilliKelvin = 300000;

        friend bool operator==(const WorldPlace&, const WorldPlace&) = default;
    };

    // 置く材料の 1 行(物質の ID は表の ID。量は体積あたり)
    struct WorldPlaceAmount {
        uint32_t species = 0;
        uint64_t micromolesPerCubicMeter = 0;

        friend bool operator==(const WorldPlaceAmount&, const WorldPlaceAmount&) = default;
    };

    // 読み解いた置くコマンド。count は書いた材料の数(上限を超えたコマンドは超えたまま = 当てる側が断る)
    struct WorldPlaceDecoded {
        WorldPlace place;
        uint32_t count = 0;
        std::array<WorldPlaceAmount, WORLD_PLACE_MAX_SPECIES> amounts{};  // 先頭の min(count, 上限) 個

        friend bool operator==(const WorldPlaceDecoded&, const WorldPlaceDecoded&) = default;
    };

    [[nodiscard]] Command MakeWorldPokeCommand(uint64_t targetTick, uint32_t sequence, const WorldPointMm& point);

    // 反応表の差し替えの印(common/world_command.hlsli の WORLD_COMMAND_TYPE_TABLE。T-0139・ADR-0047)。世界は何も当てず、記録と再生に
    // 「刻み targetTick の始めに版 version の表に変わった」を残す。表そのものは同じ刻みの WorldFrameInput::tableSwaps で渡す。
    // どの世界の作りでも同じ印なので、仮の世界(sim/probe_sim)からここへ移した(T-1588)
    [[nodiscard]] Command MakeTableCommand(uint64_t targetTick, uint32_t sequence, uint64_t version);
    [[nodiscard]] inline uint64_t TableCommandVersion(const Command& command) {
        return uint64_t{command.payload[0]} | (uint64_t{command.payload[1]} << 32);
    }

    // contents の数が上限を超えたら、先頭の上限個だけ書き、数はそのまま(当てる側が断る)
    [[nodiscard]] Command MakeWorldPlaceCommand(uint64_t targetTick, uint32_t sequence, const WorldPlace& place,
                                                std::span<const WorldPlaceAmount> contents);

    [[nodiscard]] std::optional<WorldPointMm> DecodeWorldPoke(const Command& command);  // 型が違えば無し
    [[nodiscard]] std::optional<WorldPlaceDecoded> DecodeWorldPlace(const Command& command);

    // 置くコマンドの物質 ID を、物質の一覧が変わる表への付け替えで新しい表の ID にする(消えた物質の行は落とす。ほかの型はそのまま。T-0242)
    [[nodiscard]] Command RemapWorldPlaceCommand(const Command& command, const SpeciesRemap& remap);

    // --- 量の単位の写し替え(セル 1 辺 cellSizeMm の立方体 1 個あたりの µmol ⇔ µmol/m³。上限で飽和)---
    // cellSizeMm は 1〜2600 mm(途中の積が 64 bit に収まる範囲)
    [[nodiscard]] uint64_t DensityFromCellAmount(uint64_t micromolesPerCell, uint32_t cellSizeMm);
    [[nodiscard]] uint64_t CellAmountFromDensity(uint64_t micromolesPerCubicMeter, uint32_t cellSizeMm);

}  // namespace bicameral::sim
