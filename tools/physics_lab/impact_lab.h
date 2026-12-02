// impact_lab.h — 物の列 O-5a の CPU の手本(T-1491): 当たった所から割れた欠片を AVBD に入れる。physics_lab --impact で呼ぶ
#pragma once

#include <span>

namespace bicameral::lab {

    // 板を岩に落とし、当たったティックに分け直して(impact_split)欠片を物理に入れ、弾けないか・積もってスリープするかを測る。合格なら 0
    int RunImpactLab(std::span<char*> arguments);

}  // namespace bicameral::lab
