// beam_lab.h — たわむつなぎ目の測り(T-1411・O-2)。physics_lab --beam で呼ぶ
#pragma once

#include <span>

namespace bicameral::lab {

    // 場面 A〜D を走らせて表をログに出す。0 を返す
    int RunBeamLab(std::span<char*> arguments);

}  // namespace bicameral::lab
