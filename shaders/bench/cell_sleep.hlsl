// cell_sleep.hlsl — セルのページ(8³)のスリープの捨てる試作(T-1470 = C-5。design-cells §5・D-709・D-725・D-729)。
// 土台は C-2 / C-2b の空気(shaders/bench/soft_pressure.hlsl。柔らかい圧・η の組)と C-1a の温度の伝導。
// 起きているページの一覧(pageList)だけを間接の Dispatch で回し、状態が変わらないページをスリープさせる。
// 呼ぶ順と場面は tests/gpu_cell_sleep_bench.cpp。
//
// 1 ティックのパス(1 グループ = 1 ページ。SlListBuild だけ 1 スレッド = 1 ページ):
//   ⓪ SlListBuild: ページのヘッダーを見て、起きているページを一覧へ。スリープ中でも ウェイクの要求(隣の変化・預かり)/
//      コマンド・出来事の箱に触れる / 決まった間隔(ページ番号 + ティック ≡ 0 mod N_w)/ 強制の箱 なら起こす
//   ⓪' SlWake:     起きたばかりのページに 預かり(境の面ごとの物質・熱)と 溜めた日の熱(D-729)を当てる
//                  (セルを 1 回だけ読み書き。順位はビットマスクの数えで決め、ウェーブの順に頼らない。T-1471)
//   ①  SlEvents:   扉を開ける命令・爆風・日の熱(起きているページだけ。毎ティック)
//   ②  SlFace / ③ SlLimit / ④ SlApply: C-2b と同じ式 + 伝導。④ はセルごとの「変わった量」をページの最大へ、
//      スリープ中の隣との面の流れの相手側を その隣の預かりへ 32bit の原子的な足し算で
//   ⑤  SlSleep:    変わった量の最大 < 1 が N_s ティック続いたらスリープ(書きのページを読みのページへ写して 2 枚を揃える)
//   ⑥  SlTickEnd:  起きているページの数を記録し、間接の引数を戻す
// スリープ中のページは読みも書きもしない(コストはヘッダーを読む ⓪ の 1 スレッドだけ)。
// 計測専用なので浮動小数点を使ってよい(shaders/bench/。tools/float_check の外)。
#include "common/f16_pack.hlsli"

// f16 に詰める共通の決まり(最も近い値。T-1560・ADR-0604。前は f32tof16 のまま = この機械では 0 へ向かう丸めと同じ減り方)
uint ToHalfNearest(float value) {
    return F16NearestFromF32Bits(asuint(value));
}

RWByteAddressBuffer pagesRead : register(u0);
RWByteAddressBuffer pagesWrite : register(u1);
RWByteAddressBuffer limits : register(u2);    // 1 セル u32: 出る倍率(下 16 bit)・入る倍率(上 16 bit)。Q15
RWByteAddressBuffer stats : register(u3);     // SL_STAT_*・64 B から 起きているページの数のリング(1024)
RWByteAddressBuffer headers : register(u4);   // ページのヘッダー 32 B(SL_H_*)
RWByteAddressBuffer deposits : register(u5);  // ページごとの預かり 6 面 × 12 語(SL_DEPOSIT_*)
RWByteAddressBuffer pageList : register(u6);  // 起きているページの番号(前半)・起きたばかりのページの番号(後半)
RWByteAddressBuffer dispatchArgs
    : register(u7);  // 間接の Dispatch の引数(0: 起きているページの数・1・1 / 16: 起きたばかりのページの数・1・1)
RWByteAddressBuffer faceFlux
    : register(u8);  // ページごとに 自分へ面を通って入った量(預かりと同じ並び)。最後に起きていたティックの値
                     // = スリープ中は「スリープした時の流れ f0」

cbuffer SlConstants : register(b0) {
    uint pagesX;
    uint pagesY;
    uint pagesZ;
    uint scene;

    float dtOverDx;              // dt ÷ dx(s/m)
    float soundSquaredDtOverDx;  // c̃² × dt ÷ dx(m/s)
    float divergenceDamping;     // α
    float gravityDt;             // g × dt(m/s)

    float restSpeed;         // 静止の丸め(m/s)
    float speedCap;          // 風の上限(m/s)
    float oscillationRelax;  // η × dt
    float memoryRate;        // dt ÷ τ

    uint referenceTemperature;  // 1/16 K
    float cellMeters;           // dx(m)
    uint seed;
    uint flags;  // SL_FLAG_*

    float blastX;  // 爆風の中心(m)
    float blastY;
    float blastZ;
    float blastRadius;  // m

    float blastStrength;  // m³/s(Δu = 強さ ÷ r²)
    uint eventMin;        // 出来事・コマンドの箱(セル。x | y << 10 | z << 20)
    uint eventMax;
    uint tick;

    uint sunNow;             // 日の熱の累計(Q8 の 1/16 K。このティックの後)。32bit で回ってよい
    uint sunPrev;            // 前のティックの後の累計
    uint quietTicksToSleep;  // N_s
    uint periodicTicks;      // N_w(0 なら決まった間隔で起こさない)

    float invEpsAmount;       // 1 ÷ ε量(量の単位)
    float invEpsTemperature;  // 1 ÷ εT(1/16 K)
    float invEpsSpeed;        // 1 ÷ εu(m/s)
    float invEpsPressure;     // 1 ÷ εp(m²/s²)

    uint depositWakeAmount;  // 預かりの物質 1 つがこの大きさを超えたら起こす(量の単位。面の 64 セルの和)
    uint depositWakeHeat;    // 預かりの熱がこの大きさを超えたら起こす(Q8 の 1/16 K。面の 64 セルの和)
    uint forceMin;           // 強制で起こしておくページの箱(ページ。x | y << 10 | z << 20。min > max なら無し)
    uint forceMax;

    uint markTick;      // この ティック 以後の 最初に変わった / 最初に起きた ティック を記録する
    uint perturbation;  // 場面の 1 セルの温度に足す(1/16 K。差の床を測る)
    uint driftLimit;    // 静かな窓(N_s ティック)の変わった量の和(×16)がこれ未満でないとスリープしない
    uint padding2;
};

StructuredBuffer<uint4> substances : register(t0);  // x 相(1 固い・4 気体)・y 伝導(Q16 / ティック)

static const uint SL_PAGE_BYTES = 24576;
static const uint SL_PLANE_A = 0;      // 物質 ID u8 × 8
static const uint SL_PLANE_B = 4096;   // 量 u16 × 8
static const uint SL_PLANE_C = 12288;  // 温度 u16 + Δp'(f16)/ q(f16)+ 余り
static const uint SL_PLANE_D = 16384;  // 気体の面の速さ f16 × 3 + p' f16
static const uint SL_PLANE_E = 20480;  // 液体の面の速さ f16 × 3 + フラグ u16(bit 0〜2 = + 側の面の塞がり)
static const uint SL_FULL = 60000;
static const uint SL_CAP = 65535;
static const uint SL_SCALE_ONE = 32768;
static const uint SL_PHASE_GAS = 4;
static const uint SL_WALL = 1;
static const uint SL_GROUND = 2;
static const uint SL_SMOKE = 6;

// --- ヘッダー(1 ページ 32 B)と預かり ---
static const uint SL_HEADER_BYTES = 32;
static const uint SL_H_FLAGS = 0;          // SL_ASLEEP・SL_JUST_WOKE
static const uint SL_H_QUIET = 4;          // 静かなティックの数
static const uint SL_H_CHANGE = 8;         // 前の ④ の変わった量の最大(×16。16 以上 = 変わった)
static const uint SL_H_WAKE = 12;          // ウェイクの要求(SL_WAKE_*。原子的な OR)
static const uint SL_H_SUN = 16;           // 日の熱をどこまで当てたか(sunNow の値)
static const uint SL_H_FIRST_CHANGE = 20;  // markTick 以後に最初に変わった ティック
static const uint SL_H_FIRST_WAKE = 24;    // markTick 以後に最初に(決まった間隔以外で)起きた ティック
static const uint SL_H_SLEEP_TICK = 28;    // スリープした最初のティック(凍った流れ F0 を起きた時にまとめて当てる)

static const uint SL_WOKE_ARGS = 16;  // dispatchArgs の中の 起きたばかりのページの間接の引数
static const uint SL_ASLEEP = 1;
static const uint SL_JUST_WOKE = 2;
static const uint SL_SUNLIT = 4;  // 日の当たるセルがある(最後に起きていた時。T-1471)

static const uint SL_WAKE_NEIGHBOR = 1;
static const uint SL_WAKE_DEPOSIT = 2;
static const uint SL_WAKE_COMMAND = 4;
static const uint SL_WAKE_PERIODIC = 8;
static const uint SL_WAKE_FORCED = 16;
static const uint SL_WAKE_SUN = 32;  // 溜めた日の熱が預かりの閾値を超えた(D-729。T-1471)

static const uint SL_FLAG_SLEEP = 1;       // スリープあり(無ければ全部のページが毎ティック起きている)
static const uint SL_FLAG_PERIODIC_X = 2;  // x を周期の境に(風の場面)
static const uint SL_FLAG_SUN = 4;         // 日の熱
static const uint SL_FLAG_BLAST = 8;       // このティックに爆風
static const uint SL_FLAG_DOOR = 16;       // このティックに扉を開ける
static const uint SL_FLAG_RECORD = 32;     // 最初に変わった ティック を記録する

// 預かり: 面ごとに 12 語(i32)。物質は「起きている隣が計算した、この面を通る実際の入り − 面の凍った流れ F0」の和。
// F0 は面ごとに 1 つ(+ 側の面の持ち主のページの faceFlux。両側が起きている時だけ持ち主が書き換える)で、両側で符号が逆。
// スリープしたページは起きた時に「スリープしたティックの数 × 6 面の F0 の和」をまとめて当てる。スリープしたページどうしの面は
// 同じ F0 を逆の符号で使うので、量は整数で厳密に保たれ、流れ続けているが変わらない所は預かりが 0 のまま。
// 熱(保存量でない)は簡単に「実際 − そのページがスリープした時の自分の入り」。0〜7 = 物質 ID 0〜7 の量(試作は ID を直接の番号に。本物は 8 枠の対応が要る)/
// 8 = 熱(Q8 の 1/16 K。面の 64 セルの和)/ 9 = 液体の体積・10 = 液体の運ぶ熱(インターフェースだけ。中身は T-1453 の後)
static const uint SL_DEPOSIT_FACE_WORDS = 12;
static const uint SL_DEPOSIT_PAGE_WORDS = 72;
static const uint SL_DEPOSIT_SPECIES = 8;
static const uint SL_DEPOSIT_HEAT = 8;
static const uint SL_DEPOSIT_LIQUID = 9;
static const uint SL_DEPOSIT_LIQUID_HEAT = 10;

static const uint SL_STAT_DROPPED = 0;   // 枠が足りず入れられなかった包み
static const uint SL_STAT_UNPLACED = 4;  // 起きた時に置けず預かりに残した量の回数
static const uint SL_STAT_LIQUID = 8;    // 液体の預かりが 0 でなかった回数(今は 0 のはず)
static const uint SL_STAT_WAKES = 12;
static const uint SL_STAT_SLEEPS = 16;
static const uint SL_STAT_WAKE_NEIGHBOR = 20;
static const uint SL_STAT_WAKE_DEPOSIT = 24;
static const uint SL_STAT_WAKE_COMMAND = 28;
static const uint SL_STAT_WAKE_PERIODIC = 32;
static const uint SL_STAT_RING = 64;              // 起きているページの数(ティック & 1023)
static const uint SL_STAT_PAGE_MAX = 8192;        // markTick 以後のページごとの変わった量の最大(×16。T-1471)
static const uint SL_STAT_PAGE_MAX_COUNT = 2048;  // 記録するページの数

static const int3 SL_FACE_OFFSETS[6] = {int3(1, 0, 0),  int3(0, 1, 0),  int3(0, 0, 1),
                                        int3(-1, 0, 0), int3(0, -1, 0), int3(0, 0, -1)};

// --- 番地 ---------------------------------------------------------------------------------------------
uint3 CellsSize() {
    return uint3(pagesX, pagesY, pagesZ) * 8u;
}

uint PageCount() {
    return pagesX * pagesY * pagesZ;
}

uint PageIndex(uint3 page) {
    return (page.z * pagesY + page.y) * pagesX + page.x;
}

uint3 PageCoord(uint index) {
    return uint3(index % pagesX, (index / pagesX) % pagesY, index / (pagesX * pagesY));
}

uint CellSlot(uint3 cell) {
    const uint3 local = cell & 7u;
    return PageIndex(cell >> 3u) * 512u + (local.z * 8u + local.y) * 8u + local.x;
}

uint PlaneAddress(uint slot, uint plane, uint stride) {
    return (slot >> 9u) * SL_PAGE_BYTES + plane + (slot & 511u) * stride;
}

bool SleepOn() {
    return (flags & SL_FLAG_SLEEP) != 0u;
}

// 隣のセル(風の場面は x を周期の境に)。外なら false
bool NeighborCell(uint3 cell, int3 offset, out uint3 neighbor) {
    const int3 size = (int3)CellsSize();
    int3 next = (int3)cell + offset;
    if ((flags & SL_FLAG_PERIODIC_X) != 0u)
        next.x = (next.x + size.x) % size.x;

    neighbor = (uint3)max(next, int3(0, 0, 0));
    return all(next >= 0) && all(next < size);
}

bool NeighborPage(uint3 page, uint face, out uint index) {
    int3 next = (int3)page + SL_FACE_OFFSETS[face];
    if ((flags & SL_FLAG_PERIODIC_X) != 0u)
        next.x = (next.x + (int)pagesX) % (int)pagesX;

    index = 0;
    if (any(next < 0) || any(next >= int3(pagesX, pagesY, pagesZ)))
        return false;

    index = PageIndex((uint3)next);
    return true;
}

uint3 UnpackBox(uint packed) {
    return uint3(packed & 1023u, (packed >> 10u) & 1023u, packed >> 20u);
}

// 一覧の g 番目のページの中のセル
uint ListedPage(uint3 group) {
    return pageList.Load(group.x * 4u);
}

uint3 ListedCell(uint page, uint3 local) {
    return PageCoord(page) * 8u + local;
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

struct SlSummary {
    uint gas;
    uint filled;
};

SlSummary Summarize(uint2 ids, uint4 amounts) {
    SlSummary summary;
    summary.gas = 0;
    summary.filled = 0;
    [unroll] for (uint slot = 0; slot < 8u; ++slot) {
        const uint id = IdAt(ids, slot);
        if (id == 0u)
            continue;

        const uint amount = AmountAt(amounts, slot);
        if (substances[id].x == SL_PHASE_GAS)
            summary.gas += amount;
        else
            summary.filled += amount;
    }

    return summary;
}

SlSummary LoadSummary(RWByteAddressBuffer pages, uint slot) {
    return Summarize(pages.Load2(PlaneAddress(slot, SL_PLANE_A, 8u)), pages.Load4(PlaneAddress(slot, SL_PLANE_B, 16u)));
}

bool IsOpen(SlSummary summary) {
    return summary.filled < SL_FULL;
}

struct SlCell {
    uint ids[8];
    uint amounts[8];
};

SlCell UnpackCell(uint2 ids, uint4 amounts) {
    SlCell result;
    [unroll] for (uint k = 0; k < 8u; ++k) {
        result.ids[k] = IdAt(ids, k);
        result.amounts[k] = AmountAt(amounts, k);
    }

    return result;
}

void PackCell(SlCell result, out uint2 ids, out uint4 amounts) {
    ids = uint2(0, 0);
    amounts = uint4(0, 0, 0, 0);
    [unroll] for (uint k = 0; k < 8u; ++k) {
        uint id = result.ids[k];
        const uint amount = result.amounts[k];
        if (amount == 0u && id != 0u && substances[id].x == SL_PHASE_GAS)
            id = 0u;  // 気体が無くなった枠は空ける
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

// 物質 id を want だけ増やす / 減らす(量の上限・枠・持っている量で切る)。実際に動いた量を返す
int ChangeAmount(inout SlCell cell, uint id, int want) {
    int applied = 0;
    bool done = false;
    [unroll] for (uint k = 0; k < 8u; ++k) {
        if (done || cell.ids[k] != id)
            continue;

        const int amount = (int)cell.amounts[k];
        const int next = clamp(amount + want, 0, (int)SL_CAP);
        cell.amounts[k] = (uint)next;
        applied = next - amount;
        done = true;
    }
    [unroll] for (uint k = 0; k < 8u; ++k) {
        if (done || want <= 0 || cell.ids[k] != 0u)
            continue;

        cell.ids[k] = id;
        cell.amounts[k] = (uint)min(want, (int)SL_CAP);
        applied = (int)cell.amounts[k];
        done = true;
    }

    return applied;
}

void AddGas(inout SlCell result, uint id, uint moved, inout uint dropped) {
    if (ChangeAmount(result, id, (int)moved) != (int)moved)
        ++dropped;
}

// --- f16 の欄 ------------------------------------------------------------------------------------------
uint HalfBitsAt(uint2 d, uint axis) {
    return axis == 0u ? (d.x & 0xFFFFu) : (axis == 1u ? (d.x >> 16u) : (d.y & 0xFFFFu));
}

float FaceSpeed(uint2 d, uint axis) {
    return f16tof32(HalfBitsAt(d, axis));
}

float PressureOf(uint2 d) {
    return f16tof32(d.y >> 16u);
}

uint FaceMarks(uint2 e) {
    return (e.y >> 16u) & 7u;
}

float DampedPressure(uint2 d, uint2 c) {
    return PressureOf(d) + divergenceDamping * f16tof32(c.x >> 16u);
}

float BuoyancyDt(uint temperature) {
    return gravityDt * (1.0f - (float)referenceTemperature / (float)max(temperature, 1u));
}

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

uint Conductance(uint2 ids) {
    return substances[IdAt(ids, 0u)].y;
}

// --- 場面 -----------------------------------------------------------------------------------------------
// 1: 部屋 2 つと扉の熱い煙(T-1431 の場面 1。扉は SL_FLAG_DOOR のコマンドで開ける)。格子 48 × 8 × 16
// 5: 風の通る水路(x は周期の境・y と z の端は壁)。どこも 2 m/s の風・薄い煙 0.2 の中に濃い煙 0.8 の玉
// 6: 地面の世界(下の 8 セルが地面・上は空気。外周は閉じた箱)。静か。日の熱・爆風は bench が足す
uint Hash(uint3 cell) {
    uint h = cell.x * 0x8DA6B343u ^ cell.y * 0xD8163841u ^ cell.z * 0xCB1AB31Fu ^ seed;
    h ^= h >> 15u;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12u;
    return h;
}

bool IsDoorCell(uint3 cell) {
    return scene == 1u && cell.x == 21u && (cell.z == 5u || cell.z == 6u) && cell.y >= 1u && cell.y <= 4u;
}

bool IsRoomWall(uint3 cell) {
    if (cell.x == 0u || cell.x >= 42u || cell.y == 0u || cell.y >= 7u || cell.z == 0u || cell.z >= 11u)
        return true;

    return cell.x == 21u && !IsDoorCell(cell);
}

struct SlInitCell {
    uint2 ids;
    uint4 amounts;
    uint temperature;
    float pressure;
    float3 velocity;
    uint marks;
};

SlInitCell SceneCell(uint3 cell) {
    const uint3 size = CellsSize();
    SlInitCell result = (SlInitCell)0;
    result.temperature = referenceTemperature;

    if (scene == 5u) {
        if (cell.y == 0u || cell.y + 1u == size.y || cell.z == 0u || cell.z + 1u == size.z) {
            result.ids.x = SL_WALL;
            result.amounts.x = SL_FULL;
            return result;
        }

        const float3 center = float3(size.x / 4u, size.y / 2u, size.z / 2u);
        const bool puff = length((float3)cell + 0.5f - center) < 5.0f;
        result.ids.x = SL_SMOKE;
        result.amounts.x = puff ? 48000u : 12000u;
        result.velocity = float3(2.0f, 0.0f, 0.0f);
        return result;
    }

    if (scene == 6u) {
        result.ids.x = cell.y < 8u ? SL_GROUND : SL_SMOKE;
        result.amounts.x = cell.y < 8u ? SL_FULL : 6000u;  // 空気に薄い煙 0.1(動きが見えるように)
        return result;
    }

    if (IsRoomWall(cell)) {
        result.ids.x = SL_WALL;
        result.amounts.x = SL_FULL;
        return result;
    }

    const bool roomA = cell.x <= 21u;
    if (IsDoorCell(cell))
        result.marks = 1u;  // +x の面が閉じている(扉)
    if (!roomA)
        return result;

    result.ids.x = SL_SMOKE;
    result.amounts.x = 30000u;
    result.temperature = 6400u;  // 400 K
    const float buoyancy = 9.81f * (1.0f - (float)referenceTemperature / (float)result.temperature);
    result.pressure = buoyancy * cellMeters * ((float)cell.y - 3.5f);
    return result;
}

void StoreInitCell(RWByteAddressBuffer pages, uint slot, SlInitCell init, uint2 c, uint2 d, uint2 e) {
    pages.Store2(PlaneAddress(slot, SL_PLANE_A, 8u), init.ids);
    pages.Store4(PlaneAddress(slot, SL_PLANE_B, 16u), init.amounts);
    pages.Store2(PlaneAddress(slot, SL_PLANE_C, 8u), c);
    pages.Store2(PlaneAddress(slot, SL_PLANE_D, 8u), d);
    pages.Store2(PlaneAddress(slot, SL_PLANE_E, 8u), e);
}

[numthreads(8, 8, 8)] void SlInit(uint3 cell : SV_DispatchThreadID, uint3 local : SV_GroupThreadID,
                                  uint index : SV_GroupIndex) {
    SlInitCell init = SceneCell(cell);
    const uint3 size = CellsSize();
    const uint3 perturbed = scene == 1u ? uint3(10u, 3u, 5u) : uint3(size.x / 2u + 3u, 12u, size.z / 2u + 3u);
    if (all(cell == perturbed))
        init.temperature += perturbation;
    const uint slot = CellSlot(cell);
    const uint2 c = uint2(init.temperature, 0);
    const uint2 d = uint2(ToHalfNearest(init.velocity.x) | (ToHalfNearest(init.velocity.y) << 16u),
                          ToHalfNearest(init.velocity.z) | (ToHalfNearest(init.pressure) << 16u));
    const uint2 e = uint2(0, init.marks << 16u);

    StoreInitCell(pagesRead, slot, init, c, d, e);
    StoreInitCell(pagesWrite, slot, init, c, d, e);
    limits.Store(slot * 4u, SL_SCALE_ONE | (SL_SCALE_ONE << 16u));

    // ページのヘッダーと預かり
    const uint page = PageIndex(cell >> 3u);
    if (index < SL_DEPOSIT_PAGE_WORDS) {
        deposits.Store((page * SL_DEPOSIT_PAGE_WORDS + index) * 4u, 0u);
        faceFlux.Store((page * SL_DEPOSIT_PAGE_WORDS + index) * 4u, 0u);
    }
    if (index == 0u) {
        const uint base = page * SL_HEADER_BYTES;
        headers.Store4(base, uint4(0u, 0u, 0u, 0u));
        headers.Store4(base + 16u, uint4(sunNow, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u));
    }

    // 数えるところと間接の引数(最初のページだけ)
    if (page == 0u) {
        stats.Store4(index * 16u, uint4(0u, 0u, 0u, 0u));
        stats.Store4(SL_STAT_PAGE_MAX + index * 16u, uint4(0u, 0u, 0u, 0u));
        if (index == 0u) {
            dispatchArgs.Store4(0, uint4(0u, 1u, 1u, 0u));
            dispatchArgs.Store4(SL_WOKE_ARGS, uint4(0u, 1u, 1u, 0u));
        }
    }
}

// floor(a / 256) − floor(b / 256)(累計は 32bit で回る。a − b < 2^32 − 256 の間は正しい)
uint SunUnits(uint now, uint before) {
    return (now - (before & ~255u)) >> 8u;
}

// --- ⓪ 起きているページの一覧 ------------------------------------------------------------------------
bool BoxTouchesPage(uint3 page, uint packedMin, uint packedMax) {
    const uint3 low = UnpackBox(packedMin);
    const uint3 high = UnpackBox(packedMax);
    const uint3 first = page * 8u;
    const uint3 last = first + 7u;
    return all(low <= last) && all(high >= first);
}

bool Forced(uint3 page) {
    const uint3 low = UnpackBox(forceMin);
    const uint3 high = UnpackBox(forceMax);
    return all(page >= low) && all(page <= high);
}

[numthreads(64, 1, 1)] void SlListBuild(uint3 thread : SV_DispatchThreadID) {
    const uint page = thread.x;
    if (page >= PageCount())
        return;

    const uint base = page * SL_HEADER_BYTES;
    const uint3 coord = PageCoord(page);
    uint state = headers.Load(base + SL_H_FLAGS);
    uint wake = headers.Load(base + SL_H_WAKE);
    if ((flags & (SL_FLAG_BLAST | SL_FLAG_DOOR)) != 0u && BoxTouchesPage(coord, eventMin, eventMax))
        wake |= SL_WAKE_COMMAND;
    if (Forced(coord))
        wake |= SL_WAKE_FORCED;

    bool awake = (state & SL_ASLEEP) == 0u || !SleepOn();
    // 日の熱も預かり: スリープの間に溜まった分が熱の預かりの閾値(1 セルあたり)を超えたら起こす。
    // 起こさないと「状態が変わらない」の判定が、後回しにした日の熱に騙される(T-1471)
    if (!awake && (state & SL_SUNLIT) != 0u && (flags & SL_FLAG_SUN) != 0u &&
        SunUnits(sunPrev, headers.Load(base + SL_H_SUN)) * 16384u >= depositWakeHeat)
        wake |= SL_WAKE_SUN;
    if (!awake && periodicTicks != 0u && (page + tick) % periodicTicks == 0u)
        wake |= SL_WAKE_PERIODIC;

    if (!awake && wake != 0u) {
        awake = true;
        state = (state & ~SL_ASLEEP) | SL_JUST_WOKE;
        const bool onlyPeriodic = wake == SL_WAKE_PERIODIC;
        headers.Store(base + SL_H_QUIET, onlyPeriodic ? quietTicksToSleep - 1u : 0u);
        if (!onlyPeriodic && tick >= markTick)
            headers.InterlockedMin(base + SL_H_FIRST_WAKE, tick);

        stats.InterlockedAdd(SL_STAT_WAKES, 1u);
        uint wokeAt = 0;  // ⓪' は起きたばかりのページだけを回す(T-1471)
        dispatchArgs.InterlockedAdd(SL_WOKE_ARGS, 1u, wokeAt);
        pageList.Store((PageCount() + wokeAt) * 4u, page);
        if ((wake & SL_WAKE_NEIGHBOR) != 0u)
            stats.InterlockedAdd(SL_STAT_WAKE_NEIGHBOR, 1u);
        if ((wake & (SL_WAKE_DEPOSIT | SL_WAKE_SUN)) != 0u)
            stats.InterlockedAdd(SL_STAT_WAKE_DEPOSIT, 1u);
        if ((wake & SL_WAKE_COMMAND) != 0u)
            stats.InterlockedAdd(SL_STAT_WAKE_COMMAND, 1u);
        if (onlyPeriodic)
            stats.InterlockedAdd(SL_STAT_WAKE_PERIODIC, 1u);
    } else if (awake && (wake & ~SL_WAKE_PERIODIC) != 0u) {
        headers.Store(base + SL_H_QUIET, 0u);
    }

    headers.Store(base + SL_H_FLAGS, state);
    headers.Store(base + SL_H_WAKE, 0u);
    if (!awake)
        return;

    uint at = 0;
    dispatchArgs.InterlockedAdd(0, 1u, at);
    pageList.Store(at * 4u, page);
}

// --- ⓪' 起きたばかりのページに預かりと溜めた日の熱を当てる ----------------------------------------------
// ページ page の面 face の凍った流れ F0(page への入り。物質 word)。+ 側の面は自分が持ち主・− 側は隣が持ち主で符号が逆
int FrozenInflow(uint page, uint face, uint word) {
    if (face < 3u)
        return (int)faceFlux.Load((page * SL_DEPOSIT_PAGE_WORDS + face * 12u + word) * 4u);

    uint owner;
    if (!NeighborPage(PageCoord(page), face, owner))
        return 0;

    return -(int)faceFlux.Load((owner * SL_DEPOSIT_PAGE_WORDS + (face - 3u) * 12u + word) * 4u);
}

bool SunExposed(uint3 cell, uint2 ids) {
    if (IdAt(ids, 0u) != SL_GROUND)
        return false;

    uint3 above;
    if (!NeighborCell(cell, int3(0, 1, 0), above))
        return false;

    return IsOpen(LoadSummary(pagesRead, CellSlot(above)));
}

void AddTemperature(uint slot, int delta) {
    if (delta == 0)
        return;

    const uint address = PlaneAddress(slot, SL_PLANE_C, 8u);
    const uint word = pagesRead.Load(address);
    const int next = clamp((int)(word & 0xFFFFu) + delta, 0, 65535);
    pagesRead.Store(address, (word & 0xFFFF0000u) | (uint)next);
}

// 面 face の上にあるセルか(local はページの中の位置)
bool OnPageFace(uint3 local, uint face) {
    const uint axis = face % 3u;
    return local[axis] == (face < 3u ? 7u : 0u);
}

// 面の上のセルの、面の 64 セルの中の番号(a + 8b。a・b は面の 2 軸を x < y < z の順に)
uint FaceIndexOf(uint3 local, uint face) {
    const uint axis = face % 3u;
    if (axis == 0u)
        return local.y + local.z * 8u;
    if (axis == 1u)
        return local.x + local.z * 8u;
    return local.x + local.y * 8u;
}

// 64 bit のマスク(2 語)のうち、i より前の立っているビットの数
uint RankInMask(uint low, uint high, uint i) {
    if (i < 32u)
        return countbits(low & ((1u << i) - 1u));
    return countbits(low) + countbits(high & ((1u << (i - 32u)) - 1u));
}

// total を count 個に等しく分けた rank 番目の分(端数は前から 1 つずつ。符号は total と同じ)
int ShareOf(int total, uint rank, uint count) {
    const int share = total / (int)count;
    const int rest = total - share * (int)count;
    return share + ((int)rank < abs(rest) ? (rest > 0 ? 1 : -1) : 0);
}

groupshared int gsLeftover[SL_DEPOSIT_SPECIES];
groupshared uint gsWakeActive;
groupshared int
    gsNet[SL_DEPOSIT_SPECIES];  // スリープの間の凍った流れの和(6 面の F0 × ティック数。流れ抜ける分は打ち消す)
groupshared int gsDeposit[SL_DEPOSIT_PAGE_WORDS];  // このページの預かり(6 面 × 12 語)
groupshared uint gsFaceOpen[12];                   // 面ごとの開いたセル(64 bit × 6)
groupshared uint gsPageOpen[16];                   // ページの開いたセル(512 bit。SV_GroupIndex の順)
groupshared uint gsAnything;                       // 当てるものがあるか(預かり・凍った流れの和・溜めた日の熱)

// 液体の預かり(インターフェースだけ。液体のコアが T-1453 で決まった後に、置かれ方〔下から〕で配る)
void SpreadLiquidDeposit(uint page, uint face, int volume, int heat) {
    if (volume != 0 || heat != 0)
        stats.InterlockedAdd(SL_STAT_LIQUID, 1u);
}

// 置けなかった分をページの中の置ける所へ(まれ。1 スレッドで順に)
void PlaceLeftovers(uint page) {
    const uint3 first = PageCoord(page) * 8u;
    for (uint id = 1; id < SL_DEPOSIT_SPECIES; ++id) {
        int left = gsLeftover[id];
        for (uint i = 0; i < 512u && left != 0; ++i) {
            const uint3 cell = first + uint3(i & 7u, (i >> 3u) & 7u, i >> 6u);
            const uint slot = CellSlot(cell);
            SlCell value = UnpackCell(pagesRead.Load2(PlaneAddress(slot, SL_PLANE_A, 8u)),
                                      pagesRead.Load4(PlaneAddress(slot, SL_PLANE_B, 16u)));
            if (left > 0 && !IsOpen(Summarize(pagesRead.Load2(PlaneAddress(slot, SL_PLANE_A, 8u)),
                                              pagesRead.Load4(PlaneAddress(slot, SL_PLANE_B, 16u)))))
                continue;

            left -= ChangeAmount(value, id, left);
            uint2 ids;
            uint4 amounts;
            PackCell(value, ids, amounts);
            pagesRead.Store2(PlaneAddress(slot, SL_PLANE_A, 8u), ids);
            pagesRead.Store4(PlaneAddress(slot, SL_PLANE_B, 16u), amounts);
        }

        if (left != 0) {  // 置けない: 量を失わないよう預かりに残す
            deposits.InterlockedAdd((page * SL_DEPOSIT_PAGE_WORDS + id) * 4u, (uint)left);
            stats.InterlockedAdd(SL_STAT_UNPLACED, 1u);
        }
    }
}

// 1 グループ = 1 ページ。起きたばかりでないページはすぐ返る(バリアは 1 つだけ)。
// T-1471: 面ごとのバリア(6 回)と面ごとの 64 × 64 の順位の数えをやめ、開いたセルを面ごと・ページのビットマスクに
// 1 度で集めて、各セルが自分の属す面(角は 2〜3)と凍った流れの和の分を足し合わせ、セルを 1 回だけ読み書きする。
// 順位は SV_GroupIndex とビットの数えで決まるので、ウェーブの大きさ・順に頼らない。
[numthreads(8, 8, 8)] void SlWake(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID,
                                  uint index : SV_GroupIndex) {
    const uint page = pageList.Load((PageCount() + group.x) * 4u);  // 起きたばかりのページの一覧
    const uint base = page * SL_HEADER_BYTES;
    if (index == 0u)
        gsWakeActive = headers.Load(base + SL_H_FLAGS) & SL_JUST_WOKE;
    if (index < SL_DEPOSIT_SPECIES) {
        gsLeftover[index] = 0;
        gsNet[index] = 0;
    }
    if (index < 12u)
        gsFaceOpen[index] = 0u;
    if (index < 16u)
        gsPageOpen[index] = 0u;
    if (index == 1u)
        gsAnything = 0u;
    if (index < SL_DEPOSIT_PAGE_WORDS)
        gsDeposit[index] = (int)deposits.Load((page * SL_DEPOSIT_PAGE_WORDS + index) * 4u);
    GroupMemoryBarrierWithGroupSync();
    if (gsWakeActive == 0u)  // グループで同じ値(バリアの後に読む)
        return;

    // --- 当てるものがあるか: 預かり・凍った流れの和(6 面の F0 × スリープしたティック数)・溜めた日の熱 ---
    // 無ければセルを読まずに返る(静かな所がまとめて起きる時の山を小さくする。T-1471)
    const uint asleepTicks = tick - headers.Load(base + SL_H_SLEEP_TICK);
    if (index < 6u * SL_DEPOSIT_SPECIES && index % SL_DEPOSIT_SPECIES != 0u) {
        const int frozen = FrozenInflow(page, index / SL_DEPOSIT_SPECIES, index % SL_DEPOSIT_SPECIES);
        if (frozen != 0)
            InterlockedAdd(gsNet[index % SL_DEPOSIT_SPECIES], (int)asleepTicks * frozen);
    }
    if (index < SL_DEPOSIT_PAGE_WORDS && gsDeposit[index] != 0)
        InterlockedOr(gsAnything, 1u);
    if (index == 0u && (flags & SL_FLAG_SUN) != 0u && SunUnits(sunPrev, headers.Load(base + SL_H_SUN)) != 0u)
        InterlockedOr(gsAnything, 1u);
    GroupMemoryBarrierWithGroupSync();

    bool anything = gsAnything != 0u;
    [unroll] for (uint k = 1; k < SL_DEPOSIT_SPECIES; ++k) anything = anything || gsNet[k] != 0;
    if (!anything) {  // グループで同じ値
        if (index == 0u)
            headers.Store(base + SL_H_FLAGS, headers.Load(base + SL_H_FLAGS) & ~SL_JUST_WOKE);
        return;
    }

    // --- 預かりの前の状態: 開いたセルのマスク・日の熱・凍った流れの和 ---
    const uint3 cell = ListedCell(page, local);
    const uint slot = CellSlot(cell);
    const uint2 ids = pagesRead.Load2(PlaneAddress(slot, SL_PLANE_A, 8u));
    const uint4 amounts = pagesRead.Load4(PlaneAddress(slot, SL_PLANE_B, 16u));
    const bool open = IsOpen(Summarize(ids, amounts));
    if (open)
        InterlockedOr(gsPageOpen[index >> 5u], 1u << (index & 31u));
    [unroll] for (uint face = 0; face < 6u; ++face) {
        const uint i = FaceIndexOf(local, face);
        if (open && OnPageFace(local, face))
            InterlockedOr(gsFaceOpen[face * 2u + (i >> 5u)], 1u << (i & 31u));
    }

    // 溜めた日の熱(D-729): スリープの間の分をまとめて(このティックの分は ① が当てる)。上のセルを読むのはここだけ
    int heat = 0;
    if ((flags & SL_FLAG_SUN) != 0u && SunExposed(cell, ids))
        heat += (int)SunUnits(sunPrev, headers.Load(base + SL_H_SUN));

    if (index < 6u)
        SpreadLiquidDeposit(page, index, gsDeposit[index * SL_DEPOSIT_FACE_WORDS + SL_DEPOSIT_LIQUID],
                            gsDeposit[index * SL_DEPOSIT_FACE_WORDS + SL_DEPOSIT_LIQUID_HEAT]);
    GroupMemoryBarrierWithGroupSync();

    // --- このセルの分: 属す面の預かり(物質は面の開いたセルへ等しく・熱は 64 セルへ)+ 凍った流れの和(ページの開いたセルへ)---
    int want[SL_DEPOSIT_SPECIES] = {0, 0, 0, 0, 0, 0, 0, 0};
    [unroll] for (uint face2 = 0; face2 < 6u; ++face2) {
        if (!OnPageFace(local, face2))
            continue;

        const uint i = FaceIndexOf(local, face2);
        const uint word = face2 * SL_DEPOSIT_FACE_WORDS;
        const int faceHeat = gsDeposit[word + SL_DEPOSIT_HEAT];
        heat += (faceHeat + (faceHeat >= 0 ? 8192 : -8192)) / 16384;  // 64 セル × Q8

        const uint low = gsFaceOpen[face2 * 2u];
        const uint high = gsFaceOpen[face2 * 2u + 1u];
        const uint count = countbits(low) + countbits(high);
        [unroll] for (uint id = 1; id < SL_DEPOSIT_SPECIES; ++id) {
            const int total = gsDeposit[word + id];
            if (count == 0u && i == 0u)
                InterlockedAdd(gsLeftover[id], total);
            else if (count != 0u && open)
                want[id] += ShareOf(total, RankInMask(low, high, i), count);
        }
    }

    uint pageRank = 0;
    uint pageCount = 0;
    [unroll] for (uint w = 0; w < 16u; ++w) {
        const uint bits = countbits(gsPageOpen[w]);
        pageCount += bits;
        pageRank += w < (index >> 5u) ? bits : 0u;
    }
    pageRank += countbits(gsPageOpen[index >> 5u] & ((1u << (index & 31u)) - 1u));
    [unroll] for (uint id2 = 1; id2 < SL_DEPOSIT_SPECIES; ++id2) {
        if (pageCount == 0u && index == 0u)
            InterlockedAdd(gsLeftover[id2], gsNet[id2]);
        else if (pageCount != 0u && open)
            want[id2] += ShareOf(gsNet[id2], pageRank, pageCount);
    }

    // --- セルを 1 回だけ書く(置けなかった分は gsLeftover へ)---
    SlCell value = UnpackCell(ids, amounts);
    bool touched = false;
    [unroll] for (uint id3 = 1; id3 < SL_DEPOSIT_SPECIES; ++id3) {
        if (want[id3] == 0)
            continue;

        const int applied = ChangeAmount(value, id3, want[id3]);
        if (applied != want[id3])
            InterlockedAdd(gsLeftover[id3], want[id3] - applied);
        touched = true;
    }
    if (touched) {
        uint2 newIds;
        uint4 newAmounts;
        PackCell(value, newIds, newAmounts);
        pagesRead.Store2(PlaneAddress(slot, SL_PLANE_A, 8u), newIds);
        pagesRead.Store4(PlaneAddress(slot, SL_PLANE_B, 16u), newAmounts);
    }
    AddTemperature(slot, heat);
    if (index < SL_DEPOSIT_PAGE_WORDS)
        deposits.Store((page * SL_DEPOSIT_PAGE_WORDS + index) * 4u, 0u);
    AllMemoryBarrierWithGroupSync();

    if (index == 0u) {
        PlaceLeftovers(page);
        headers.Store(base + SL_H_FLAGS, headers.Load(base + SL_H_FLAGS) & ~SL_JUST_WOKE);
    }
}

// --- ① 命令・出来事・日の熱 --------------------------------------------------------------------------------
bool FaceOpen(uint3 cell, uint axis, SlSummary me, uint myMarks) {
    int3 offset = int3(0, 0, 0);
    offset[axis] = 1;
    uint3 neighbor;
    if (!NeighborCell(cell, offset, neighbor) || !IsOpen(me) || ((myMarks >> axis) & 1u) != 0u)
        return false;

    return IsOpen(LoadSummary(pagesRead, CellSlot(neighbor)));
}

void Blast(uint3 cell, uint slot) {
    const SlSummary me = LoadSummary(pagesRead, slot);
    const uint marks = FaceMarks(pagesRead.Load2(PlaneAddress(slot, SL_PLANE_E, 8u)));
    const uint address = PlaneAddress(slot, SL_PLANE_D, 8u);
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
        const float push = blastStrength / squared * (distance > 0.0f ? toFace[axis] / distance : 0.0f);
        u[axis] = clamp(u[axis] + push, -speedCap, speedCap);
        changed = true;
    }

    if (changed)
        pagesRead.Store2(
            address, uint2(ToHalfNearest(u.x) | (ToHalfNearest(u.y) << 16u), ToHalfNearest(u.z) | (d.y & 0xFFFF0000u)));
}

[numthreads(8, 8, 8)] void SlEvents(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID) {
    const uint3 cell = ListedCell(ListedPage(group), local);
    const uint slot = CellSlot(cell);
    if ((flags & SL_FLAG_DOOR) != 0u && IsDoorCell(cell)) {
        const uint address = PlaneAddress(slot, SL_PLANE_E, 8u) + 4u;
        pagesRead.Store(address, pagesRead.Load(address) & 0x0000FFFFu);
        pagesWrite.Store(address, pagesWrite.Load(address) & 0x0000FFFFu);
    }

    if ((flags & SL_FLAG_BLAST) != 0u)
        Blast(cell, slot);

    if ((flags & SL_FLAG_SUN) != 0u && SunExposed(cell, pagesRead.Load2(PlaneAddress(slot, SL_PLANE_A, 8u))))
        AddTemperature(slot, (int)SunUnits(sunNow, sunPrev));
}

// --- ② 面の段: 気体の面の速さ -------------------------------------------------------------------------------
float AdvanceFace(float u, float accelerationDt, float upwind) {
    const float gradient = u > 0.0f ? u - upwind : upwind - u;
    float next = u - dtOverDx * u * gradient + accelerationDt;
    next = clamp(next, -speedCap, speedCap);
    return abs(next) < restSpeed ? 0.0f : next;
}

[numthreads(8, 8, 8)] void SlFace(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID) {
    const uint3 cell = ListedCell(ListedPage(group), local);
    const uint slot = CellSlot(cell);
    const SlSummary me = LoadSummary(pagesRead, slot);
    const uint2 d = pagesRead.Load2(PlaneAddress(slot, SL_PLANE_D, 8u));
    const uint2 c = pagesRead.Load2(PlaneAddress(slot, SL_PLANE_C, 8u));
    const uint marks = FaceMarks(pagesRead.Load2(PlaneAddress(slot, SL_PLANE_E, 8u)));
    const float myPressure = DampedPressure(d, c);
    const float myBuoyancy = BuoyancyDt(c.x & 0xFFFFu);

    float next[3] = {0.0f, 0.0f, 0.0f};
    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        if (!FaceOpen(cell, axis, me, marks))
            continue;

        int3 offset = int3(0, 0, 0);
        offset[axis] = 1;
        uint3 neighbor;
        NeighborCell(cell, offset, neighbor);
        const uint neighborSlot = CellSlot(neighbor);
        const uint2 dn = pagesRead.Load2(PlaneAddress(neighborSlot, SL_PLANE_D, 8u));
        const uint2 cn = pagesRead.Load2(PlaneAddress(neighborSlot, SL_PLANE_C, 8u));

        float accelerationDt = -(DampedPressure(dn, cn) - myPressure) * dtOverDx;
        if (axis == 1u)
            accelerationDt += 0.5f * (myBuoyancy + BuoyancyDt(cn.x & 0xFFFFu));

        const float u = FaceSpeed(d, axis);
        float upwind = 0.0f;
        uint3 upwindCell;
        if (NeighborCell(cell, u > 0.0f ? -offset : offset, upwindCell))
            upwind = FaceSpeed(pagesRead.Load2(PlaneAddress(CellSlot(upwindCell), SL_PLANE_D, 8u)), axis);

        next[axis] = AdvanceFace(u, accelerationDt, upwind);
    }

    pagesWrite.Store2(
        PlaneAddress(slot, SL_PLANE_D, 8u),
        uint2(ToHalfNearest(next[0]) | (ToHalfNearest(next[1]) << 16u), ToHalfNearest(next[2]) | (d.y & 0xFFFF0000u)));
}

// 面の新しい速さのビット(+ 側は自分の欄・− 側は − 側の隣の欄)
uint NewFaceBits(uint3 cell, uint face, uint2 own) {
    const uint axis = face % 3u;
    if (face < 3u)
        return HalfBitsAt(own, axis);

    uint3 neighbor;
    if (!NeighborCell(cell, SL_FACE_OFFSETS[face], neighbor))
        return 0u;

    return HalfBitsAt(pagesWrite.Load2(PlaneAddress(CellSlot(neighbor), SL_PLANE_D, 8u)), axis);
}

// --- ③ 上限の段 ---------------------------------------------------------------------------------------------
[numthreads(8, 8, 8)] void SlLimit(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID) {
    const uint3 cell = ListedCell(ListedPage(group), local);
    const uint slot = CellSlot(cell);
    const SlSummary me = LoadSummary(pagesRead, slot);
    const uint2 own = pagesWrite.Load2(PlaneAddress(slot, SL_PLANE_D, 8u));

    uint outgoing = 0;
    uint incoming = 0;
    [unroll] for (uint face = 0; face < 6u; ++face) {
        uint3 neighbor;
        if (!NeighborCell(cell, SL_FACE_OFFSETS[face], neighbor))
            continue;

        const uint bits = NewFaceBits(cell, face, own);
        const uint courant = Courant(bits);
        if (courant == 0u)
            continue;

        const bool positive = (bits & 0x8000u) == 0u;
        if ((face < 3u) == positive)
            outgoing += (me.gas * courant) >> 16u;
        else
            incoming += (LoadSummary(pagesRead, CellSlot(neighbor)).gas * courant) >> 16u;
    }

    const uint room = me.gas < SL_CAP ? SL_CAP - me.gas : 0u;
    const uint outScale = outgoing > me.gas ? (me.gas << 15u) / outgoing : SL_SCALE_ONE;
    const uint inScale = incoming > room ? (room << 15u) / incoming : SL_SCALE_ONE;
    limits.Store(slot * 4u, outScale | (inScale << 16u));
}

// --- ④ 当てる段 ---------------------------------------------------------------------------------------------
// ページの面ごとの流れ(グループの和)。gsFlux = 自分へ入った量(物質 0〜7・熱 8)/ gsOther = 隣のページの熱の入り
// (熱は風上の混ぜなので両側で対称でない)。物質の隣の入りは −gsFlux
groupshared int gsFlux[6 * 12];
groupshared int gsOther[6];

// 伝導の面の熱(1/16 K)。面の持ち主(+ 側の面を持つセル)が得る量 = k × (T向こう − T持ち主) を乱数の丸めで整数に。
// 両側が同じ鍵で同じ整数を出す(熱は保存量の台帳に入らないが、丸めで消えない・偏らない)
int OwnerConduction(uint3 owner, uint axis, int k, int ownerTemperature, int otherTemperature) {
    const int q = k * (otherTemperature - ownerTemperature);
    const uint fraction = (uint)q & 0xFFFFu;
    const uint dice = Hash(owner + uint3(axis * 7919u, tick * 31u, tick)) & 0xFFFFu;
    return (q >> 16) + (fraction > dice ? 1 : 0);
}

bool PageAsleep(uint page) {
    return SleepOn() && (headers.Load(page * SL_HEADER_BYTES + SL_H_FLAGS) & SL_ASLEEP) != 0u;
}

// 1 セルを当てて、変わった量(×16)を返す
uint ApplyCell(uint3 cell, uint myPage) {
    const uint slot = CellSlot(cell);
    const uint2 ids = pagesRead.Load2(PlaneAddress(slot, SL_PLANE_A, 8u));
    const uint4 amounts = pagesRead.Load4(PlaneAddress(slot, SL_PLANE_B, 16u));
    const uint2 c = pagesRead.Load2(PlaneAddress(slot, SL_PLANE_C, 8u));
    const uint2 oldD = pagesRead.Load2(PlaneAddress(slot, SL_PLANE_D, 8u));
    const SlSummary me = Summarize(ids, amounts);
    const uint2 own = pagesWrite.Load2(PlaneAddress(slot, SL_PLANE_D, 8u));
    const uint myLimit = limits.Load(slot * 4u);
    const int temperature = (int)(c.x & 0xFFFFu);
    const uint myConductance = Conductance(ids);

    SlCell result = UnpackCell(ids, amounts);
    uint dropped = 0;
    int heatIn = 0;
    uint courantIn = 0;
    int conduction = 0;
    float divergence = 0.0f;

    [unroll] for (uint face = 0; face < 6u; ++face) {
        uint3 neighbor;
        if (!NeighborCell(cell, SL_FACE_OFFSETS[face], neighbor))
            continue;

        const uint neighborSlot = CellSlot(neighbor);
        const bool crossing = (neighborSlot >> 9u) != myPage;  // ページの境の面
        const uint2 nIds = pagesRead.Load2(PlaneAddress(neighborSlot, SL_PLANE_A, 8u));
        const int nTemperature = (int)(pagesRead.Load(PlaneAddress(neighborSlot, SL_PLANE_C, 8u)) & 0xFFFFu);

        // 伝導(C-1a の形。k = 両側の小さい方。面の持ち主の側で丸める)
        const int k = (int)min(myConductance, Conductance(nIds));
        const uint axis = face % 3u;
        const int gain = face < 3u ? OwnerConduction(cell, axis, k, temperature, nTemperature)
                                   : -OwnerConduction(neighbor, axis, k, nTemperature, temperature);
        conduction += gain;
        if (crossing && gain != 0) {
            InterlockedAdd(gsFlux[face * 12u + SL_DEPOSIT_HEAT], gain * 256);
            InterlockedAdd(gsOther[face], -gain * 256);
        }

        const uint bits = NewFaceBits(cell, face, own);
        divergence += face < 3u ? f16tof32(bits) : -f16tof32(bits);
        const uint courant = Courant(bits);
        if (courant == 0u)
            continue;

        const bool positive = (bits & 0x8000u) == 0u;
        const uint neighborLimit = limits.Load(neighborSlot * 4u);
        if ((face < 3u) == positive) {  // 出る
            if (crossing)               // 隣の温度が風上から混ざる分(隣の入る面の Courant の和 ≤ 1 として)
                InterlockedAdd(gsOther[face], ((int)(courant >> 4u) * (temperature - nTemperature)) / 16);
            if (me.gas == 0u)
                continue;

            const uint flux = FaceFlux(me.gas, courant, FaceScale(myLimit, neighborLimit));
            [unroll] for (uint k2 = 0; k2 < 8u; ++k2) {
                const uint id = IdAt(ids, k2);
                if (id == 0u || substances[id].x != SL_PHASE_GAS)
                    continue;

                const uint moved = AmountAt(amounts, k2) * flux / me.gas;
                result.amounts[k2] -= moved;
                if (crossing && id < SL_DEPOSIT_SPECIES && moved != 0u)
                    InterlockedAdd(gsFlux[face * 12u + id], -(int)moved);
            }
            continue;
        }

        // 入る: 温度を風上から(熱は保存しない = D-709)と、上流の気体を物質ごとに
        heatIn += (int)(courant >> 4u) * (nTemperature - temperature);
        courantIn += courant >> 4u;
        if (crossing)
            InterlockedAdd(gsFlux[face * 12u + SL_DEPOSIT_HEAT],
                           ((int)(courant >> 4u) * (nTemperature - temperature)) / 16);

        const uint4 nAmounts = pagesRead.Load4(PlaneAddress(neighborSlot, SL_PLANE_B, 16u));
        const SlSummary upstream = Summarize(nIds, nAmounts);
        if (upstream.gas == 0u)
            continue;

        const uint flux = FaceFlux(upstream.gas, courant, FaceScale(neighborLimit, myLimit));
        [unroll] for (uint j = 0; j < 8u; ++j) {
            const uint id = IdAt(nIds, j);
            if (id == 0u || substances[id].x != SL_PHASE_GAS)
                continue;

            const uint moved = AmountAt(nAmounts, j) * flux / upstream.gas;
            if (moved == 0u)
                continue;

            AddGas(result, id, moved, dropped);
            if (crossing && id < SL_DEPOSIT_SPECIES)
                InterlockedAdd(gsFlux[face * 12u + id], (int)moved);
        }
    }

    uint2 newIds;
    uint4 newAmounts;
    PackCell(result, newIds, newAmounts);

    const int nextTemperature = clamp(temperature + heatIn / (int)max(courantIn, 4096u) + conduction, 0, 65535);

    // 圧のずれ(C-2b の η の組): p' −= c̃² dt div(u)/dx − η dt q、q ← (q + Δp')(1 − dt/τ)
    const float pressure = PressureOf(oldD);
    const float oscillation = f16tof32(c.y & 0xFFFFu);
    float nextPressure = 0.0f;
    if (IsOpen(me))
        nextPressure = pressure - soundSquaredDtOverDx * divergence - oscillationRelax * oscillation;
    const uint pressureBits = ToHalfNearest(nextPressure);
    const float change = f16tof32(pressureBits) - pressure;
    const uint deltaBits = ToHalfNearest(change);
    float nextOscillation = 0.0f;
    if (IsOpen(me))
        nextOscillation = (oscillation + change) * (1.0f - memoryRate);
    const uint oscillationBits = ToHalfNearest(nextOscillation);

    pagesWrite.Store2(PlaneAddress(slot, SL_PLANE_A, 8u), newIds);
    pagesWrite.Store4(PlaneAddress(slot, SL_PLANE_B, 16u), newAmounts);
    pagesWrite.Store2(PlaneAddress(slot, SL_PLANE_C, 8u),
                      uint2((uint)nextTemperature | (deltaBits << 16u), (c.y & 0xFFFF0000u) | oscillationBits));
    pagesWrite.Store(PlaneAddress(slot, SL_PLANE_D, 8u) + 4u, (own.y & 0xFFFFu) | (pressureBits << 16u));
    pagesWrite.Store2(PlaneAddress(slot, SL_PLANE_E, 8u), pagesRead.Load2(PlaneAddress(slot, SL_PLANE_E, 8u)));
    if (dropped != 0u)
        stats.InterlockedAdd(SL_STAT_DROPPED, dropped);

    // 変わった量 = max(|Δ量| ÷ ε量, |ΔT| ÷ εT, |Δu| ÷ εu, |Δp'| ÷ εp)(design-cells §5.1)
    float measure = abs((float)(nextTemperature - temperature)) * invEpsTemperature;
    [unroll] for (uint k3 = 0; k3 < 8u; ++k3)
        measure = max(measure, abs((float)AmountAt(newAmounts, k3) - (float)AmountAt(amounts, k3)) * invEpsAmount);
    [unroll] for (uint axis = 0; axis < 3u; ++axis)
        measure = max(measure, abs(FaceSpeed(own, axis) - FaceSpeed(oldD, axis)) * invEpsSpeed);
    measure = max(measure, abs(change) * invEpsPressure);
    return (uint)min(measure * 16.0f, 65535.0f);
}

void DepositDeviation(uint page, uint face, uint word) {
    uint neighborPage;
    if (!NeighborPage(PageCoord(page), face, neighborPage) || !PageAsleep(neighborPage))
        return;

    const uint neighborFace = (face + 3u) % 6u;
    const uint address = (neighborPage * SL_DEPOSIT_PAGE_WORDS + neighborFace * 12u + word) * 4u;
    const int actual = word == SL_DEPOSIT_HEAT ? gsOther[face] : -gsFlux[face * 12u + word];
    const int frozen = word == SL_DEPOSIT_HEAT ? (int)faceFlux.Load(address)
                                               : FrozenInflow(neighborPage, neighborFace, word);
    const int value = actual - frozen;
    if (value == 0)
        return;

    uint original = 0;
    deposits.InterlockedAdd(address, (uint)value, original);
    const uint wakeAt = word == SL_DEPOSIT_HEAT ? depositWakeHeat : depositWakeAmount;
    if ((uint)abs((int)original + value) >= wakeAt)
        headers.InterlockedOr(neighborPage * SL_HEADER_BYTES + SL_H_WAKE, SL_WAKE_DEPOSIT);
}

groupshared uint gsChange;
groupshared uint gsFaceChange[6];
groupshared uint gsSunlit;

[numthreads(8, 8, 8)] void SlApply(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID,
                                   uint index : SV_GroupIndex) {
    const uint page = ListedPage(group);
    if (index == 0u) {
        gsChange = 0u;
        gsSunlit = 0u;
    }
    if (index < 6u) {
        gsFaceChange[index] = 0u;
        gsOther[index] = 0;
    }
    if (index < SL_DEPOSIT_PAGE_WORDS)
        gsFlux[index] = 0;
    GroupMemoryBarrierWithGroupSync();

    const uint3 cell = ListedCell(page, local);
    const uint change = ApplyCell(cell, page);
    InterlockedMax(gsChange, change);
    if ((flags & SL_FLAG_SUN) != 0u && SunExposed(cell, pagesRead.Load2(PlaneAddress(CellSlot(cell), SL_PLANE_A, 8u))))
        gsSunlit = 1u;
    [unroll] for (uint face = 0; face < 6u; ++face) {
        if (OnPageFace(local, face))
            InterlockedMax(gsFaceChange[face], change);
    }
    GroupMemoryBarrierWithGroupSync();

    const uint base = page * SL_HEADER_BYTES;
    if (index == 0u) {
        headers.Store(base + SL_H_CHANGE, gsChange);
        const uint state = headers.Load(base + SL_H_FLAGS);
        headers.Store(base + SL_H_FLAGS, (state & ~SL_SUNLIT) | (gsSunlit != 0u ? SL_SUNLIT : 0u));
        if ((flags & SL_FLAG_RECORD) != 0u && gsChange >= 16u && tick >= markTick)
            headers.InterlockedMin(base + SL_H_FIRST_CHANGE, tick);
        if ((flags & SL_FLAG_RECORD) != 0u && tick >= markTick && page < SL_STAT_PAGE_MAX_COUNT)
            stats.InterlockedMax(SL_STAT_PAGE_MAX + page * 4u, gsChange);
    }

    // 面の流れを記録: 熱は 6 面とも自分の入り(スリープした時の値として残る)。物質は + 側の 3 面の F0 を、向こうも
    // 起きている時だけ書き換える(片方がスリープしている間は F0 を変えない = 起きた時のまとめが同じ値を使う)
    if (index < SL_DEPOSIT_PAGE_WORDS) {
        const uint face = index / 12u;
        const uint word = index % 12u;
        uint neighborPage;
        const bool hasNeighbor = NeighborPage(PageCoord(page), face, neighborPage);
        const bool liveFace = face < 3u && word < SL_DEPOSIT_SPECIES && (!hasNeighbor || !PageAsleep(neighborPage));
        if (word == SL_DEPOSIT_HEAT || liveFace)
            faceFlux.Store((page * SL_DEPOSIT_PAGE_WORDS + index) * 4u, (uint)gsFlux[index]);
    }

    // スリープ中の隣の預かり += 隣から見た実際の入り − 隣がスリープした時の入り f0(閾値を超えたら起こす)
    if (SleepOn() && index < SL_DEPOSIT_PAGE_WORDS && index % 12u <= SL_DEPOSIT_HEAT)
        DepositDeviation(page, index / 12u, index % 12u);

    // 境のセルが変わった面の向こうのページを起こす(起きているページには「まだスリープしない」の印)
    uint neighborPage;
    if (SleepOn() && index < 6u && gsFaceChange[index] >= 16u && NeighborPage(PageCoord(page), index, neighborPage))
        headers.InterlockedOr(neighborPage * SL_HEADER_BYTES + SL_H_WAKE, SL_WAKE_NEIGHBOR);
}

// --- ⑤ スリープ ---------------------------------------------------------------------------------------------
groupshared uint gsSleep;

[numthreads(64, 1, 1)] void SlSleep(uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
    const uint page = ListedPage(group);
    const uint base = page * SL_HEADER_BYTES;
    if (index == 0u) {
        const uint change = headers.Load(base + SL_H_CHANGE);
        const uint wake = headers.Load(base + SL_H_WAKE);
        // 静かなティックの数(下 16 bit)と、その間の変わった量の和(上 16 bit。ゆっくり変わり続ける所はスリープしない)
        const uint word = headers.Load(base + SL_H_QUIET);
        uint quiet = word & 0xFFFFu;
        uint drift = word >> 16u;
        const bool still = change < 16u && (wake & ~SL_WAKE_PERIODIC) == 0u && !Forced(PageCoord(page));
        quiet = still ? quiet + 1u : 0u;
        drift = still ? min(drift + change, 65535u) : 0u;
        gsSleep = quiet >= quietTicksToSleep && drift < driftLimit ? 1u : 0u;
        if (quiet >= quietTicksToSleep && gsSleep == 0u) {  // 窓を新しくして測り直す
            quiet = 0u;
            drift = 0u;
        }
        headers.Store(base + SL_H_QUIET, quiet | (drift << 16u));
        if (gsSleep != 0u) {
            headers.Store(base + SL_H_FLAGS, headers.Load(base + SL_H_FLAGS) | SL_ASLEEP);
            headers.Store(base + SL_H_SUN, sunNow);
            headers.Store(base + SL_H_SLEEP_TICK, tick + 1u);
            stats.InterlockedAdd(SL_STAT_SLEEPS, 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gsSleep == 0u)
        return;

    // 書きのページ(最新)を読みのページへ写し、2 枚を揃える(スリープ中はどちらも読まれる)
    const uint first = page * SL_PAGE_BYTES;
    [unroll] for (uint i = 0; i < 24u; ++i) {
        const uint offset = first + (i * 64u + index) * 16u;
        pagesRead.Store4(offset, pagesWrite.Load4(offset));
    }
}

    // --- ⑥ ティックの終わり ---------------------------------------------------------------------------------------
    [numthreads(1, 1, 1)] void SlTickEnd() {
    stats.Store(SL_STAT_RING + (tick & 1023u) * 4u, dispatchArgs.Load(0));
    dispatchArgs.Store4(0, uint4(0u, 1u, 1u, 0u));
    dispatchArgs.Store4(SL_WOKE_ARGS, uint4(0u, 1u, 1u, 0u));
}
