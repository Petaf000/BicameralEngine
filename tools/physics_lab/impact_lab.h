// impact_lab.h — 物の列 O-5a の CPU の手本(T-1491): 当たった所から割れた欠片を AVBD に入れる。physics_lab --impact で呼ぶ
#pragma once

#include <optional>
#include <span>

#include "sim/physics_scene.h"

namespace bicameral::lab {

    // 7 場面の数(physics_lab --impact の RunScenes。D-732 の上限 4 つ・D-727 の遅れ 2 つ・η × 4)
    inline constexpr int IMPACT_SCENE_COUNT = 7;

    // T-1592(T-1555 の本 4b ③): 7 場面の sceneIndex 番目の割れた直後の欠片を、エンジンの場面(sim::PhysicsScene)にする。
    // rounded = 塊ごとにボクセルの中心の凸包 1 つ + 丸め ボクセルの半分(試作の --fix rounded と同じ形。1〜2 列の細い塊は角の凸包・丸め 0)。
    // 塊の物の向きは物(板)の格子の向き(凸包の格子の点が整数のまま局所に乗る)・中心と質量と慣性はボクセルの AABB の箱(仮。ADR-0620)。
    // rounded でなければ試作の --fix fit の箱(主軸の箱)。どちらも切れていないつなぎ目は硬いジョイント・初めの速さは割れた時の板から。
    // 割れなかった(当たりが無い)時は空。maxJointsPerBody = 全域木の後に足すジョイントの物 1 つあたりの上限(0 = 上限なし。T-1602)
    std::optional<sim::PhysicsScene> MakeImpactEngineScene(int sceneIndex, bool rounded, int maxJointsPerBody = 8);

    // 板を岩に落とし、当たったティックに分け直して(impact_split)欠片を物理に入れ、弾けないか・積もってスリープするかを測る。合格なら 0
    int RunImpactLab(std::span<char*> arguments);

}  // namespace bicameral::lab
