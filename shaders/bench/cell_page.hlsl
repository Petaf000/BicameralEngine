// cell_page.hlsl — 新しい 48 B のセルの頁(8³・5 枚の面の SoA)の上で、温度だけ / 液体だけ の 1 刻みの費用を測る捨てる試作
// (T-1408 = C-1a・C-1b。design-cells §1.2・§2.2・§7)。木なしの一様な格子で、全部の頁が起きて毎刻み計算する。
// 呼ぶ順と測り方は tests/gpu_cell_page_bench.cpp。頁の面の並び(A 0・B 4096・C 12288・D 16384・E 20480・頁 24576 B)は
// state_field.hlsli の SfPlaceOnPage が登録から出す並びと同じ(bench が起動時に確かめる)。
//
// 段(1 グループ = 1 頁 = 512 スレッド・1 スレッド = 1 セル。読みの頁 → 書きの頁。刻みごとに入れ替える):
//   温度(C-1a)  CpHeat: 6 面の伝導(k = 両側の小さい方)。A と C を読み C を書く
//   液体(C-1b)  CpLiquidFace(②): 液体の面の速さ = 柱の静水圧 + 溢れのばね + 重さで落ちる + 運ぶ(自分の軸の風上)+ 摩擦 + 上限
//               CpLiquidLimit(③): セルの出る合計 → 出る倍率(Q16)
//               CpLiquidApply(④): 6 面の包み(物質ごと・整数)・運ぶ熱・頁の柱の重みの足し上げ(下端を次の刻みの下の頁へ)
//   柱の圧: CP_COLUMN_SCAN = 0 は頁ごとに 1 刻み遅れで渡す(案)/ 1 は毎刻み全体の列を走査する段(CpColumnScan)で比べる
// 量は整数(体積の割合。1.0 = 60000)で両側が同じ式・同じ入力から同じ整数を出す(量はビット単位で保つ)。速さは f32 で計算して f16 で持つ。
// 計測専用なので浮動小数点を使ってよい(shaders/bench/。シミュのコードではない = tools/float_check の外)。
// 簡単にした所(試作): 液体の密度の違いは柱の重みだけ(面の加速は水の密度で割る)・枠の並べ替え(ID の昇順)と溢れの入れない印は無い
// (場面は 3 種まで)・頁の変化の最大(眠り)は計算しない。
#include "common/f16_pack.hlsli"

// f16 に詰める共通の決まり(最も近い値。T-1560・ADR-0604。前は f32tof16 のまま = この機械では 0 へ向かう丸めと同じ減り方)
uint ToHalfNearest(float value) {
    return F16NearestFromF32Bits(asuint(value));
}

#ifndef CP_COLUMN_SCAN
#define CP_COLUMN_SCAN 0
#endif

RWByteAddressBuffer pagesRead : register(u0);
RWByteAddressBuffer pagesWrite : register(u1);
RWByteAddressBuffer limits : register(u2);      // 1 セル u32: 出る倍率(下 16 bit)・入る倍率(上 16 bit)。Q15(32768 = 1)
RWByteAddressBuffer bottomIn : register(u3);    // 頁ごと 64 列: 頁の下端までの柱の重み(前の刻み)
RWByteAddressBuffer bottomOut : register(u4);   // 頁ごと 64 列: この刻みの下端
RWByteAddressBuffer columnHead : register(u5);  // 全体の走査の形: 1 セル u32 の柱の重み(セルの中心)
RWByteAddressBuffer stats : register(u6);       // [0] 枠が足りず入れられなかった包みの数

cbuffer CpConstants : register(b0) {
    uint pagesX;
    uint pagesY;
    uint pagesZ;
    uint scene;
    uint dtOverDxBits;   // f32: dt / dx(1/s ÷ m 当たり)
    uint gravityDtBits;  // f32: g × dt(m/s)
    uint seed;
    uint padding;
};

StructuredBuffer<uint4> substances
    : register(t0);  // x 相・y 伝わりやすさ Q16・z 熱の容量(量 1 当たり)・w 密度 Q8(水 256)

static const uint CP_PAGE_BYTES = 24576;
static const uint CP_PLANE_A = 0;      // 物質 ID u8 × 8
static const uint CP_PLANE_B = 4096;   // 量 u16 × 8
static const uint CP_PLANE_C = 12288;  // 温度 u16 + 余り
static const uint CP_PLANE_D = 16384;  // 気体の面の速さ f16 × 3 + 圧のずれ f16
static const uint CP_PLANE_E = 20480;  // 液体の面の速さ f16 × 3 + 印 u16
// 量の 1.0(セルの体積)= 60000。u16 の残り 5535(約 9 %)は液体の溢れ(押されて詰まる分)の余地。溢れはばねで押し返し、
// 入る側の上限(③)で u16 を超えない(65535 を 1.0 にすると溢れの余地が無い = チケットの「土台に足りないもの」)
static const uint CP_FULL = 60000;
static const uint CP_CAP = 65535;
static const uint CP_SCALE_ONE = 32768;  // 倍率の 1(Q15)

static const uint CP_PHASE_SOLID = 1;
static const uint CP_PHASE_GRANULAR = 2;
static const uint CP_PHASE_LIQUID = 3;

static const uint CP_WALL = 0x80000000u;  // 溢れの量の語の印: 固い物で満ちている
static const uint CP_OVER_STIFFNESS = 8;  // 溢れた量 1 当たりの柱の重み(溢れのばね)

static const int3 CP_FACE_OFFSETS[6] = {int3(1, 0, 0),  int3(0, 1, 0),  int3(0, 0, 1),
                                        int3(-1, 0, 0), int3(0, -1, 0), int3(0, 0, -1)};

// --- 番地 ---------------------------------------------------------------------------------------------
uint3 CellsSize() {
    return uint3(pagesX, pagesY, pagesZ) * 8u;
}

uint PageIndex(uint3 page) {
    return (page.z * pagesY + page.y) * pagesX + page.x;
}

// セルの通し番号 = 頁の番号 × 512 + 頁の中の番号
uint CellSlot(uint3 cell) {
    const uint3 local = cell & 7u;
    return PageIndex(cell >> 3u) * 512u + (local.z * 8u + local.y) * 8u + local.x;
}

uint PlaneAddress(uint slot, uint plane, uint stride) {
    return (slot >> 9u) * CP_PAGE_BYTES + plane + (slot & 511u) * stride;
}

bool Inside(int3 cell) {
    return all(cell >= 0) && all(cell < (int3)CellsSize());
}

// --- 枠 -----------------------------------------------------------------------------------------------
uint IdAt(uint2 ids, uint slot) {
    const uint word = slot < 4u ? ids.x : ids.y;
    return (word >> ((slot & 3u) * 8u)) & 0xFFu;
}

uint AmountAt(uint4 amounts, uint slot) {
    const uint word = slot < 2u ? amounts.x : (slot < 4u ? amounts.y : (slot < 6u ? amounts.z : amounts.w));
    return (word >> ((slot & 1u) * 16u)) & 0xFFFFu;
}

struct CpSummary {
    uint liquid;  // 液体の量の和
    uint solid;   // 固い物・粒の量の和
    uint weight;  // 液体の柱の重み(量 × 密度)
};

CpSummary Summarize(uint2 ids, uint4 amounts) {
    CpSummary summary;
    summary.liquid = 0;
    summary.solid = 0;
    summary.weight = 0;

    [unroll] for (uint slot = 0; slot < 8u; ++slot) {
        const uint id = IdAt(ids, slot);
        if (id == 0u)
            continue;

        const uint amount = AmountAt(amounts, slot);
        const uint4 substance = substances[id];
        if (substance.x == CP_PHASE_LIQUID) {
            summary.liquid += amount;
            summary.weight += (amount * substance.w) >> 8u;
        } else if (substance.x == CP_PHASE_SOLID || substance.x == CP_PHASE_GRANULAR) {
            summary.solid += amount;
        }
    }

    return summary;
}

CpSummary LoadSummary(RWByteAddressBuffer pages, uint slot) {
    return Summarize(pages.Load2(PlaneAddress(slot, CP_PLANE_A, 8u)), pages.Load4(PlaneAddress(slot, CP_PLANE_B, 16u)));
}

uint OverWord(CpSummary summary) {
    const uint filled = summary.liquid + summary.solid;
    const uint over = filled > CP_FULL ? filled - CP_FULL : 0u;
    return over | (summary.solid >= CP_FULL ? CP_WALL : 0u);
}

// --- 面の速さ(f16 を f32 で)----------------------------------------------------------------------------
float HalfAt(uint2 e, uint axis) {
    const uint bits = axis == 0u ? (e.x & 0xFFFFu) : (axis == 1u ? (e.x >> 16u) : (e.y & 0xFFFFu));
    return f16tof32(bits);
}

uint HalfBitsAt(uint2 e, uint axis) {
    return axis == 0u ? (e.x & 0xFFFFu) : (axis == 1u ? (e.x >> 16u) : (e.y & 0xFFFFu));
}

uint2 PackFaces(float3 v, uint marks) {
    return uint2(ToHalfNearest(v.x) | (ToHalfNearest(v.y) << 16u), ToHalfNearest(v.z) | (marks << 16u));
}

// 面の Courant 数(Q16)。両側が同じビットから同じ整数を出す(掛け算 2 回と変換だけ = 縮約の余地が無い)
uint Courant(uint halfBits) {
    const float speed = abs(f16tof32(halfBits));
    return (uint)min(speed * asfloat(dtOverDxBits) * 65535.0f, 65535.0f);
}

// 面を通る液体の量(上流の液体 × Courant × min(上流の出る倍率, 下流の入る倍率))
uint FaceFlux(uint upstreamLiquid, uint courant, uint scale) {
    return (((upstreamLiquid * courant) >> 16u) * scale) >> 15u;
}

uint FaceScale(uint upstreamLimit, uint downstreamLimit) {
    return min(upstreamLimit & 0xFFFFu, downstreamLimit >> 16u);
}

// --- 初め -----------------------------------------------------------------------------------------------
uint Hash(uint3 cell) {
    uint h = cell.x * 0x8DA6B343u ^ cell.y * 0xD8163841u ^ cell.z * 0xCB1AB31Fu ^ seed;
    h ^= h >> 15u;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12u;
    return h;
}

struct CpInitCell {
    uint2 ids;
    uint4 amounts;
    uint temperature;
};

CpInitCell SceneCell(uint3 cell) {
    const uint3 size = CellsSize();
    CpInitCell result;
    result.ids = uint2(0, 0);
    result.amounts = uint4(0, 0, 0, 0);
    result.temperature = 4688;  // 293 K

    if (scene == 0u) {  // 温度: 固い物 3 種がまだら・温度もまだら
        const uint h = Hash(cell);
        result.ids.x = 1u + h % 3u;
        result.amounts.x = CP_FULL;
        result.temperature = 4000u + (h >> 8u) % 4000u;
        return result;
    }

    if (cell.y == 0u) {  // 床
        result.ids.x = 1u;
        result.amounts.x = CP_FULL;
        return result;
    }

    // 1 液体: 片側に水(手前の 1/4 は水と油)を立てて崩す / 3 全部の面が流れる水: 下 3/4 が水で、面の速さはまだら(CpInit)
    if (scene == 1u || scene == 3u) {
        if ((scene == 3u || cell.x < size.x / 2u) && cell.y < size.y * 3u / 4u) {
            result.ids.x = 4u;
            if (cell.z < size.z / 4u) {
                result.ids.x |= 5u << 8u;
                result.amounts.x = 40000u | (20000u << 16u);
            } else {
                result.amounts.x = CP_FULL;
            }
            result.temperature = cell.x < size.x / 4u ? 4600u : 5600u;
        }
        return result;
    }

    // 静かな池: 下半分が満ちた水・その上に一部の水
    if (cell.y < size.y / 2u) {
        result.ids.x = 4u;
        result.amounts.x = CP_FULL;
    } else if (cell.y == size.y / 2u) {
        result.ids.x = 4u;
        result.amounts.x = 30000u;
    }

    return result;
}

[numthreads(8, 8, 8)] void CpInit(uint3 cell : SV_DispatchThreadID) {
    const CpInitCell init = SceneCell(cell);
    const uint slot = CellSlot(cell);
    const uint2 c = uint2(init.temperature, 0);

    pagesRead.Store2(PlaneAddress(slot, CP_PLANE_A, 8u), init.ids);
    pagesRead.Store4(PlaneAddress(slot, CP_PLANE_B, 16u), init.amounts);
    pagesRead.Store2(PlaneAddress(slot, CP_PLANE_C, 8u), c);
    pagesRead.Store2(PlaneAddress(slot, CP_PLANE_D, 8u), uint2(0, 0));
    uint2 faces = uint2(0, 0);
    if (scene == 3u && init.ids.x != 1u && init.ids.x != 0u) {  // まだらの面の速さ ±3 m/s
        const uint h = Hash(cell + uint3(7, 11, 13));
        const float3 v = (float3(h & 255u, (h >> 8u) & 255u, (h >> 16u) & 255u) / 255.0f) * 6.0f - 3.0f;
        faces = PackFaces(v, 0u);
    }

    pagesRead.Store2(PlaneAddress(slot, CP_PLANE_E, 8u), faces);
    pagesWrite.Store2(PlaneAddress(slot, CP_PLANE_A, 8u), init.ids);
    pagesWrite.Store4(PlaneAddress(slot, CP_PLANE_B, 16u), init.amounts);
    pagesWrite.Store2(PlaneAddress(slot, CP_PLANE_C, 8u), c);
    pagesWrite.Store2(PlaneAddress(slot, CP_PLANE_D, 8u), uint2(0, 0));
    pagesWrite.Store2(PlaneAddress(slot, CP_PLANE_E, 8u), faces);
    limits.Store(slot * 4u, CP_SCALE_ONE | (CP_SCALE_ONE << 16u));
    if (all(cell == 0u))
        stats.Store(0, 0u);
}

    // 頁の下端の柱の重みを上から正しく作る(初めだけ。1 スレッド = 世界の 1 列)
    [numthreads(8, 1, 8)] void CpInitBottom(uint3 thread : SV_DispatchThreadID) {
    uint above = 0;
    for (int pageY = (int)pagesY - 1; pageY >= 0; --pageY) {
        for (int y = 7; y >= 0; --y)
            above += LoadSummary(pagesRead, CellSlot(uint3(thread.x, (uint)pageY * 8u + (uint)y, thread.z))).weight;

        const uint3 page = uint3(thread.x >> 3u, (uint)pageY, thread.z >> 3u);
        const uint address = (PageIndex(page) * 64u + (thread.z & 7u) * 8u + (thread.x & 7u)) * 4u;
        bottomIn.Store(address, above);
        bottomOut.Store(address, above);
    }
}

// --- C-1a: 温度だけ -----------------------------------------------------------------------------------
[numthreads(8, 8, 8)] void CpHeat(uint3 cell : SV_DispatchThreadID) {
    const uint slot = CellSlot(cell);
    const uint2 c = pagesRead.Load2(PlaneAddress(slot, CP_PLANE_C, 8u));
    const uint k = substances[pagesRead.Load(PlaneAddress(slot, CP_PLANE_A, 8u)) & 0xFFu].y;
    const int temperature = (int)(c.x & 0xFFFFu);

    int delta = 0;
    [unroll] for (uint face = 0; face < 6u; ++face) {
        const int3 neighbor = (int3)cell + CP_FACE_OFFSETS[face];
        if (!Inside(neighbor))
            continue;

        const uint neighborSlot = CellSlot((uint3)neighbor);
        const uint kn = substances[pagesRead.Load(PlaneAddress(neighborSlot, CP_PLANE_A, 8u)) & 0xFFu].y;
        const int tn = (int)(pagesRead.Load(PlaneAddress(neighborSlot, CP_PLANE_C, 8u)) & 0xFFFFu);
        delta += (int)min(k, kn) * (tn - temperature);
    }

    const int next = clamp(temperature + ((delta + 32768) >> 16), 0, 65535);
    pagesWrite.Store2(PlaneAddress(slot, CP_PLANE_C, 8u), uint2((c.x & 0xFFFF0000u) | (uint)next, c.y));
}

// --- C-1b ②: 液体の面の速さ -------------------------------------------------------------------------------
groupshared uint gsWeight[9 * 8 * 9];  // 番号 (z × 8 + y) × 9 + x。x = 8・z = 8 は + 側の隣の頁の縁
groupshared uint gsOver[9 * 8 * 9];
groupshared uint gsHead[9 * 8 * 9];
groupshared uint gsTop[81];
groupshared uint gsColumn[64];

uint GroupIndex(uint3 local) {
    return (local.z * 8u + local.y) * 9u + local.x;
}

// 頁の上端の柱の重み = 上の頁が前の刻みに書いた下端(上に頁が無ければ 0)
uint TopOf(uint3 page, uint columnX, uint columnZ) {
    if (page.y + 1u >= pagesY || page.x >= pagesX || page.z >= pagesZ)
        return 0u;

    return bottomIn.Load((PageIndex(page + uint3(0, 1, 0)) * 64u + columnZ * 8u + columnX) * 4u);
}

void StoreSummary(uint index, CpSummary summary) {
    gsWeight[index] = summary.weight;
    gsOver[index] = OverWord(summary);
}

// 自分の軸の風上の面の速さ(運ぶ)
float UpwindSpeed(int3 cell, uint axis, float v) {
    int3 offset = int3(0, 0, 0);
    offset[axis] = v > 0.0f ? -1 : 1;
    const int3 neighbor = cell + offset;
    if (!Inside(neighbor))
        return 0.0f;

    return HalfAt(pagesRead.Load2(PlaneAddress(CellSlot((uint3)neighbor), CP_PLANE_E, 8u)), axis);
}

float AdvanceFace(float v, float accelDt, float upwind) {
    const float dtOverDx = asfloat(dtOverDxBits);
    const float gradient = v > 0.0f ? v - upwind : upwind - v;
    float next = v - dtOverDx * v * gradient + accelDt;
    next -= next * (1.0f / 128.0f);       // 摩擦
    const float limit = 1.0f / dtOverDx;  // 1 刻みに 1 セルまで
    next = clamp(next, -limit, limit);
    return abs(next) < 0.001f ? 0.0f : next;  // 静止の丸め
}

[numthreads(8, 8, 8)] void CpLiquidFace(uint3 cell : SV_DispatchThreadID, uint3 local : SV_GroupThreadID,
                                        uint3 group : SV_GroupID, uint flat : SV_GroupIndex) {
    const uint slot = CellSlot(cell);
    const CpSummary me = LoadSummary(pagesRead, slot);
    StoreSummary(GroupIndex(local), me);

    // + 側の隣の頁の縁(x = 8・z = 8)
    if (local.x == 7u) {
        CpSummary edge = (CpSummary)0;
        if (cell.x + 1u < CellsSize().x)
            edge = LoadSummary(pagesRead, CellSlot(cell + uint3(1, 0, 0)));
        StoreSummary(GroupIndex(uint3(8, local.y, local.z)), edge);
    }

    if (local.z == 7u) {
        CpSummary edge = (CpSummary)0;
        if (cell.z + 1u < CellsSize().z)
            edge = LoadSummary(pagesRead, CellSlot(cell + uint3(0, 0, 1)));
        StoreSummary(GroupIndex(uint3(local.x, local.y, 8)), edge);
    }
#if !CP_COLUMN_SCAN
    if (local.y == 7u) {
        gsTop[local.z * 9u + local.x] = TopOf(group, local.x, local.z);
        if (local.x == 7u)
            gsTop[local.z * 9u + 8u] = TopOf(group + uint3(1, 0, 0), 0u, local.z);
        if (local.z == 7u)
            gsTop[8u * 9u + local.x] = TopOf(group + uint3(0, 0, 1), local.x, 0u);
    }
#endif

    GroupMemoryBarrierWithGroupSync();

#if !CP_COLUMN_SCAN
    // 頁の中の 8 段の足し上げ(列ごとに上から)
    if (flat < 80u) {
        const uint columnX = flat % 9u;
        const uint columnZ = flat / 9u;
        const uint x = columnZ == 8u ? flat - 72u : columnX;  // 72〜79 は z = 8 の 8 列
        const uint z = columnZ == 8u ? 8u : columnZ;
        uint above = gsTop[z * 9u + x];
        for (int y = 7; y >= 0; --y) {
            const uint index = GroupIndex(uint3(x, (uint)y, z));
            const uint weight = gsWeight[index];
            gsHead[index] = above + weight / 2u;
            above += weight;
        }
    }

    GroupMemoryBarrierWithGroupSync();
#endif

    const uint2 e = pagesRead.Load2(PlaneAddress(slot, CP_PLANE_E, 8u));
    const float gravityDt = asfloat(gravityDtBits);
    const uint selfIndex = GroupIndex(local);
    const uint selfOver = gsOver[selfIndex];
#if CP_COLUMN_SCAN
    const uint selfHead = columnHead.Load(slot * 4u);
#else
    const uint selfHead = gsHead[selfIndex];
#endif
    const int selfPressure = (int)(selfHead + CP_OVER_STIFFNESS * (selfOver & ~CP_WALL));

    float3 next = float3(0, 0, 0);

    // 横の 2 面(+x・+z): 柱の重みと溢れの差
    [unroll] for (uint side = 0; side < 2u; ++side) {
        const uint axis = side == 0u ? 0u : 2u;
        const uint3 neighborLocal = local + (side == 0u ? uint3(1, 0, 0) : uint3(0, 0, 1));
        const uint3 neighborCell = cell + (side == 0u ? uint3(1, 0, 0) : uint3(0, 0, 1));
        const uint neighborIndex = GroupIndex(neighborLocal);
        const uint neighborOver = gsOver[neighborIndex];
        const bool open = (neighborCell[axis] < CellsSize()[axis]) && ((selfOver | neighborOver) & CP_WALL) == 0u &&
                          (me.weight | gsWeight[neighborIndex]) != 0u;
        if (!open)
            continue;

#if CP_COLUMN_SCAN
        const uint neighborHead = columnHead.Load(CellSlot(neighborCell) * 4u);
#else
        const uint neighborHead = gsHead[neighborIndex];
#endif
        const int neighborPressure = (int)(neighborHead + CP_OVER_STIFFNESS * (neighborOver & ~CP_WALL));
        const float v = HalfAt(e, axis);
        const float accelDt = -gravityDt * (float)(neighborPressure - selfPressure) / (float)CP_FULL;
        next[axis] = AdvanceFace(v, accelDt, UpwindSpeed((int3)cell, axis, v));
    }

    // 上の面(+y): 下(自分)に空きがあれば落ちる・溢れのばね
    {
        CpSummary above = (CpSummary)0;
        uint aboveOver = CP_WALL;
        const bool inside = cell.y + 1u < CellsSize().y;
        if (inside && local.y < 7u) {
            const uint index = GroupIndex(local + uint3(0, 1, 0));
            above.weight = gsWeight[index];
            aboveOver = gsOver[index];
        } else if (inside) {
            above = LoadSummary(pagesRead, CellSlot(cell + uint3(0, 1, 0)));
            aboveOver = OverWord(above);
        }

        const bool open = ((selfOver | aboveOver) & CP_WALL) == 0u && (me.weight | above.weight) != 0u;
        if (open) {
            const uint filled = min(me.liquid + me.solid, CP_FULL);
            const float fall = above.weight != 0u ? (float)(CP_FULL - filled) / (float)CP_FULL : 0.0f;
            const float spring = (float)((int)(selfOver & ~CP_WALL) - (int)(aboveOver & ~CP_WALL)) *
                                 (float)CP_OVER_STIFFNESS / (float)CP_FULL;
            const float v = HalfAt(e, 1u);
            float advanced = AdvanceFace(v, gravityDt * (spring - fall), UpwindSpeed((int3)cell, 1u, v));
            if (filled >= CP_FULL && advanced < 0.0f && spring <= 0.0f)
                advanced = 0.0f;  // 満ちたセルへ落ちない(面の塞がり)
            next.y = advanced;
        }
    }

    pagesWrite.Store2(PlaneAddress(slot, CP_PLANE_E, 8u), PackFaces(next, e.y >> 16u));
}

    // --- C-1b ③: 出る倍率と入る倍率 -----------------------------------------------------------------------------
    // 出る = 自分から出る量の和が自分の液体を超えない。入る = 入る量の和(上流の倍率を掛ける前 = 多めに数える)が u16 の残りを超えない
    [numthreads(8, 8, 8)] void CpLiquidLimit(uint3 cell : SV_DispatchThreadID) {
    const uint slot = CellSlot(cell);
    const CpSummary me = LoadSummary(pagesRead, slot);
    const uint2 own = pagesWrite.Load2(PlaneAddress(slot, CP_PLANE_E, 8u));

    uint outgoing = 0;
    uint incoming = 0;
    [unroll] for (uint face = 0; face < 6u; ++face) {
        const uint axis = face % 3u;
        const bool plus = face < 3u;
        const int3 neighbor = (int3)cell + CP_FACE_OFFSETS[face];
        if (!Inside(neighbor))
            continue;

        const uint neighborSlot = CellSlot((uint3)neighbor);
        const uint bits = plus ? HalfBitsAt(own, axis)
                               : HalfBitsAt(pagesWrite.Load2(PlaneAddress(neighborSlot, CP_PLANE_E, 8u)), axis);
        const uint courant = Courant(bits);
        if (courant == 0u)
            continue;

        const bool positive = (bits & 0x8000u) == 0u;
        if (plus == positive)
            outgoing += (me.liquid * courant) >> 16u;
        else
            incoming += (LoadSummary(pagesRead, neighborSlot).liquid * courant) >> 16u;
    }

    const uint filled = me.liquid + me.solid;
    const uint room = filled < CP_CAP ? CP_CAP - filled : 0u;
    const uint outScale = outgoing > me.liquid ? (me.liquid << 15u) / outgoing : CP_SCALE_ONE;
    const uint inScale = incoming > room ? (room << 15u) / incoming : CP_SCALE_ONE;
    limits.Store(slot * 4u, outScale | (inScale << 16u));
}

// --- C-1b ④: 当てる -----------------------------------------------------------------------------------
struct CpCell {
    uint ids[8];
    uint amounts[8];
};

[numthreads(8, 8, 8)] void CpLiquidApply(uint3 cell : SV_DispatchThreadID, uint3 local : SV_GroupThreadID,
                                         uint3 group : SV_GroupID) {
    const uint slot = CellSlot(cell);
    const uint2 ids = pagesRead.Load2(PlaneAddress(slot, CP_PLANE_A, 8u));
    const uint4 amounts = pagesRead.Load4(PlaneAddress(slot, CP_PLANE_B, 16u));
    const uint2 c = pagesRead.Load2(PlaneAddress(slot, CP_PLANE_C, 8u));
    const CpSummary me = Summarize(ids, amounts);
    const uint2 own = pagesWrite.Load2(PlaneAddress(slot, CP_PLANE_E, 8u));
    const uint myLimit = limits.Load(slot * 4u);

    CpCell result;
    [unroll] for (uint k = 0; k < 8u; ++k) {
        result.ids[k] = IdAt(ids, k);
        result.amounts[k] = AmountAt(amounts, k);
    }

    uint64_t heatIn = 0;
    uint capacityIn = 0;
    uint dropped = 0;

    [unroll] for (uint face = 0; face < 6u; ++face) {
        const uint axis = face % 3u;
        const bool plus = face < 3u;
        const int3 neighbor = (int3)cell + CP_FACE_OFFSETS[face];
        if (!Inside(neighbor))
            continue;

        const uint neighborSlot = CellSlot((uint3)neighbor);
        const uint bits = plus ? HalfBitsAt(own, axis)
                               : HalfBitsAt(pagesWrite.Load2(PlaneAddress(neighborSlot, CP_PLANE_E, 8u)), axis);
        const uint courant = Courant(bits);
        if (courant == 0u)
            continue;

        const bool positive = (bits & 0x8000u) == 0u;
        const uint neighborLimit = limits.Load(neighborSlot * 4u);
        if (plus == positive) {  // 出る
            if (me.liquid == 0u)
                continue;

            const uint flux = FaceFlux(me.liquid, courant, FaceScale(myLimit, neighborLimit));
            [unroll] for (uint k = 0; k < 8u; ++k) {
                const uint id = IdAt(ids, k);
                if (id != 0u && substances[id].x == CP_PHASE_LIQUID)
                    result.amounts[k] -= AmountAt(amounts, k) * flux / me.liquid;
            }
            continue;
        }

        // 入る: 上流(隣)の液体を物質ごとに
        const uint2 nIds = pagesRead.Load2(PlaneAddress(neighborSlot, CP_PLANE_A, 8u));
        const uint4 nAmounts = pagesRead.Load4(PlaneAddress(neighborSlot, CP_PLANE_B, 16u));
        const CpSummary upstream = Summarize(nIds, nAmounts);
        if (upstream.liquid == 0u)
            continue;

        const uint flux = FaceFlux(upstream.liquid, courant, FaceScale(neighborLimit, myLimit));
        const uint nTemperature = pagesRead.Load(PlaneAddress(neighborSlot, CP_PLANE_C, 8u)) & 0xFFFFu;
        [unroll] for (uint j = 0; j < 8u; ++j) {
            const uint id = IdAt(nIds, j);
            if (id == 0u)
                continue;

            const uint4 substance = substances[id];
            if (substance.x != CP_PHASE_LIQUID)
                continue;

            const uint moved = AmountAt(nAmounts, j) * flux / upstream.liquid;
            if (moved == 0u)
                continue;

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
            if (!placed) {
                ++dropped;
                continue;
            }

            capacityIn += moved * substance.z;
            heatIn += (uint64_t)(moved * substance.z) * nTemperature;
        }
    }

    // 運ぶ熱: 残った物の熱の容量と入った熱で混ぜる
    uint capacityKept = 0;
    uint2 newIds = uint2(0, 0);
    uint4 newAmounts = uint4(0, 0, 0, 0);
    [unroll] for (uint k = 0; k < 8u; ++k) {
        const uint id = result.ids[k];
        uint amount = result.amounts[k];
        if (amount == 0u && substances[id].x == CP_PHASE_LIQUID)
            result.ids[k] = 0u;  // 液体が無くなった枠は空ける
        if (id != 0u)
            capacityKept += amount * substances[id].z;

        const uint idShift = (k & 3u) * 8u;
        const uint amountShift = (k & 1u) * 16u;
        if (k < 4u)
            newIds.x |= result.ids[k] << idShift;
        else
            newIds.y |= result.ids[k] << idShift;
        amount = result.ids[k] == 0u ? 0u : amount;
        if (k < 2u)
            newAmounts.x |= amount << amountShift;
        else if (k < 4u)
            newAmounts.y |= amount << amountShift;
        else if (k < 6u)
            newAmounts.z |= amount << amountShift;
        else
            newAmounts.w |= amount << amountShift;
    }

    uint temperature = c.x & 0xFFFFu;
    if (capacityIn != 0u) {
        const uint64_t kept = (uint64_t)(capacityKept - min(capacityKept, capacityIn));
        const uint64_t total = kept + capacityIn;
        temperature = (uint)((kept * temperature + heatIn) / total);
    }

    pagesWrite.Store2(PlaneAddress(slot, CP_PLANE_A, 8u), newIds);
    pagesWrite.Store4(PlaneAddress(slot, CP_PLANE_B, 16u), newAmounts);
    pagesWrite.Store2(PlaneAddress(slot, CP_PLANE_C, 8u), uint2((c.x & 0xFFFF0000u) | temperature, c.y));
    if (dropped != 0u)
        stats.InterlockedAdd(0, dropped);
#if !CP_COLUMN_SCAN
    // 頁の柱の重みを足し上げ、下端を次の刻みの下の頁へ(1 刻み遅れ)
    if (local.y == 0u)
        gsColumn[local.z * 8u + local.x] = 0u;
    GroupMemoryBarrierWithGroupSync();

    InterlockedAdd(gsColumn[local.z * 8u + local.x], Summarize(newIds, newAmounts).weight);
    GroupMemoryBarrierWithGroupSync();

    if (local.y == 0u) {
        const uint column = local.z * 8u + local.x;
        bottomOut.Store((PageIndex(group) * 64u + column) * 4u, TopOf(group, local.x, local.z) + gsColumn[column]);
    }
#endif
}

    // --- 全体の走査の形(比べ): 世界の列ごとに上から柱の重み ---------------------------------------------------------
    [numthreads(8, 1, 8)] void CpColumnScan(uint3 thread : SV_DispatchThreadID) {
    uint above = 0;
    for (int y = (int)CellsSize().y - 1; y >= 0; --y) {
        const uint slot = CellSlot(uint3(thread.x, (uint)y, thread.z));
        const uint weight = LoadSummary(pagesRead, slot).weight;
        columnHead.Store(slot * 4u, above + weight / 2u);
        above += weight;
    }
}
