// sleep_lab.h — 物のスリープの測り(T-1461)。physics_lab --sleep で呼ぶ
#pragma once

#include <span>

namespace bicameral::lab {

    // 積み木・壁・山・梁でスリープのありとなしを比べ、ウェイクの条件ごとの遅れを測ってログに出す。合格なら 0
    int RunSleepLab(std::span<char*> arguments);

}  // namespace bicameral::lab
