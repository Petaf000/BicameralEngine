// world_command.hlsli — 世界へのコマンド(sim/command.h の 64 バイトの形)の型の番号のうち、セルの形で書く古い型 1〜4(T-0086・T-1564)。
// HLSL と C++ で共通。世界に依らない置き場(R-13 で仮の世界を消しても残る。記録の版 1〜3 が同じ番号で読める)。
// 世界の長さで書く型(16・17)は sim/world_command.h の WORLD_COMMAND_TYPE_POKE_AT・PLACE_AT。番号を重ねない。
// 新しい世界が箱のセルへ直した後の型は common/gpu_world.hlsli の GW_COMMAND_TYPE_*(0x47xx)。
#ifndef BICAMERAL_WORLD_COMMAND_HLSLI
#define BICAMERAL_WORLD_COMMAND_HLSLI

#ifdef __cplusplus
#include <cstdint>
#define WORLD_COMMAND_CONST inline constexpr
#define WORLD_COMMAND_NAMESPACE_BEGIN namespace bicameral::sim {
#define WORLD_COMMAND_NAMESPACE_END }
#else
#define WORLD_COMMAND_CONST static const
#define WORLD_COMMAND_NAMESPACE_BEGIN
#define WORLD_COMMAND_NAMESPACE_END
#endif

WORLD_COMMAND_NAMESPACE_BEGIN

// つつく: payload [0] x [1] y [2] z(セル)。common/cell_edit.hlsli の CellEditPokeEnergy の熱を足す
WORLD_COMMAND_CONST uint32_t WORLD_COMMAND_TYPE_CELL_POKE = 1;
// 押す(T-0098。common/physics_push.hlsli): payload: [0..5] 光線の原点 x・y・z(int64 の下位・上位。2^-20 m、物理の座標)
//   [6..8] 光線の向き(長さ 1 の Q1.30、int32)[9] 力積の大きさ(mN·s)。物を持たない世界は何もしない
WORLD_COMMAND_CONST uint32_t WORLD_COMMAND_TYPE_PUSH = 2;
// 反応表の差し替え(ホットリロード。T-0139・ADR-0047): payload: [0] 新しい表の版の下位 [1] 上位。
//   GPU の適用の単位は何もしない(印として記録と再生に残る)。表を写すのは CPU がその刻みの前後に記録する写し
WORLD_COMMAND_CONST uint32_t WORLD_COMMAND_TYPE_TABLE = 3;
// 物を置く筆(T-0222・D-449。common/cell_edit.hlsli): payload は CellEditPlacePayload(中心・大きさ・置き換えか足すか・温度・物質 3 つまで)。
//   形の中のセルを置き換える・足す(エディタの明示的な湧き出し。変わったエネルギーは湧き出しの欄へ)
WORLD_COMMAND_CONST uint32_t WORLD_COMMAND_TYPE_CELL_PLACE = 4;
// 5 は使わない(魔法のパッチを置くコマンドだった。D-493 で外した。古い記録の番号と重ねない)

WORLD_COMMAND_NAMESPACE_END

#endif  // BICAMERAL_WORLD_COMMAND_HLSLI
