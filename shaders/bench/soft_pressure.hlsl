// soft_pressure.hlsl — 新しい 48 B のセルの頁(8³・5 枚の面の
// SoA。ADR-0548)の上で、空気の柔らかい圧(D-714)を試す捨てる試作 (T-1431 =
// C-2。design-cells
// §3)。木なしの一様な格子で、全部の頁が起きて毎小刻み計算する。呼ぶ順と場面は
// tests/gpu_soft_pressure_bench.cpp。
//
// 段(1 グループ = 1 頁 = 512 スレッド・1 スレッド = 1 セル。読みの頁 →
// 書きの頁。小刻みごとに入れ替える):
//   ① SpOpenDoor: 命令「扉を開ける」= 扉のセルの面の塞がりの印(面 E の印 bit
//   0〜2 = + 側の面)を消す ① SpBlast:    出来事「爆風」=
//   半径の中の開いた面の気体の速さに一瞬の押し Δu = 強さ ÷ r² × 向き
//   を足す(§3.4) ② SpFace:     気体の面の速さ u(f16)= 前の u − dt × (p'隣 −
//   p'自分)/dx + 浮力 − 運ぶ(自分の軸の風上)− 抵抗。上限・静止の丸め ③ SpLimit:
//   気体の出る倍率・入る倍率(Q15) ④ SpApply:    6
//   面の気体の包み(物質ごと・整数・両側が同じ式)・温度を風上から運ぶ・p' −= c̃²
//   dt div(u) − β dt p'
// 前進–後退: ② は小刻みの初めの p'、④ は ② が書いた新しい u を使う。p'
// の減らし方は 3 つを試す(値は bench から):
//   β(p' を 0 へ戻す。design-cells §3.1 の形)/ α(発散の減衰: ② の p' に α ×
//   前の小刻みの Δp' を足す。音の揺れだけを減らす)/ γ(u の抵抗)
// Δp'(前の小刻みの p' の変わり)は面 C の余り(温度の上の 16 bit)に f16 で持つ。
// T-1433(C-2b): 4 つ目の η(圧の揺れの成分だけを戻す): p̄ = p' をゆっくり(時定数 τ)追う値、q = p' − p̄ として
//   ④ で p' −= η dt q。止まった状態(静水圧の釣り合い・閉じた部屋の一様な圧・定常の流れ)は q = 0 なので何もしない。
//   q は面 C の余りの 2 語目の下 16 bit に f16 で持つ(q を持てば p̄ の f16 の丸めで p̄ が p' の手前で止まらない)。
// 計測専用なので浮動小数点を使ってよい(shaders/bench/。シミュのコードではない =
// tools/float_check の外)。 簡単にした所(試作): 面の開きは 0 か
// 1(両側に空きがあり印が無い)・液体と固い物の割合の変化の項(§3.1 の 2
// つ目)は無い・
// 爆風の遮り(光線)は無い・気体の重さの違い(煙の密度)は浮力に入れない(温度だけ)・頁の変化の最大(眠り)は
// bench が読み戻して数える。
#include "common/f16_pack.hlsli"

// f16 に詰める共通の決まり(最も近い値。T-1560・ADR-0604。前は f32tof16 のまま = この機械では 0 へ向かう丸めと同じ減り方)
uint ToHalfNearest(float value) {
    return F16NearestFromF32Bits(asuint(value));
}


RWByteAddressBuffer pagesRead : register(u0);
RWByteAddressBuffer pagesWrite : register(u1);
RWByteAddressBuffer limits
    : register(u2); // 1 セル u32: 出る倍率(下 16 bit)・入る倍率(上 16
                    // bit)。Q15(32768 = 1)
RWByteAddressBuffer stats
    : register(u3); // [0] 枠が足りず入れられなかった包みの数

cbuffer SpConstants : register(b0) {
  uint pagesX;
  uint pagesY;
  uint pagesZ;
  uint scene;

  float dtOverDx;             // 小刻みの dt ÷ dx(s/m)
  float soundSquaredDtOverDx; // c̃² × dt ÷ dx(m/s)
  float pressureRelax;        // β × dt(0〜1)
  float divergenceDamping;    // α(無次元)
  float velocityDrag;         // γ × dt(0〜1)
  float gravityDt;            // g × dt(m/s)
  float restSpeed;            // 静止の丸め(m/s)
  float speedCap;             // 風の上限(m/s)

  uint referenceTemperature; // 1/16 K(浮力の基準 = 世界の大気)
  float initialPressure;     // 場面の圧の高い部屋の p'(m²/s²)
  float cellMeters;          // dx(m)
  float blastStrength;       // 爆風の強さ(m³/s。Δu = 強さ ÷ r²)

  float blastX; // 爆風の中心(m)
  float blastY;
  float blastZ;
  float blastRadius; // m
  uint seed;
  float oscillationRelax; // η × dt(圧の揺れの成分 q = p' − p̄ を 0 へ。T-1433)
  float memoryRate;       // dt ÷ τ(p̄ が p' を追う速さ)
  uint padding2;
};

StructuredBuffer<uint4> substances : register(t0); // x 相(1 固い・4 気体)

static const uint SP_PAGE_BYTES = 24576;
static const uint SP_PLANE_A = 0;    // 物質 ID u8 × 8
static const uint SP_PLANE_B = 4096; // 量 u16 × 8
static const uint SP_PLANE_C =
    12288; // 温度 u16 + 余り(上の 16 bit に Δp' の f16)
static const uint SP_PLANE_D =
    16384; // 気体の面の速さ f16 × 3 + 圧のずれ p' f16
static const uint SP_PLANE_E =
    20480; // 液体の面の速さ f16 × 3 + 印 u16(bit 0〜2 = + 側の面の塞がり)
static const uint SP_FULL = 60000; // 量の 1.0(ADR-0548 の 3)
static const uint SP_CAP = 65535;
static const uint SP_SCALE_ONE = 32768;

static const uint SP_PHASE_SOLID = 1;
static const uint SP_PHASE_LIQUID = 3;
static const uint SP_PHASE_GAS = 4;

static const uint SP_WALL = 1;  // 壁の物質 ID
static const uint SP_SMOKE = 6; // 煙の物質 ID

static const int3 SP_FACE_OFFSETS[6] = {int3(1, 0, 0),  int3(0, 1, 0),
                                        int3(0, 0, 1),  int3(-1, 0, 0),
                                        int3(0, -1, 0), int3(0, 0, -1)};

// --- 番地
// ---------------------------------------------------------------------------------------------
uint3 CellsSize() { return uint3(pagesX, pagesY, pagesZ) * 8u; }

uint CellSlot(uint3 cell) {
  const uint3 page = cell >> 3u;
  const uint3 local = cell & 7u;
  return ((page.z * pagesY + page.y) * pagesX + page.x) * 512u +
         (local.z * 8u + local.y) * 8u + local.x;
}

uint PlaneAddress(uint slot, uint plane, uint stride) {
  return (slot >> 9u) * SP_PAGE_BYTES + plane + (slot & 511u) * stride;
}

bool Inside(int3 cell) {
  return all(cell >= 0) && all(cell < (int3)CellsSize());
}

// --- 枠
// -----------------------------------------------------------------------------------------------
uint IdAt(uint2 ids, uint slot) {
  const uint word = slot < 4u ? ids.x : ids.y;
  return (word >> ((slot & 3u) * 8u)) & 0xFFu;
}

uint AmountAt(uint4 amounts, uint slot) {
  const uint word =
      slot < 2u ? amounts.x
                : (slot < 4u ? amounts.y : (slot < 6u ? amounts.z : amounts.w));
  return (word >> ((slot & 1u) * 16u)) & 0xFFFFu;
}

struct SpSummary {
  uint gas;    // 気体の量の和(空きに対する濃さ)
  uint filled; // 固い物・粒・液体の量の和
};

SpSummary Summarize(uint2 ids, uint4 amounts) {
  SpSummary summary;
  summary.gas = 0;
  summary.filled = 0;
  [unroll] for (uint slot = 0; slot < 8u; ++slot) {
    const uint id = IdAt(ids, slot);
    if (id == 0u)
      continue;

    const uint amount = AmountAt(amounts, slot);
    if (substances[id].x == SP_PHASE_GAS)
      summary.gas += amount;
    else
      summary.filled += amount;
  }

  return summary;
}

SpSummary LoadSummary(RWByteAddressBuffer pages, uint slot) {
  return Summarize(pages.Load2(PlaneAddress(slot, SP_PLANE_A, 8u)),
                   pages.Load4(PlaneAddress(slot, SP_PLANE_B, 16u)));
}

bool IsOpen(SpSummary summary) { return summary.filled < SP_FULL; }

// --- f16 の欄
// ------------------------------------------------------------------------------------------
uint HalfBitsAt(uint2 d, uint axis) {
  return axis == 0u ? (d.x & 0xFFFFu)
                    : (axis == 1u ? (d.x >> 16u) : (d.y & 0xFFFFu));
}

float FaceSpeed(uint2 d, uint axis) { return f16tof32(HalfBitsAt(d, axis)); }

float PressureOf(uint2 d) { return f16tof32(d.y >> 16u); }

uint FaceMarks(uint2 e) { return (e.y >> 16u) & 7u; }

// ② が使う圧 = p' + α × 前の小刻みの Δp'(発散の減衰。α = 0 なら p' そのもの)
float DampedPressure(uint2 d, uint2 c) {
  return PressureOf(d) + divergenceDamping * f16tof32(c.x >> 16u);
}

// 浮力の加速の dt 倍(+y 向き)。g × (1 − T基準 /
// T)(温度だけ。気体の重さは入れない)
float BuoyancyDt(uint temperature) {
  return gravityDt *
         (1.0f - (float)referenceTemperature / (float)max(temperature, 1u));
}

// 面の Courant 数(Q16)。両側が同じビットから同じ整数を出す
uint Courant(uint halfBits) {
  const float speed = abs(f16tof32(halfBits));
  return (uint)min(speed * dtOverDx * 65535.0f, 65535.0f);
}

uint FaceFlux(uint upstreamGas, uint courant, uint scale) {
  return (((upstreamGas * courant) >> 16u) * scale) >> 15u;
}

uint FaceScale(uint upstreamLimit, uint downstreamLimit) {
  return min(upstreamLimit & 0xFFFFu, downstreamLimit >> 16u);
}

// --- 場面
// -----------------------------------------------------------------------------------------------
// 1〜4: 部屋 2 つ(各 10 m × 3 m × 5 m = 20 × 6 × 10 セル)を扉(幅 1 m・高さ 2
// m)で結ぶ。格子 48 × 8 × 16(6 × 1 × 2 頁)。
//   部屋 A x 1〜20・仕切り x 21(扉のセル z 5〜6・y 1〜4)・部屋 B x 22〜41・床 y
//   0・天井 y 7・壁 z 0 と z 11〜。 1 熱い煙(A は 400 K・煙 0.5・p'
//   は静水圧の釣り合い。扉は閉じている)/ 2 圧の高い空気(A は p' = P0・煙 0.5
//   は印。扉は閉じている)/ 3 静かな部屋(同じ温度・煙なし・扉は開いている)/ 4
//   爆風(扉は開いている・A に煙 0.5 の印。爆風は bench が ① で足す)
// 0: 測る用の大きい格子(外周だけ壁。温度・煙・面の速さ・p' がまだら)
uint Hash(uint3 cell) {
  uint h =
      cell.x * 0x8DA6B343u ^ cell.y * 0xD8163841u ^ cell.z * 0xCB1AB31Fu ^ seed;
  h ^= h >> 15u;
  h *= 0x2C1B3C6Du;
  h ^= h >> 12u;
  return h;
}

bool IsDoorCell(uint3 cell) {
  return cell.x == 21u && (cell.z == 5u || cell.z == 6u) && cell.y >= 1u &&
         cell.y <= 4u;
}

bool IsRoomWall(uint3 cell) {
  if (cell.x == 0u || cell.x >= 42u || cell.y == 0u || cell.y >= 7u ||
      cell.z == 0u || cell.z >= 11u)
    return true;

  return cell.x == 21u && !IsDoorCell(cell);
}

struct SpInitCell {
  uint2 ids;
  uint4 amounts;
  uint temperature;
  float pressure;
  float3 velocity;
  uint marks;
};

SpInitCell SceneCell(uint3 cell) {
  const uint3 size = CellsSize();
  SpInitCell result = (SpInitCell)0;
  result.temperature = referenceTemperature;

  if (scene == 0u) {
    const bool edge = any(cell == 0u) || any(cell + 1u == size);
    if (edge) {
      result.ids.x = SP_WALL;
      result.amounts.x = SP_FULL;
      return result;
    }

    const uint h = Hash(cell);
    result.ids.x = SP_SMOKE;
    result.amounts.x = 10000u + h % 30000u;
    result.temperature = referenceTemperature - 320u + (h >> 8u) % 640u;
    result.velocity =
        (float3(h & 255u, (h >> 8u) & 255u, (h >> 16u) & 255u) / 255.0f) *
            6.0f -
        3.0f;
    result.pressure = ((float)((h >> 24u) & 255u) / 255.0f) * 10.0f - 5.0f;
    return result;
  }

  if (IsRoomWall(cell)) {
    result.ids.x = SP_WALL;
    result.amounts.x = SP_FULL;
    return result;
  }

  const bool roomA = cell.x <= 21u;
  if (IsDoorCell(cell) && (scene == 1u || scene == 2u))
    result.marks = 1u; // +x の面が閉じている(扉)
  if (!roomA || scene == 3u)
    return result;

  if (scene == 1u || scene == 2u || scene == 4u) {
    result.ids.x = SP_SMOKE;
    result.amounts.x = 30000u;
  }

  if (scene == 1u) {
    result.temperature = 6400u; // 400 K
    // 静水圧の釣り合い: (p'(y+1) − p'(y)) / dx = 浮力。部屋の平均を 0 に
    const float buoyancy = 9.81f * (1.0f - (float)referenceTemperature /
                                               (float)result.temperature);
    result.pressure = buoyancy * cellMeters * ((float)cell.y - 3.5f);
  } else if (scene == 2u) {
    result.pressure = initialPressure;
  }

  return result;
}

[numthreads(8, 8, 8)] void SpInit(uint3 cell : SV_DispatchThreadID) {
  const SpInitCell init = SceneCell(cell);
  const uint slot = CellSlot(cell);
  const uint2 c = uint2(init.temperature, 0);
  const uint2 d =
      uint2(ToHalfNearest(init.velocity.x) | (ToHalfNearest(init.velocity.y) << 16u),
            ToHalfNearest(init.velocity.z) | (ToHalfNearest(init.pressure) << 16u));
  const uint2 e = uint2(0, init.marks << 16u);

  pagesRead.Store2(PlaneAddress(slot, SP_PLANE_A, 8u), init.ids);
  pagesRead.Store4(PlaneAddress(slot, SP_PLANE_B, 16u), init.amounts);
  pagesRead.Store2(PlaneAddress(slot, SP_PLANE_C, 8u), c);
  pagesRead.Store2(PlaneAddress(slot, SP_PLANE_D, 8u), d);
  pagesRead.Store2(PlaneAddress(slot, SP_PLANE_E, 8u), e);
  pagesWrite.Store2(PlaneAddress(slot, SP_PLANE_A, 8u), init.ids);
  pagesWrite.Store4(PlaneAddress(slot, SP_PLANE_B, 16u), init.amounts);
  pagesWrite.Store2(PlaneAddress(slot, SP_PLANE_C, 8u), c);
  pagesWrite.Store2(PlaneAddress(slot, SP_PLANE_D, 8u), d);
  pagesWrite.Store2(PlaneAddress(slot, SP_PLANE_E, 8u), e);
  limits.Store(slot * 4u, SP_SCALE_ONE | (SP_SCALE_ONE << 16u));
  if (all(cell == 0u))
    stats.Store(0, 0u);
}

    // --- ① 命令: 扉を開ける
    // ----------------------------------------------------------------------------------
        [numthreads(8, 8, 8)] void SpOpenDoor(
            uint3 cell : SV_DispatchThreadID) {
  if (!IsDoorCell(cell))
    return;

  const uint address = PlaneAddress(CellSlot(cell), SP_PLANE_E, 8u) + 4u;
  pagesRead.Store(address, pagesRead.Load(address) & 0x0000FFFFu);
  pagesWrite.Store(address, pagesWrite.Load(address) & 0x0000FFFFu);
}

// 面が開いているか: 両側に空きがあり、自分の + 側の面の印が無い
bool FaceOpen(uint3 cell, uint axis, SpSummary me, uint myMarks) {
  int3 offset = int3(0, 0, 0);
  offset[axis] = 1;
  const int3 neighbor = (int3)cell + offset;
  if (!Inside(neighbor) || !IsOpen(me) || ((myMarks >> axis) & 1u) != 0u)
    return false;

  return IsOpen(LoadSummary(pagesRead, CellSlot((uint3)neighbor)));
}

// --- ① 出来事:
// 爆風(§3.4。一瞬の押しを面の速さへ。その後は柔らかい圧が広げる)-------------------------------
[numthreads(8, 8, 8)] void SpBlast(uint3 cell : SV_DispatchThreadID) {
  const uint slot = CellSlot(cell);
  const SpSummary me = LoadSummary(pagesRead, slot);
  const uint marks =
      FaceMarks(pagesRead.Load2(PlaneAddress(slot, SP_PLANE_E, 8u)));
  const uint address = PlaneAddress(slot, SP_PLANE_D, 8u);
  const uint2 d = pagesRead.Load2(address);
  float3 u = float3(FaceSpeed(d, 0u), FaceSpeed(d, 1u), FaceSpeed(d, 2u));
  bool changed = false;

  [unroll] for (uint axis = 0; axis < 3u; ++axis) {
    if (!FaceOpen(cell, axis, me, marks))
      continue;

    float3 face = ((float3)cell + 0.5f) * cellMeters;
    face[axis] += 0.5f * cellMeters;
    const float3 toFace = face - float3(blastX, blastY, blastZ);
    const float distance = length(toFace);
    if (distance >= blastRadius)
      continue;

    const float squared = max(distance * distance, cellMeters * cellMeters);
    const float push = blastStrength / squared *
                       (distance > 0.0f ? toFace[axis] / distance : 0.0f);
    u[axis] = clamp(u[axis] + push, -speedCap, speedCap);
    changed = true;
  }

  if (changed)
    pagesRead.Store2(address, uint2(ToHalfNearest(u.x) | (ToHalfNearest(u.y) << 16u),
                                    ToHalfNearest(u.z) | (d.y & 0xFFFF0000u)));
}

// --- ② 面の段: 気体の面の速さ
// -------------------------------------------------------------------------------
float AdvanceFace(float u, float accelerationDt, float upwind) {
  const float gradient = u > 0.0f ? u - upwind : upwind - u;
  float next = u - dtOverDx * u * gradient + accelerationDt;
  next -= next * velocityDrag;
  next = clamp(next, -speedCap, speedCap);
  return abs(next) < restSpeed ? 0.0f : next;
}

[numthreads(8, 8, 8)] void SpFace(uint3 cell : SV_DispatchThreadID) {
  const uint slot = CellSlot(cell);
  const SpSummary me = LoadSummary(pagesRead, slot);
  const uint2 d = pagesRead.Load2(PlaneAddress(slot, SP_PLANE_D, 8u));
  const uint2 c = pagesRead.Load2(PlaneAddress(slot, SP_PLANE_C, 8u));
  const uint marks =
      FaceMarks(pagesRead.Load2(PlaneAddress(slot, SP_PLANE_E, 8u)));
  const float myPressure = DampedPressure(d, c);
  const float myBuoyancy = BuoyancyDt(c.x & 0xFFFFu);

  float next[3] = {0.0f, 0.0f, 0.0f};
  [unroll] for (uint axis = 0; axis < 3u; ++axis) {
    if (!FaceOpen(cell, axis, me, marks))
      continue;

    int3 offset = int3(0, 0, 0);
    offset[axis] = 1;
    const uint neighborSlot = CellSlot((uint3)((int3)cell + offset));
    const uint2 dn =
        pagesRead.Load2(PlaneAddress(neighborSlot, SP_PLANE_D, 8u));
    const uint2 cn =
        pagesRead.Load2(PlaneAddress(neighborSlot, SP_PLANE_C, 8u));

    float accelerationDt = -(DampedPressure(dn, cn) - myPressure) * dtOverDx;
    if (axis == 1u)
      accelerationDt += 0.5f * (myBuoyancy + BuoyancyDt(cn.x & 0xFFFFu));

    // 運ぶ: 自分の軸の風上の面(− 側の隣の + 面 / + 側の隣の + 面)
    const float u = FaceSpeed(d, axis);
    float upwind = 0.0f;
    const int3 upwindCell = (int3)cell + (u > 0.0f ? -offset : offset);
    if (Inside(upwindCell))
      upwind = FaceSpeed(pagesRead.Load2(PlaneAddress(
                             CellSlot((uint3)upwindCell), SP_PLANE_D, 8u)),
                         axis);

    next[axis] = AdvanceFace(u, accelerationDt, upwind);
  }

  // p' はそのまま写す(④ が書き換える)
  pagesWrite.Store2(PlaneAddress(slot, SP_PLANE_D, 8u),
                    uint2(ToHalfNearest(next[0]) | (ToHalfNearest(next[1]) << 16u),
                          ToHalfNearest(next[2]) | (d.y & 0xFFFF0000u)));
}

// 面の新しい速さのビット(+ 側は自分の欄・− 側は − 側の隣の欄)
uint NewFaceBits(uint3 cell, uint face, uint2 own) {
  const uint axis = face % 3u;
  if (face < 3u)
    return HalfBitsAt(own, axis);

  const int3 neighbor = (int3)cell + SP_FACE_OFFSETS[face];
  if (!Inside(neighbor))
    return 0u;

  return HalfBitsAt(
      pagesWrite.Load2(PlaneAddress(CellSlot((uint3)neighbor), SP_PLANE_D, 8u)),
      axis);
}

// --- ③ 上限の段
// ---------------------------------------------------------------------------------------------
[numthreads(8, 8, 8)] void SpLimit(uint3 cell : SV_DispatchThreadID) {
  const uint slot = CellSlot(cell);
  const SpSummary me = LoadSummary(pagesRead, slot);
  const uint2 own = pagesWrite.Load2(PlaneAddress(slot, SP_PLANE_D, 8u));

  uint outgoing = 0;
  uint incoming = 0;
  [unroll] for (uint face = 0; face < 6u; ++face) {
    const int3 neighbor = (int3)cell + SP_FACE_OFFSETS[face];
    if (!Inside(neighbor))
      continue;

    const uint bits = NewFaceBits(cell, face, own);
    const uint courant = Courant(bits);
    if (courant == 0u)
      continue;

    const bool positive = (bits & 0x8000u) == 0u;
    if ((face < 3u) == positive)
      outgoing += (me.gas * courant) >> 16u;
    else
      incoming +=
          (LoadSummary(pagesRead, CellSlot((uint3)neighbor)).gas * courant) >>
          16u;
  }

  const uint room = me.gas < SP_CAP ? SP_CAP - me.gas : 0u;
  const uint outScale =
      outgoing > me.gas ? (me.gas << 15u) / outgoing : SP_SCALE_ONE;
  const uint inScale =
      incoming > room ? (room << 15u) / incoming : SP_SCALE_ONE;
  limits.Store(slot * 4u, outScale | (inScale << 16u));
}

// --- ④ 当てる段
// ---------------------------------------------------------------------------------------------
struct SpCell {
  uint ids[8];
  uint amounts[8];
};

void AddGas(inout SpCell result, uint id, uint moved, inout uint dropped) {
  bool placed = false;
  [unroll] for (uint k = 0; k < 8u; ++k) {
    if (!placed && result.ids[k] == id) {
      result.amounts[k] += moved;
      placed = true;
    }
  }
  [unroll] for (uint k = 0; k < 8u; ++k) {
    if (!placed && result.ids[k] == 0u) {
      result.ids[k] = id;
      result.amounts[k] = moved;
      placed = true;
    }
  }
  if (!placed)
    ++dropped;
}

void PackCell(SpCell result, out uint2 ids, out uint4 amounts) {
  ids = uint2(0, 0);
  amounts = uint4(0, 0, 0, 0);
  [unroll] for (uint k = 0; k < 8u; ++k) {
    uint id = result.ids[k];
    const uint amount = result.amounts[k];
    if (amount == 0u && id != 0u && substances[id].x == SP_PHASE_GAS)
      id = 0u; // 気体が無くなった枠は空ける
    const uint kept = id == 0u ? 0u : amount;
    if (k < 4u)
      ids.x |= id << ((k & 3u) * 8u);
    else
      ids.y |= id << ((k & 3u) * 8u);
    if (k < 2u)
      amounts.x |= kept << ((k & 1u) * 16u);
    else if (k < 4u)
      amounts.y |= kept << ((k & 1u) * 16u);
    else if (k < 6u)
      amounts.z |= kept << ((k & 1u) * 16u);
    else
      amounts.w |= kept << ((k & 1u) * 16u);
  }
}

[numthreads(8, 8, 8)] void SpApply(uint3 cell : SV_DispatchThreadID) {
  const uint slot = CellSlot(cell);
  const uint2 ids = pagesRead.Load2(PlaneAddress(slot, SP_PLANE_A, 8u));
  const uint4 amounts = pagesRead.Load4(PlaneAddress(slot, SP_PLANE_B, 16u));
  const uint2 c = pagesRead.Load2(PlaneAddress(slot, SP_PLANE_C, 8u));
  const SpSummary me = Summarize(ids, amounts);
  const uint2 own = pagesWrite.Load2(PlaneAddress(slot, SP_PLANE_D, 8u));
  const uint myLimit = limits.Load(slot * 4u);
  const int temperature = (int)(c.x & 0xFFFFu);

  SpCell result;
  [unroll] for (uint k = 0; k < 8u; ++k) {
    result.ids[k] = IdAt(ids, k);
    result.amounts[k] = AmountAt(amounts, k);
  }

  uint dropped = 0;
  int heatIn = 0;          // Σ 入る面の Courant(Q12)× (T隣 − T)
  uint courantIn = 0;      // Σ 入る面の Courant(Q12)
  float divergence = 0.0f; // Σ (u+ − u−)(m/s)

  [unroll] for (uint face = 0; face < 6u; ++face) {
    const int3 neighbor = (int3)cell + SP_FACE_OFFSETS[face];
    if (!Inside(neighbor))
      continue;

    const uint bits = NewFaceBits(cell, face, own);
    divergence += face < 3u ? f16tof32(bits) : -f16tof32(bits);
    const uint courant = Courant(bits);
    if (courant == 0u)
      continue;

    const uint neighborSlot = CellSlot((uint3)neighbor);
    const bool positive = (bits & 0x8000u) == 0u;
    const uint neighborLimit = limits.Load(neighborSlot * 4u);
    if ((face < 3u) == positive) { // 出る
      if (me.gas == 0u)
        continue;

      const uint flux =
          FaceFlux(me.gas, courant, FaceScale(myLimit, neighborLimit));
      [unroll] for (uint k = 0; k < 8u; ++k) {
        const uint id = IdAt(ids, k);
        if (id != 0u && substances[id].x == SP_PHASE_GAS)
          result.amounts[k] -= AmountAt(amounts, k) * flux / me.gas;
      }
      continue;
    }

    // 入る: 温度を風上から(気体の体積の流れで。熱は保存しない =
    // D-709)と、上流の気体を物質ごとに
    const uint nTemperature =
        pagesRead.Load(PlaneAddress(neighborSlot, SP_PLANE_C, 8u)) & 0xFFFFu;
    heatIn += (int)(courant >> 4u) * ((int)nTemperature - temperature);
    courantIn += courant >> 4u;

    const uint2 nIds =
        pagesRead.Load2(PlaneAddress(neighborSlot, SP_PLANE_A, 8u));
    const uint4 nAmounts =
        pagesRead.Load4(PlaneAddress(neighborSlot, SP_PLANE_B, 16u));
    const SpSummary upstream = Summarize(nIds, nAmounts);
    if (upstream.gas == 0u)
      continue;

    const uint flux =
        FaceFlux(upstream.gas, courant, FaceScale(neighborLimit, myLimit));
    [unroll] for (uint j = 0; j < 8u; ++j) {
      const uint id = IdAt(nIds, j);
      if (id == 0u || substances[id].x != SP_PHASE_GAS)
        continue;

      const uint moved = AmountAt(nAmounts, j) * flux / upstream.gas;
      if (moved != 0u)
        AddGas(result, id, moved, dropped);
    }
  }

  uint2 newIds;
  uint4 newAmounts;
  PackCell(result, newIds, newAmounts);

  // 温度: 入る面の Courant の和が 1 を超えたら和で割る(風上の混ぜ。振動しない)
  const int nextTemperature = temperature + heatIn / (int)max(courantIn, 4096u);

  // 圧のずれ: p' −= c̃² dt div(u)/dx − β dt p' − η dt q(壁のセルは 0)
  // q = p' − p̄(揺れの成分)の次: q ← (q + Δp')(1 − dt/τ)
  const float pressure =
      PressureOf(pagesRead.Load2(PlaneAddress(slot, SP_PLANE_D, 8u)));
  const float oscillation = f16tof32(c.y & 0xFFFFu);
  float nextPressure = 0.0f;
  if (IsOpen(me))
    nextPressure = pressure - soundSquaredDtOverDx * divergence -
                   pressureRelax * pressure - oscillationRelax * oscillation;
  const uint pressureBits = ToHalfNearest(nextPressure);
  const float change = f16tof32(pressureBits) - pressure;
  const uint deltaBits = ToHalfNearest(change);
  float nextOscillation = 0.0f;
  if (IsOpen(me))
    nextOscillation = (oscillation + change) * (1.0f - memoryRate);
  const uint oscillationBits = ToHalfNearest(nextOscillation);

  pagesWrite.Store2(PlaneAddress(slot, SP_PLANE_A, 8u), newIds);
  pagesWrite.Store4(PlaneAddress(slot, SP_PLANE_B, 16u), newAmounts);
  pagesWrite.Store2(
      PlaneAddress(slot, SP_PLANE_C, 8u),
      uint2((uint)clamp(nextTemperature, 0, 65535) | (deltaBits << 16u),
            (c.y & 0xFFFF0000u) | oscillationBits));
  pagesWrite.Store(PlaneAddress(slot, SP_PLANE_D, 8u) + 4u,
                   (own.y & 0xFFFFu) | (pressureBits << 16u));
  pagesWrite.Store2(PlaneAddress(slot, SP_PLANE_E, 8u),
                    pagesRead.Load2(PlaneAddress(slot, SP_PLANE_E, 8u)));
  if (dropped != 0u)
    stats.InterlockedAdd(0, dropped);
}
