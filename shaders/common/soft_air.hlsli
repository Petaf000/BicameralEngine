// soft_air.hlsli — 気体の柔らかい圧(D-714 = 圧は 15〜30 m/s 級の波で局所に伝わる・design-cells §3・C-2b T-1433)の式の芯を整数で書いたもの
// (T-1645・ADR-0642)。HLSL と C++ の両方でコンパイルする(fixed.hlsli の約束)。
//
// 置き場に依らない「1 つの面・1 つのセル」の式だけを持つ: 面の速さを進める(②)・Courant 数と面を通る量と上限の倍率(③)・
// 圧のずれ p' と揺れの成分 q を進める(④)・温度を風上から混ぜる(④)。読む・書く場所(48 B のページの面 D・C か、木のフィールドか)は
// 呼ぶ側(GpuWorld の気体の段 = T-1646)が決める。式は試作 shaders/bench/soft_pressure.hlsl(浮動小数点)と同じ形で、
// 試作で決めた減らし方は α(発散の減衰 0.12)と η(揺れの成分を戻す 2/s・p̄ の時定数 τ 1 s)。β(p' を 0 へ)と γ(速さの抵抗)は 0 でよいが残す。
//
// 単位(一旦の決定・ADR-0642): 面の速さ u = Q20 の m/s(1 = 2^-20 m/s・int32 で ±2047 m/s)/ p'・q・前の Δp' = Q10 の m²/s²(int32)/
// 温度 = 1/16 K(u16。ページの面 C と同じ)/ Courant 数 = Q16(65535 で止める)/ 上限の倍率 = Q15(32768 = 1)。
// 係数は CPU が世界の値(1 刻みの数・小刻みの数・セルの mm・c̃ の mm/s・…)から整数だけで 1 度作る(SaMakeParams。C++ だけ)。
// 割り算は 32bit の整数だけ(64bit の割り算を使わない)。64bit は掛け算と算術シフト(床への丸め)だけで、64bit の引き算と比べを並べない(CLAUDE.md §4)。
// 浮動小数点は使わない(04 §4。整数なので CPU と GPU・どの GPU でも同じ値 = D-755 の物差しも満たす形)。
#ifndef BICAMERAL_SOFT_AIR_HLSLI
#define BICAMERAL_SOFT_AIR_HLSLI

#include "f16_pack.hlsli"
#include "fixed.hlsli"

#ifdef __cplusplus
#define SA_NAMESPACE_BEGIN               \
    namespace bicameral::soft_air {      \
        using namespace ::bicameral::fx; \
        using namespace ::bicameral::f16_pack;
#define SA_NAMESPACE_END }
#else
#define SA_NAMESPACE_BEGIN
#define SA_NAMESPACE_END
#endif

SA_NAMESPACE_BEGIN

// --- 単位 ---
FX_CONST uint32_t SA_SPEED_SHIFT = 20;         // 面の速さ: 1 m/s = 2^20
FX_CONST uint32_t SA_PRESSURE_SHIFT = 10;      // p'・q・Δp': 1 m²/s² = 2^10
FX_CONST uint32_t SA_COEFFICIENT_SHIFT = 16;   // 係数: 1 = 2^16
FX_CONST uint32_t SA_COURANT_MAX = 65535;      // Courant 数(Q16)の上限
FX_CONST uint32_t SA_SCALE_ONE = 32768;        // 上限の倍率(Q15)の 1
FX_CONST uint32_t SA_RATIO_SHIFT = 15;         // 浮力の温度の比(Q15)
FX_CONST uint32_t SA_RATIO_MAX = 4u << 15;     // 浮力の温度の比の上限(基準の 1/5 より冷たいセルで止める)
FX_CONST int32_t SA_PRESSURE_LIMIT = 1 << 29;  // p'・q の止める値(int32 の溢れを避ける。約 ±52 万 m²/s²)
FX_CONST int32_t SA_DIFFERENCE_LIMIT =
    1 << 22;  // 面の両側の圧の差の止める値(約 4096 m²/s²。それより大きい差は 1 小刻みで風の上限を越えるので同じ)

// --- 係数(世界で 1 組。CPU が SaMakeParams で作る)---
struct SaParams {
    // --- 面の速さ(②)---
    int32_t dtOverDx;               // dt ÷ dx(s/m)× 2^16
    int32_t gravityDt;              // g × dt(Q20 の m/s)
    uint32_t referenceTemperature;  // 浮力の基準の温度(1/16 K = 世界の大気)
    int32_t divergenceDamping;      // α × 2^16(② の圧に α × 前の Δp' を足す)
    int32_t drag;                   // γ × dt × 2^16
    int32_t restSpeed;              // 静止の丸め(Q20 の m/s)
    int32_t speedCap;               // 風の上限(Q20 の m/s)

    // --- 圧のずれ(④)---
    int32_t soundSquaredDtOverDx;  // c̃² × dt ÷ dx(m/s)× 2^16
    int32_t pressureRelax;         // β × dt × 2^16
    int32_t oscillationRelax;      // η × dt × 2^16
    int32_t memoryKeep;            // (1 − dt ÷ τ)× 2^16(τ = 0 なら 0 = q を持たない)
};

// --- 整数の小さな道具 ---

// value × factor ÷ 2^shift(床への丸め。64bit の掛け算と算術シフトだけ)
FX_FN int32_t SaScale(int32_t value, int32_t factor, uint32_t shift) {
    return (int32_t)(((int64_t)value * (int64_t)factor) >> shift);
}

FX_FN int32_t SaClamp(int32_t value, int32_t low, int32_t high) {
    return value < low ? low : (value > high ? high : value);
}

FX_FN uint32_t SaMagnitude(int32_t value) {
    return value < 0 ? (uint32_t)(-value) : (uint32_t)value;
}

// --- ② 面の速さ ---

// ② が使う圧 = p' + α × 前の小刻みの Δp'(発散の減衰。α = 0 なら p' そのもの)
FX_FN int32_t SaDampedPressure(FX_IN(SaParams) params, int32_t pressure, int32_t previousChange) {
    return SaClamp(pressure + SaScale(previousChange, params.divergenceDamping, SA_COEFFICIENT_SHIFT),
                   -SA_PRESSURE_LIMIT, SA_PRESSURE_LIMIT);
}

// 浮力の加速の dt 倍(上向きが正・Q20 の m/s)= g dt (1 − T基準 / T)。温度だけ(気体の重さの違いは入れない = 試作と同じ)
FX_FN int32_t SaBuoyancyDt(FX_IN(SaParams) params, uint32_t temperature) {
    const uint32_t safeTemperature = temperature < 1u ? 1u : temperature;
    const bool warmer = safeTemperature >= params.referenceTemperature;
    const uint32_t difference = warmer ? safeTemperature - params.referenceTemperature
                                       : params.referenceTemperature - safeTemperature;
    uint32_t ratio = (difference << SA_RATIO_SHIFT) / safeTemperature;  // 温度は u16 なので 2^31 に収まる
    ratio = ratio > SA_RATIO_MAX ? SA_RATIO_MAX : ratio;

    const int32_t magnitude = (int32_t)(((uint64_t)(uint32_t)params.gravityDt * (uint64_t)ratio) >> SA_RATIO_SHIFT);
    return warmer ? magnitude : -magnitude;
}

// 面の加速の dt 倍 = −(p'隣 − p'自分)× dt/dx(+ 縦の面なら両側の浮力の平均)。圧は SaDampedPressure の値。
// dt/dx は細かいレベルで大きくなる(× 2^k)。差を SA_DIFFERENCE_LIMIT で止めるので k ≤ 3 まで int32 に収まる
FX_FN int32_t SaFaceAccelerationDt(FX_IN(SaParams) params, int32_t myPressure, int32_t neighborPressure, bool vertical,
                                   uint32_t myTemperature, uint32_t neighborTemperature) {
    // Q10 × Q16 → Q20: シフトは 10 + 16 − 20 = 6
    const int32_t difference = SaClamp(neighborPressure - myPressure, -SA_DIFFERENCE_LIMIT, SA_DIFFERENCE_LIMIT);
    int32_t accelerationDt = -SaScale(difference, params.dtOverDx,
                                      SA_PRESSURE_SHIFT + SA_COEFFICIENT_SHIFT - SA_SPEED_SHIFT);
    if (vertical)
        accelerationDt += (SaBuoyancyDt(params, myTemperature) + SaBuoyancyDt(params, neighborTemperature)) / 2;

    return accelerationDt;
}

// 面の速さを 1 小刻み進める: 運ぶ(自分の軸の風上の面との差)+ 加速 − 抵抗 → 上限 → 静止の丸め
FX_FN int32_t SaAdvanceFace(FX_IN(SaParams) params, int32_t speed, int32_t accelerationDt, int32_t upwindSpeed) {
    const int32_t gradient = speed > 0 ? speed - upwindSpeed : upwindSpeed - speed;
    // u × 勾配(Q20 × Q20 → Q20)× dt/dx(Q16)
    const int32_t carried = (int32_t)(((((int64_t)speed * (int64_t)gradient) >> SA_SPEED_SHIFT) *
                                       (int64_t)params.dtOverDx) >>
                                      SA_COEFFICIENT_SHIFT);
    int32_t next = SaClamp(speed - carried + accelerationDt, -2 * params.speedCap, 2 * params.speedCap);
    next -= SaScale(next, params.drag, SA_COEFFICIENT_SHIFT);
    next = SaClamp(next, -params.speedCap, params.speedCap);

    return (int32_t)SaMagnitude(next) < params.restSpeed ? 0 : next;
}

// --- ③ 面を通る量と上限 ---

// 面の Courant 数(Q16)= |u| × dt/dx。両側が同じ速さの値から同じ整数を出す
FX_FN uint32_t SaCourant(FX_IN(SaParams) params, int32_t speed) {
    const uint64_t courant = ((uint64_t)SaMagnitude(speed) * (uint64_t)(uint32_t)params.dtOverDx) >> SA_SPEED_SHIFT;
    return courant > (uint64_t)SA_COURANT_MAX ? SA_COURANT_MAX : (uint32_t)courant;
}

// 面を通る気体の量 = 上流の気体 × Courant × 倍率(量は 16bit まで = ページの量の単位。65535 × 65535 は 32bit に収まる)
FX_FN uint32_t SaFaceFlux(uint32_t upstreamGas, uint32_t courant, uint32_t scale) {
    return (((upstreamGas * courant) >> 16u) * scale) >> 15u;
}

// 1 セルの出る(入る)合計に対する上限の倍率(Q15)。合計が中身(器の残り)以下なら 1
FX_FN uint32_t SaLimitScale(uint32_t available, uint32_t total) {
    return total > available ? (available << 15u) / total : SA_SCALE_ONE;
}

// 面の倍率 = min(上流の出る倍率, 下流の入る倍率)(両側が同じ値を出す)
FX_FN uint32_t SaFaceScale(uint32_t upstreamOutScale, uint32_t downstreamInScale) {
    return upstreamOutScale < downstreamInScale ? upstreamOutScale : downstreamInScale;
}

// --- ④ 圧のずれ・温度 ---

struct SaPressureState {
    int32_t pressure;        // p'(Q10)
    int32_t oscillation;     // q = p' − p̄(Q10)
    int32_t previousChange;  // この小刻みの Δp'(次の ② の α が読む。Q10)
};

// p' −= c̃² dt div(u)/dx + β dt p' + η dt q / q ← (q + Δp')(1 − dt/τ)。開いていない(気体の無い)セルは 0。
// divergence = Σ(+ 側の面の u − − 側の面の u)(Q20 の m/s)
FX_FN SaPressureState SaAdvancePressure(FX_IN(SaParams) params, SaPressureState state, int32_t divergence, bool open) {
    SaPressureState next;
    next.pressure = 0;
    next.oscillation = 0;
    next.previousChange = 0;
    if (!open)
        return next;

    // Q20 × Q16 → Q10: シフトは 20 + 16 − 10 = 26
    const int32_t compression = SaScale(divergence, params.soundSquaredDtOverDx,
                                        SA_SPEED_SHIFT + SA_COEFFICIENT_SHIFT - SA_PRESSURE_SHIFT);
    const int32_t relax = SaScale(state.pressure, params.pressureRelax, SA_COEFFICIENT_SHIFT);
    const int32_t settle = SaScale(state.oscillation, params.oscillationRelax, SA_COEFFICIENT_SHIFT);
    next.pressure = SaClamp(state.pressure - compression - relax - settle, -SA_PRESSURE_LIMIT, SA_PRESSURE_LIMIT);
    next.previousChange = next.pressure - state.pressure;
    next.oscillation = SaClamp(
        SaScale(state.oscillation + next.previousChange, params.memoryKeep, SA_COEFFICIENT_SHIFT), -SA_PRESSURE_LIMIT,
        SA_PRESSURE_LIMIT);

    return next;
}

// 温度を風上から混ぜる: heatIn = Σ 入る面の(Courant ÷ 16)×(T隣 − T)・courantIn = Σ 入る面の(Courant ÷ 16)。
// 和が 1(4096)を超えたら和で割る(風上の混ぜ。振動しない)。熱は保存しない(D-709 の帳簿は液体・押す物質・体のエネルギーだけ)
FX_FN uint32_t SaMixTemperature(uint32_t temperature, int32_t heatIn, uint32_t courantIn) {
    const int32_t divisor = (int32_t)(courantIn < 4096u ? 4096u : courantIn);
    return (uint32_t)SaClamp((int32_t)temperature + heatIn / divisor, 0, 65535);
}

FX_FN int32_t SaHeatIn(uint32_t courant, uint32_t myTemperature, uint32_t neighborTemperature) {
    return (int32_t)(courant >> 4u) * ((int32_t)neighborTemperature - (int32_t)myTemperature);
}

// --- ページの面に f16 で持つ(T-1651・ADR-0644・design-gpuworld-pages §2)---
// 面の速さ(面 D)・q と前の Δp'(面 C)は値そのものを f16 に詰める(最も近い f16。f16_pack.hlsli)。
// p'(面 D)は値そのものではなく「ページの基準の値からのずれ」を f16 に詰める: 閉じた部屋に圧が溜まった所(p' が 150 m²/s² 以上)では
// f16 の刻み(p' 1000 の近くで 0.5)が静水の釣り合いの差(温度の層で 1 セルあたり 0.5 m²/s² 前後)より粗く、部屋がいつまでも
// 静かにならない(soft_air_test の温度の層の部屋で測った・T-1651)。基準の値はページごとの int32 で、小刻みの初めのページの
// 最初のセル(ページの中の番号 0)の p'(読みのページの値)= どのスレッドも同じ値を読める。基準の置き場(ページの見出しの隣の 4 B)は
// 段 2(T-1652)で決める。基準 0 で呼べば値そのものを詰める形と同じ。
FX_FN uint32_t SaSpeedBits(int32_t speed) {
    return F16NearestFromFixed(speed, SA_SPEED_SHIFT);
}

FX_FN int32_t SaSpeedFromBits(uint32_t bits) {
    return FixedFromF16Bits(bits, SA_SPEED_SHIFT);
}

// q・前の Δp'(Q10)
FX_FN uint32_t SaPressureBits(int32_t value) {
    return F16NearestFromFixed(value, SA_PRESSURE_SHIFT);
}

FX_FN int32_t SaPressureFromBits(uint32_t bits) {
    return FixedFromF16Bits(bits, SA_PRESSURE_SHIFT);
}

// p'(Q10)をページの基準の値 pageBase からのずれで。p' と基準は ±SA_PRESSURE_LIMIT の内なので差は int32 に収まる
FX_FN uint32_t SaPagePressureBits(int32_t pressure, int32_t pageBase) {
    return F16NearestFromFixed(pressure - pageBase, SA_PRESSURE_SHIFT);
}

FX_FN int32_t SaPagePressureFromBits(uint32_t bits, int32_t pageBase) {
    return SaClamp(pageBase + SaPressureFromBits(bits), -SA_PRESSURE_LIMIT, SA_PRESSURE_LIMIT);
}

#ifdef __cplusplus
// --- 係数を世界の値から整数だけで作る(CPU だけ)---
struct SaWorldValues {
    uint32_t ticksPerSecond = 60;
    uint32_t substeps = 1;                       // 1 刻みの小刻みの数(c̃ dt / dx ≤ 1/√3)
    uint32_t cellMillimeters = 500;              // dx
    uint32_t soundMillimetersPerSecond = 15000;  // c̃(D-714)
    uint32_t gravityMillimetersPerSecondSquared = 9810;
    uint32_t referenceTemperature = 293 * 16;        // 1/16 K
    uint32_t divergenceDampingMilli = 120;           // α(C-2b の一旦の決定)
    uint32_t dragMilliPerSecond = 0;                 // γ
    uint32_t restSpeedMillimetersPerSecond = 2;      // 静止の丸め(試作と同じ 0.002 m/s)
    uint32_t pressureRelaxMilliPerSecond = 0;        // β
    uint32_t oscillationRelaxMilliPerSecond = 2000;  // η 2/s(C-2b の一旦の決定)
    uint32_t memoryMilliseconds = 1000;              // τ 1 s(C-2b の一旦の決定)
};

constexpr int32_t SaPerSubstep(uint64_t numerator, uint64_t perSecondDivisor) {
    return (int32_t)((numerator + perSecondDivisor / 2) / perSecondDivisor);
}

constexpr SaParams SaMakeParams(const SaWorldValues& world) {
    const uint64_t substepsPerSecond = uint64_t{world.ticksPerSecond} * world.substeps;
    const uint64_t one = uint64_t{1} << SA_COEFFICIENT_SHIFT;
    const uint64_t speedOne = uint64_t{1} << SA_SPEED_SHIFT;
    const uint64_t sound = world.soundMillimetersPerSecond;

    SaParams params{};
    // dt/dx = 1000 / (n × dx_mm)
    params.dtOverDx = SaPerSubstep(one * 1000, substepsPerSecond * world.cellMillimeters);
    params.gravityDt = SaPerSubstep(world.gravityMillimetersPerSecondSquared * speedOne, substepsPerSecond * 1000);
    params.referenceTemperature = world.referenceTemperature;
    params.divergenceDamping = SaPerSubstep(world.divergenceDampingMilli * one, 1000);
    params.drag = SaPerSubstep(world.dragMilliPerSecond * one, substepsPerSecond * 1000);
    params.restSpeed = SaPerSubstep(world.restSpeedMillimetersPerSecond * speedOne, 1000);

    // 風の上限 = min(2 c̃, dx / dt)
    const uint64_t cellPerSubstep = uint64_t{world.cellMillimeters} * substepsPerSecond;
    const uint64_t capMillimeters = 2 * sound < cellPerSubstep ? 2 * sound : cellPerSubstep;
    params.speedCap = SaPerSubstep(capMillimeters * speedOne, 1000);

    // c̃² dt / dx(m/s)= c_mm² / (1000 × n × dx_mm)
    params.soundSquaredDtOverDx = SaPerSubstep(sound * sound * one, 1000 * substepsPerSecond * world.cellMillimeters);
    params.pressureRelax = SaPerSubstep(world.pressureRelaxMilliPerSecond * one, substepsPerSecond * 1000);
    params.oscillationRelax = SaPerSubstep(world.oscillationRelaxMilliPerSecond * one, substepsPerSecond * 1000);
    params.memoryKeep = world.memoryMilliseconds == 0
                            ? 0
                            : (int32_t)one - SaPerSubstep(one * 1000, substepsPerSecond * world.memoryMilliseconds);

    return params;
}
#endif

SA_NAMESPACE_END

#endif  // BICAMERAL_SOFT_AIR_HLSLI
