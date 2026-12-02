// beam_lab.h — たわむつなぎ目の測り(T-1411・O-2)。physics_lab --beam で呼ぶ
#pragma once

#include <span>

#include "avbd_solver.h"

namespace bicameral::lab {

    // 場面 A〜D を走らせて表をログに出す。0 を返す
    int RunBeamLab(std::span<char*> arguments);

    // 梁(柔らかい石か木・両端ピンか片持ち)を ticks 刻み走らせ、次の刻みの物の連立を 1 つ写し取る(T-1425)
    bool CaptureBeamObject(bool stiff, bool cantilever, int blocks, int ticks, ObjectCapture& capture);

    // スリープの測り(T-1461・sleep_lab.cpp)の梁: 柔らかい・両端ピン・真ん中に重り・物ごとの直接の解き。塊どうしのジョイントに強さ 1 GPa
    struct TestBeam {
        AvbdSolver solver;
        int firstBlock = 0;
        int blocks = 0;
    };

    [[nodiscard]] TestBeam MakeTestBeam(bool sleep, int blocks, double sleepSpeed, int sleepTicks);
    [[nodiscard]] double TestBeamSag(const TestBeam& beam);  // 真ん中の垂れ(m)

    // 木の形の物(立方体を水平の格子に種で枝分かれに足す。根は片持ち)の連立を写し取る(T-1444)
    bool CaptureTreeObject(int blocks, uint32_t seed, int ticks, ObjectCapture& capture);

}  // namespace bicameral::lab
