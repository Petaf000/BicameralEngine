// soft_air_test.cpp — 気体の柔らかい圧の式の芯(shaders/common/soft_air.hlsli・T-1645・ADR-0642)の CPU の試験。
//   1. 係数: SaMakeParams の既定が GPU の確かめの係数(bench/soft_air_check.hlsli の SaCheckBaseParams)と同じ
//   2. 静かな部屋: 一様な温度・p' 0・風 0 の閉じた列は 600 小刻みでビット単位で 0 のまま(作り手から見て「何もしない所は動かない」)
//   3. 量の保存: 圧の高い所から流れる列で、気体の量の和が毎小刻みビット単位で同じ(面の両側が自分の側を別々に計算しても同じ整数)
//   4. 浮動小数点の模型と許容誤差(D-709 = CPU は許容誤差つきの参照): 同じ列を試作 shaders/bench/soft_pressure.hlsl の式(double)で回し、
//      p' と面の速さが 1 秒で最大の振れの 3 % + 小さい値 以内
//   5. 浮力: 縦の閉じた列の下を暖めると、初めの小刻みで暖かい所の上の面が上向きになる
// 列は 1 次元(面 = セル i と i + 1 の間・両端は閉じた壁)。回し方は試作の ②③④ と同じ順(式の芯だけを呼ぶ試験の回し方)。
#include "common/soft_air.hlsli"
#include "bench/soft_air_check.hlsli"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace bicameral;
using namespace bicameral::soft_air;

namespace {

    int failureCount = 0;

    void Expect(bool condition, const char* what) {
        if (condition)
            return;

        ++failureCount;
        std::printf("FAILED: %s\n", what);
    }

    constexpr uint32_t GAS_CAP = 65535;  // ページの量の上限(u16)

    // --- 整数の列(式の芯を呼ぶ)---
    struct Column {
        std::vector<int32_t> faces;  // 面 i = セル i と i + 1 の間(数 = セル − 1)
        std::vector<SaPressureState> pressure;
        std::vector<uint32_t> temperature;
        std::vector<uint32_t> gas;
        bool vertical = false;
    };

    Column MakeColumn(uint32_t cells, uint32_t temperature) {
        Column column;
        column.faces.assign(cells - 1, 0);
        column.pressure.assign(cells, SaPressureState{0, 0, 0});
        column.temperature.assign(cells, temperature);
        column.gas.assign(cells, 30000);

        return column;
    }

    int32_t FaceAt(const std::vector<int32_t>& faces, int64_t face) {
        return face < 0 || face >= static_cast<int64_t>(faces.size()) ? 0 : faces[static_cast<size_t>(face)];
    }

    // ② 面の速さ
    std::vector<int32_t> AdvanceFaces(const SaParams& params, const Column& column) {
        std::vector<int32_t> next(column.faces.size());
        for (size_t face = 0; face < column.faces.size(); ++face) {
            const SaPressureState& a = column.pressure[face];
            const SaPressureState& b = column.pressure[face + 1];
            const int32_t accelerationDt = SaFaceAccelerationDt(
                params, SaDampedPressure(params, a.pressure, a.previousChange),
                SaDampedPressure(params, b.pressure, b.previousChange), column.vertical, column.temperature[face],
                column.temperature[face + 1]);
            const int32_t speed = column.faces[face];
            const int64_t upwindFace = speed > 0 ? static_cast<int64_t>(face) - 1 : static_cast<int64_t>(face) + 1;
            next[face] = SaAdvanceFace(params, speed, accelerationDt, FaceAt(column.faces, upwindFace));
        }

        return next;
    }

    struct CellLimits {
        uint32_t out = SA_SCALE_ONE;
        uint32_t in = SA_SCALE_ONE;
    };

    // ③ 上限(セルごとに自分の 2 面を見る)
    std::vector<CellLimits> Limits(const SaParams& params, const Column& column, const std::vector<int32_t>& faces) {
        const size_t cells = column.gas.size();
        std::vector<CellLimits> limits(cells);
        for (size_t cell = 0; cell < cells; ++cell) {
            uint32_t outgoing = 0;
            uint32_t incoming = 0;
            const int32_t right = FaceAt(faces, static_cast<int64_t>(cell));
            const int32_t left = FaceAt(faces, static_cast<int64_t>(cell) - 1);
            if (right > 0)
                outgoing += (column.gas[cell] * SaCourant(params, right)) >> 16u;
            else if (right < 0)
                incoming += (column.gas[cell + 1] * SaCourant(params, right)) >> 16u;
            if (left < 0)
                outgoing += (column.gas[cell] * SaCourant(params, left)) >> 16u;
            else if (left > 0)
                incoming += (column.gas[cell - 1] * SaCourant(params, left)) >> 16u;

            limits[cell].out = SaLimitScale(column.gas[cell], outgoing);
            limits[cell].in = SaLimitScale(GAS_CAP - column.gas[cell], incoming);
        }

        return limits;
    }

    // 面を通る量(上流 → 下流が正の向きなら正)。両側が同じ関数・同じ入力で呼ぶ
    uint32_t FaceFlux(const SaParams& params, const Column& column, const std::vector<CellLimits>& limits,
                      int32_t speed, size_t left) {
        const size_t upstream = speed > 0 ? left : left + 1;
        const size_t downstream = speed > 0 ? left + 1 : left;
        return SaFaceFlux(column.gas[upstream], SaCourant(params, speed),
                          SaFaceScale(limits[upstream].out, limits[downstream].in));
    }

    // ④ 当てる(セルごとに自分の 2 面を別々に計算する = GPU の 1 スレッド 1 セルと同じ形)
    void Apply(const SaParams& params, Column& column, const std::vector<int32_t>& faces) {
        const std::vector<CellLimits> limits = Limits(params, column, faces);
        Column next = column;
        for (size_t cell = 0; cell < column.gas.size(); ++cell) {
            int64_t gas = column.gas[cell];
            int32_t heatIn = 0;
            uint32_t courantIn = 0;
            const int32_t right = FaceAt(faces, static_cast<int64_t>(cell));
            const int32_t left = FaceAt(faces, static_cast<int64_t>(cell) - 1);
            if (right != 0) {
                const uint32_t flux = FaceFlux(params, column, limits, right, cell);
                gas += right > 0 ? -static_cast<int64_t>(flux) : static_cast<int64_t>(flux);
                if (right < 0) {
                    heatIn += SaHeatIn(SaCourant(params, right), column.temperature[cell],
                                       column.temperature[cell + 1]);
                    courantIn += SaCourant(params, right) >> 4u;
                }
            }
            if (left != 0) {
                const uint32_t flux = FaceFlux(params, column, limits, left, cell - 1);
                gas += left > 0 ? static_cast<int64_t>(flux) : -static_cast<int64_t>(flux);
                if (left > 0) {
                    heatIn += SaHeatIn(SaCourant(params, left), column.temperature[cell], column.temperature[cell - 1]);
                    courantIn += SaCourant(params, left) >> 4u;
                }
            }

            next.gas[cell] = static_cast<uint32_t>(gas);
            next.temperature[cell] = SaMixTemperature(column.temperature[cell], heatIn, courantIn);
            next.pressure[cell] = SaAdvancePressure(params, column.pressure[cell], right - left, true);
        }

        next.faces = faces;
        column = next;
    }

    void Step(const SaParams& params, Column& column) {
        const std::vector<int32_t> faces = AdvanceFaces(params, column);
        Apply(params, column, faces);
    }

    uint64_t GasSum(const Column& column) {
        uint64_t sum = 0;
        for (const uint32_t amount : column.gas)
            sum += amount;

        return sum;
    }

    // --- 浮動小数点の模型(試作 soft_pressure.hlsl の式。p' と面の速さだけ)---
    struct FloatColumn {
        std::vector<double> faces;
        std::vector<double> pressure;
        std::vector<double> oscillation;
        std::vector<double> change;
    };

    struct FloatParams {
        double dtOverDx = 1.0 / 30.0;
        double soundSquaredDtOverDx = 15.0 * 15.0 / 30.0;
        double divergenceDamping = 0.12;
        double restSpeed = 0.002;
        double speedCap = 30.0;
        double oscillationRelax = 2.0 / 60.0;
        double memoryRate = 1.0 / 60.0;
    };

    void StepFloat(const FloatParams& params, FloatColumn& column) {
        const size_t faceCount = column.faces.size();
        std::vector<double> next(faceCount);
        for (size_t face = 0; face < faceCount; ++face) {
            const double a = column.pressure[face] + params.divergenceDamping * column.change[face];
            const double b = column.pressure[face + 1] + params.divergenceDamping * column.change[face + 1];
            const double u = column.faces[face];
            const int64_t upwindFace = u > 0 ? static_cast<int64_t>(face) - 1 : static_cast<int64_t>(face) + 1;
            const double upwind = upwindFace < 0 || upwindFace >= static_cast<int64_t>(faceCount)
                                      ? 0.0
                                      : column.faces[static_cast<size_t>(upwindFace)];
            const double gradient = u > 0 ? u - upwind : upwind - u;
            double speed = u - params.dtOverDx * u * gradient - (b - a) * params.dtOverDx;
            speed = std::clamp(speed, -params.speedCap, params.speedCap);
            next[face] = std::abs(speed) < params.restSpeed ? 0.0 : speed;
        }

        for (size_t cell = 0; cell < column.pressure.size(); ++cell) {
            const double right = cell < faceCount ? next[cell] : 0.0;
            const double left = cell > 0 ? next[cell - 1] : 0.0;
            const double pressure = column.pressure[cell];
            const double updated = pressure - params.soundSquaredDtOverDx * (right - left) -
                                   params.oscillationRelax * column.oscillation[cell];
            column.change[cell] = updated - pressure;
            column.oscillation[cell] = (column.oscillation[cell] + column.change[cell]) * (1.0 - params.memoryRate);
            column.pressure[cell] = updated;
        }

        column.faces = next;
    }

    // --- 試験 ---

    void TestParams() {
        const SaParams made = SaMakeParams(SaWorldValues{});
        const SaParams check = SaCheckBaseParams();
        Expect(made.dtOverDx == check.dtOverDx && made.gravityDt == check.gravityDt &&
                   made.referenceTemperature == check.referenceTemperature &&
                   made.divergenceDamping == check.divergenceDamping && made.drag == check.drag &&
                   made.restSpeed == check.restSpeed && made.speedCap == check.speedCap &&
                   made.soundSquaredDtOverDx == check.soundSquaredDtOverDx &&
                   made.pressureRelax == check.pressureRelax && made.oscillationRelax == check.oscillationRelax &&
                   made.memoryKeep == check.memoryKeep,
               "SaMakeParams の既定が SaCheckBaseParams と同じ");
        std::printf("係数: dt/dx %d・g dt %d・α %d・静止 %d・上限 %d・c²dt/dx %d・η dt %d・(1 − dt/τ) %d\n",
                    made.dtOverDx, made.gravityDt, made.divergenceDamping, made.restSpeed, made.speedCap,
                    made.soundSquaredDtOverDx, made.oscillationRelax, made.memoryKeep);
    }

    void TestQuiet() {
        const SaParams params = SaMakeParams(SaWorldValues{});
        for (const bool vertical : {false, true}) {
            Column column = MakeColumn(24, params.referenceTemperature);
            column.vertical = vertical;
            const Column start = column;
            for (int step = 0; step < 600; ++step)
                Step(params, column);

            bool same = column.gas == start.gas && column.temperature == start.temperature;
            for (size_t i = 0; i < column.faces.size(); ++i)
                same = same && column.faces[i] == 0;
            for (const SaPressureState& state : column.pressure)
                same = same && state.pressure == 0 && state.oscillation == 0 && state.previousChange == 0;
            Expect(same, vertical ? "静かな縦の列が 600 小刻みでビット単位で同じ"
                                  : "静かな横の列が 600 小刻みでビット単位で同じ");
        }
    }

    constexpr uint32_t WAVE_CELLS = 32;
    constexpr uint32_t WAVE_HIGH_CELLS = 8;
    constexpr int32_t WAVE_PRESSURE = 50;  // m²/s²(圧の高い部屋の p'。試作の場面 2 の桁)

    void TestConservationAndFloat() {
        const SaParams params = SaMakeParams(SaWorldValues{});
        Column column = MakeColumn(WAVE_CELLS, params.referenceTemperature);
        FloatColumn model;
        model.faces.assign(WAVE_CELLS - 1, 0.0);
        model.pressure.assign(WAVE_CELLS, 0.0);
        model.oscillation.assign(WAVE_CELLS, 0.0);
        model.change.assign(WAVE_CELLS, 0.0);
        for (uint32_t cell = 0; cell < WAVE_HIGH_CELLS; ++cell) {
            column.pressure[cell].pressure = WAVE_PRESSURE << SA_PRESSURE_SHIFT;
            column.gas[cell] = 50000;
            model.pressure[cell] = WAVE_PRESSURE;
        }

        const uint64_t startGas = GasSum(column);
        bool conserved = true;
        double worstPressure = 0;
        double worstSpeed = 0;
        double peakPressure = 0;
        double peakSpeed = 0;
        const FloatParams floatParams;
        for (int step = 0; step < 60; ++step) {
            Step(params, column);
            StepFloat(floatParams, model);
            conserved = conserved && GasSum(column) == startGas;
            for (uint32_t cell = 0; cell < WAVE_CELLS; ++cell) {
                const double pressure = static_cast<double>(column.pressure[cell].pressure) / (1 << SA_PRESSURE_SHIFT);
                worstPressure = std::max(worstPressure, std::abs(pressure - model.pressure[cell]));
                peakPressure = std::max(peakPressure, std::abs(model.pressure[cell]));
            }
            for (uint32_t face = 0; face + 1 < WAVE_CELLS; ++face) {
                const double speed = static_cast<double>(column.faces[face]) / (1 << SA_SPEED_SHIFT);
                worstSpeed = std::max(worstSpeed, std::abs(speed - model.faces[face]));
                peakSpeed = std::max(peakSpeed, std::abs(model.faces[face]));
            }
        }

        Expect(conserved, "気体の量の和が毎小刻みビット単位で同じ");
        Expect(GasSum(column) == startGas && column.gas[WAVE_CELLS - 1] != 30000, "気体が列の端まで動いた");
        std::printf("浮動小数点の模型との差(1 秒): p' %.4f / 振れ %.3f m²/s²・面の速さ %.5f / 振れ %.4f m/s\n",
                    worstPressure, peakPressure, worstSpeed, peakSpeed);
        Expect(worstPressure <= 0.03 * peakPressure + 0.05, "p' が浮動小数点の模型と許容誤差の内");
        Expect(worstSpeed <= 0.03 * peakSpeed + 0.005, "面の速さが浮動小数点の模型と許容誤差の内");
    }

    void TestBuoyancy() {
        const SaParams params = SaMakeParams(SaWorldValues{});
        Column column = MakeColumn(16, params.referenceTemperature);
        column.vertical = true;
        column.temperature[2] = params.referenceTemperature + 100 * 16;  // 100 K 暖かい
        Step(params, column);
        Expect(column.faces[2] > 0 && column.faces[1] > 0, "暖かいセルの上下の面が上向きに動き出す");
        Expect(column.faces[8] == 0, "離れた所の面は動かない(1 小刻みでは届かない)");
    }

    // GPU の確かめと同じ入力が CPU で溢れずに回る(値の範囲の見張り。GPU との比べは gpu_soft_air_test)
    void TestCheckCases() {
        uint32_t nonZero = 0;
        for (uint32_t caseIndex = 0; caseIndex < SA_CHECK_CASES; ++caseIndex) {
            const SaCheckResult result = SaCheckRun(caseIndex);
            nonZero += result.face != 0 ? 1u : 0u;
        }

        Expect(nonZero > SA_CHECK_CASES / 2, "確かめの入力の半分より多くで面の速さが 0 でない");
    }

}  // namespace

int main() {
    TestParams();
    TestQuiet();
    TestConservationAndFloat();
    TestBuoyancy();
    TestCheckCases();
    if (failureCount != 0) {
        std::printf("soft_air_test: FAILED (%d)\n", failureCount);
        return 1;
    }

    std::printf("soft_air_test: OK\n");
    return 0;
}
