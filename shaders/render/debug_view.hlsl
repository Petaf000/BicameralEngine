// debug_view.hlsl — 世界の見る体積(N³ のセル。sim/world_port.h の WorldViewVolume)のデバッグ表示(T-0015。前は z = 32 の面だけ: T-0004・T-0005)。
// 格子の大きさ N・抽出の区画の先頭・物理の座標からセルへの倍率と原点は、フレームの定数の値で受ける(T-1441。格子の大きさを焼き込まない)。
// 色分けする量は 4 通り(T-0089): 温度と、抽出に写す物質の枠 1〜3(抽出の 4 語。common/view_volume.hlsli。どの物質か・色が 1 になる量・
// 幅からの減りを塗るかはパッケージの view_quantities。T-0399)。
//
// データの流れ: シミュ(compute キュー)が抽出の 5 組のどれかに全部のセルと活性の印を書く → 描画(direct キュー)がフェンスを待ってから、
// フレームの定数(frame。CPU がフレームごとに書く。engine/src/render/debug_view_constants.h と同じ並び)が指す組を読む(06 §4)。
// ティックの間の補間(T-1575・ADR-0621): 定数が「表示する時刻」を挟む古い方の組と重みを持てば、連続の量(セルの温度と量・物の位置と回転)を
// 2 組から混ぜる。離散の量(活性の印)は新しい方。
// 画面いっぱいの三角形 1 枚で、画素ごとにカメラの光線を作り(engine/src/render/debug_camera.h と同じ式)、格子をセルごとに辿る(DDA)。
// 表示は 3 通り: 吸収と発光・光線の上の最大値・断面。重ね書き: 格子の枠・断面の枠(クリックがつつく面)・活性なブロック・色の凡例。
// 物(T-0098): 抽出の物の欄の動く物を、回った箱として描く(立体では不透明な面と辺、断面では切り口)。物理の座標も格子の座標も y が上なので、
// 見る体積の原点とセルの大きさ(定数の倍率と原点)だけで置く(probe_sim.hlsli の対応。T-0619・T-1441)。
// 浮動小数点はここ(描画)だけ。決定性は求めない(10 の目的)。
#include "common/view_volume.hlsli"

StructuredBuffer<uint32_t> extraction0 : register(t0);
StructuredBuffer<uint32_t> extraction1 : register(t1);
StructuredBuffer<uint32_t> extraction2 : register(t2);
StructuredBuffer<uint32_t> extraction3 : register(t3);
StructuredBuffer<uint32_t> extraction4 : register(t4);
StructuredBuffer<uint32_t> extraction5 : register(t5);
StructuredBuffer<uint32_t> extraction6 : register(t6);
ByteAddressBuffer frame : register(t7);  // DebugViewConstants(148 バイト)

// --- 表示の仕方と重ね書き(render/debug_view_constants.h の DebugViewMode・VIEW_FLAG_*)---
static const uint32_t VIEW_MODE_VOLUME = 0;
static const uint32_t VIEW_MODE_MAXIMUM = 1;
static const uint32_t VIEW_MODE_SLICE = 2;

static const uint32_t VIEW_FLAG_ACTIVE_BLOCKS = 1;
static const uint32_t VIEW_FLAG_LOGARITHMIC = 2;
static const uint32_t
    VIEW_QUANTITY_SHIFT = 8;  // flags のビット 8〜9 = 色分けする量(render/debug_view_constants.h の DebugViewQuantity)
static const uint32_t VIEW_QUANTITY_TEMPERATURE = 0;
static const uint32_t VIEW_DEPLETION_SHIFT = 12;  // flags のビット 12〜14 = 物質の枠 1〜3 は幅からの減りを塗る(T-0399)

// --- 量を 0〜1 にする幅 ---
static const float AMBIENT_KELVIN = 300.0;    // 温度はこれより上の分
static const float HOT_KELVIN_SPAN = 1700.0;  // 300 K + 1700 K = 2000 K で 1

// --- 色 ---
static const float3 BACKGROUND = float3(0.02, 0.02, 0.03);
static const float3 FRAME_COLOR = float3(0.35, 0.37, 0.45);
static const float3 SLICE_FRAME_COLOR = float3(0.95, 0.8, 0.25);
static const float3 ACTIVE_COLOR = float3(0.15, 0.75, 0.95);
static const float3 BODY_COLOR = float3(0.62, 0.6, 0.56);        // 物の面(熱の色と混ざらない灰色)
static const float3 BODY_EDGE_COLOR = float3(0.12, 0.12, 0.14);  // 物の辺・切り口の縁
static const float3 BODY_LIGHT = float3(0.35, 0.8, -0.48);       // 面の明るさの向き(格子の座標。上 = +y)

// 断面の熱の無いセル(面の広がりが見えるように)
static const float3 COLD_SLICE_COLOR = float3(0.05, 0.06, 0.1);

// --- 光線の進め方 ---
// 1 セルの長さあたりの濃さ(最大の熱で。熱の 3 乗で薄くし、奥の熱い所が透けて見えるように)
static const float VOLUME_DENSITY = 0.25;

// 活性なブロックの薄い色(1 セルの長さあたり)
static const float ACTIVE_DENSITY = 0.012;

// ここまで不透明になったら、奥は見えないので打ち切る
static const float OPAQUE_ENOUGH = 0.995;

// 格子の枠の線の太さ(画素)
static const float LINE_WIDTH_PIXELS = 1.2;

// フレームの定数(render/debug_view_constants.h の DebugViewConstants と同じ並び。148 バイト)
struct ViewConstants {
    // --- 何をどこに描くか ---
    uint32_t extraction;  // 読む抽出(0〜6。補間する時は新しい方)
    float2 viewport;      // 描く大きさ(画素)
    uint32_t flags;       // VIEW_FLAG_* の組み合わせ

    // --- 表示の仕方 ---
    uint32_t mode;           // VIEW_MODE_*
    uint32_t sliceAxis;      // 断面の軸(0 = x・1 = y・2 = z)
    uint32_t slicePosition;  // 断面のセルの番号(クリックがつつく面)

    // --- カメラ(render/debug_camera.h の CameraBasis と同じ式)---
    bool orthographic;  // 平行投影か(false なら透視)
    float3 position;    // 目の位置(セル)
    float3 forward;     // 見ている向き
    float3 right;       // 画面の半分の幅の分(透視は向きの傾き、平行は世界の長さ)
    float3 up;          // 画面の半分の高さの分

    // --- 物質の枠 1〜3 の色が 1 になる量(µmol。0 = 塗らない。T-0399)---
    float3 speciesSpans;

    // --- ティックの間の補間(バイト 140〜147。T-1575)---
    uint32_t previousExtraction;  // 表示する時刻を挟む古い方の抽出
    float previousWeight;         // その重み(0 = 新しい方だけ)
    uint32_t marchStride;         // セルを読む間隔(描画の質の段。T-1576)
    uint32_t renderLoad;          // 試験用の描画の負荷(読んだセルごとの計算の回数。0 = 無し)

    // 見る体積(バイト 112〜139)は、引数に constants を持たない関数からも読むので ViewCellsPerSide などで直接読む
};

// --- 見る体積(フレームの定数のバイト 112〜139。T-1441)---

// 1 辺のセルの数 N
uint32_t ViewCellsPerSide() {
    return frame.Load(112);
}

float ViewGridExtent() {
    return (float)ViewCellsPerSide();
}

// 抽出の区画の先頭(語。セル N³ × 4 語の後ろ: ブロックの活性の印・物の欄)
uint32_t ViewBlockFlagsOffset() {
    return frame.Load(116);
}

uint32_t ViewBodyOffset() {
    return frame.Load(120);
}

// 物理の座標(2^-20 m)→ 見る体積のセル: 物理 × 倍率 − 原点(セル)
float3 ViewPhysicsOriginCells() {
    return asfloat(frame.Load3(124));
}

float ViewCellsPerPhysicsUnit() {
    return asfloat(frame.Load(136));
}

// 格子を斜めに抜けるときのセルの数の上限
uint32_t MaxMarchSteps() {
    return ViewCellsPerSide() * 3 + 4;
}

ViewConstants LoadConstants() {
    const uint4 word0 = frame.Load4(0);
    const uint4 word1 = frame.Load4(16);
    ViewConstants constants;
    constants.extraction = word0.x;
    constants.viewport = float2(word0.y, word0.z);
    constants.flags = word0.w;
    constants.mode = word1.x;
    constants.sliceAxis = word1.y;
    constants.slicePosition = word1.z;
    constants.orthographic = word1.w != 0;
    constants.position = asfloat(frame.Load3(32));
    constants.forward = asfloat(frame.Load3(48));
    constants.right = asfloat(frame.Load3(64));
    constants.up = asfloat(frame.Load3(80));
    constants.speciesSpans = asfloat(frame.Load3(96));
    const uint2 blend = frame.Load2(140);
    constants.previousExtraction = blend.x;
    constants.previousWeight = saturate(asfloat(blend.y));
    const uint2 quality = frame.Load2(148);
    constants.marchStride = max(quality.x, 1u);
    constants.renderLoad = quality.y;

    return constants;
}

uint32_t LoadExtraction(uint32_t extraction, uint32_t index) {
    if (extraction == 0)
        return extraction0[index];

    if (extraction == 1)
        return extraction1[index];

    if (extraction == 2)
        return extraction2[index];

    if (extraction == 3)
        return extraction3[index];

    if (extraction == 4)
        return extraction4[index];

    if (extraction == 5)
        return extraction5[index];

    return extraction6[index];
}

// 世界のセルの 4 語の始まり
uint32_t CellWordBase(uint3 cell) {
    const uint32_t n = ViewCellsPerSide();

    return ((cell.z * n + cell.y) * n + cell.x) * VIEW_VOLUME_CELL_WORDS;
}

bool IsBlockActive(uint32_t extraction, uint3 cell) {
    const uint32_t blocksPerSide = ViewCellsPerSide() / VIEW_VOLUME_BLOCK_EDGE;
    const uint3 block = cell / VIEW_VOLUME_BLOCK_EDGE;
    const uint32_t index = (block.z * blocksPerSide + block.y) * blocksPerSide + block.x;

    return LoadExtraction(extraction, ViewBlockFlagsOffset() + index) != 0;
}

// --- 色 ---

// 量(幅 span で 1 になる値)を 0〜1 に。対数(広がった先の小さな値まで見える。1/1000 の幅から)か線形
float Normalized(float value, float span, uint32_t flags) {
    const float fraction = saturate(value / span);  // HLSL の linear は補間の修飾子
    if ((flags & VIEW_FLAG_LOGARITHMIC) != 0)
        return saturate(log2(fraction * 1000.0 + 1.0) / log2(1001.0));

    return fraction;
}

// セル(4 語が wordBase から)の色分けする量を 0〜1 に(flags が選ぶ量)
float WordsAmount(ViewConstants constants, uint32_t wordBase) {
    const uint32_t quantity = (constants.flags >> VIEW_QUANTITY_SHIFT) & 3;
    float value = (float)LoadExtraction(constants.extraction, wordBase + quantity);
    // 世界のセル(区画の先頭より前)だけ、表示する時刻を挟む古い方の抽出と混ぜる
    if (constants.previousWeight > 0.0 && wordBase < ViewBlockFlagsOffset()) {
        const float previous = (float)LoadExtraction(constants.previousExtraction, wordBase + quantity);
        value = lerp(value, previous, constants.previousWeight);
    }
    if (quantity == VIEW_QUANTITY_TEMPERATURE)
        return Normalized(max(value * 0.001 - AMBIENT_KELVIN, 0.0), HOT_KELVIN_SPAN, constants.flags);

    // 物質の枠: 幅で 1。減りの枠は 幅 − 量(空気の酸素の減りなど)。幅 0(書いていない枠)は塗らない
    const uint32_t slot = quantity - 1;
    const float span = constants.speciesSpans[slot];
    if (span <= 0.0)
        return 0.0;

    if (((constants.flags >> (VIEW_DEPLETION_SHIFT + slot)) & 1) != 0)
        return Normalized(max(span - value, 0.0), span, constants.flags);

    return Normalized(value, span, constants.flags);
}

float CellAmount(ViewConstants constants, uint3 cell) {
    return WordsAmount(constants, CellWordBase(cell));
}

// 黒 → 赤 → 黄 → 白
float3 HeatColor(float amount) {
    return saturate(float3(amount * 3.0, amount * 3.0 - 1.0, amount * 3.0 - 2.0));
}

// --- 光線 ---

struct Ray {
    float3 origin;
    float3 direction;
};

// 画素の中心(SV_Position)を通る光線(debug_camera.cpp の RayThroughPixel と同じ)
Ray MakeRay(ViewConstants constants, float2 pixel) {
    const float u = 2.0 * pixel.x / constants.viewport.x - 1.0;
    const float v = 1.0 - 2.0 * pixel.y / constants.viewport.y;
    const float3 offset = constants.right * u + constants.up * v;
    Ray ray;
    ray.origin = constants.orthographic ? constants.position + offset : constants.position;
    ray.direction = constants.orthographic ? constants.forward : constants.forward + offset;

    return ray;
}

// 光線の t での 1 画素の世界の大きさ(線の太さに使う)
float PixelSize(ViewConstants constants, float t) {
    const float scale = 2.0 * length(constants.up) / constants.viewport.y;
    return constants.orthographic ? scale : scale * t;
}

// 箱 [boxLow, boxHigh] との交わり(入る t・出る t)。当たらなければ enter > exit
float2 IntersectBox(Ray ray, float3 boxLow, float3 boxHigh) {
    const float3 inverse = 1.0 / ray.direction;  // 0 の成分は ±inf(比較はそのまま効く)
    const float3 near = (boxLow - ray.origin) * inverse;
    const float3 far = (boxHigh - ray.origin) * inverse;
    const float3 low = min(near, far);
    const float3 high = max(near, far);

    return float2(max(max(max(low.x, low.y), low.z), 0.0), min(min(high.x, high.y), high.z));
}

// 箱の面の上の点が、辺(2 つの軸で端)の近くか
bool OnBoxEdge(float3 location, float3 boxLow, float3 boxHigh, float width) {
    const float3 distance = min(location - boxLow, boxHigh - location);
    const uint32_t nearCount = (distance.x < width ? 1 : 0) + (distance.y < width ? 1 : 0) +
                               (distance.z < width ? 1 : 0);

    return nearCount >= 2;
}

// 格子の箱 [0, 1 辺]³
float2 IntersectGrid(Ray ray) {
    return IntersectBox(ray, 0.0, ViewGridExtent());
}

bool OnGridEdge(float3 location, float width) {
    return OnBoxEdge(location, 0.0, ViewGridExtent(), width);
}

// --- 物(T-0098。抽出の物の欄、並びは common/view_volume.hlsli)---

struct BodyView {
    float3 center;      // 格子の座標
    float3x3 rotation;  // 局所 → 格子(列が局所の軸)
    float3 halfExtent;  // セル
    bool visible;       // 動く物で、世界にいる
};

float LoadExtractionInt64(uint32_t extraction, uint32_t index) {
    const uint32_t low = LoadExtraction(extraction, index);
    const int high = asint(LoadExtraction(extraction, index + 1));

    return (float)high * 4294967296.0 + (float)low;
}

uint32_t BodyViewBase(uint32_t index) {
    return ViewBodyOffset() + VIEW_VOLUME_BODY_HEADER_WORDS + index * VIEW_VOLUME_BODY_WORDS;
}

// 物の中心(格子の座標)
float3 LoadBodyCenter(uint32_t extraction, uint32_t base) {
    return float3(LoadExtractionInt64(extraction, base), LoadExtractionInt64(extraction, base + 2),
                  LoadExtractionInt64(extraction, base + 4)) *
               ViewCellsPerPhysicsUnit() -
           ViewPhysicsOriginCells();
}

// 物の回転(単位の四元数。物理の 2^-30 の固定小数点)
float4 LoadBodyRotation(uint32_t extraction, uint32_t base) {
    return float4(asint(LoadExtraction(extraction, base + 6)), asint(LoadExtraction(extraction, base + 7)),
                  asint(LoadExtraction(extraction, base + 8)), asint(LoadExtraction(extraction, base + 9))) /
           1073741824.0;
}

uint32_t BodyViewCount(uint32_t extraction) {
    return min(LoadExtraction(extraction, ViewBodyOffset()), VIEW_VOLUME_MAX_BODIES);
}

// 物 index の見た目。表示する時刻を挟む古い方の抽出があれば、位置は線形・回転は nlerp(向きを揃えてから)で混ぜる(T-1575)。
// 物の並びは組どうしで同じ番号 = 同じ物(物の数が違う組は混ぜない)
BodyView LoadBodyView(ViewConstants constants, uint32_t index) {
    const uint32_t extraction = constants.extraction;
    const uint32_t base = BodyViewBase(index);
    const float cellsPerUnit = ViewCellsPerPhysicsUnit();
    float3 position = LoadBodyCenter(extraction, base);
    float4 q = LoadBodyRotation(extraction, base);
    const uint32_t previous = constants.previousExtraction;
    if (constants.previousWeight > 0.0 && BodyViewCount(previous) == BodyViewCount(extraction)) {
        const float4 previousQ = LoadBodyRotation(previous, base);
        position = lerp(position, LoadBodyCenter(previous, base), constants.previousWeight);
        const float4 mixed = lerp(q, dot(q, previousQ) < 0.0 ? -previousQ : previousQ, constants.previousWeight);
        const float length2 = dot(mixed, mixed);
        if (length2 > 0.0)
            q = mixed * rsqrt(length2);
    }

    const uint32_t flags = LoadExtraction(extraction, base + 13);

    // 物理の回転の行列(行 i・列 j)。格子と物理は同じ向きなので、そのまま局所 → 格子
    const float3x3 r = float3x3(
        1 - 2 * (q.y * q.y + q.z * q.z), 2 * (q.x * q.y - q.w * q.z), 2 * (q.x * q.z + q.w * q.y),
        2 * (q.x * q.y + q.w * q.z), 1 - 2 * (q.x * q.x + q.z * q.z), 2 * (q.y * q.z - q.w * q.x),
        2 * (q.x * q.z - q.w * q.y), 2 * (q.y * q.z + q.w * q.x), 1 - 2 * (q.x * q.x + q.y * q.y));

    BodyView body;
    body.center = position;
    body.rotation = r;
    body.halfExtent = float3(asint(LoadExtraction(extraction, base + 10)), asint(LoadExtraction(extraction, base + 11)),
                             asint(LoadExtraction(extraction, base + 12))) *
                      cellsPerUnit;
    body.visible = (flags & (VIEW_VOLUME_BODY_DYNAMIC | VIEW_VOLUME_BODY_ACTIVE)) ==
                   (VIEW_VOLUME_BODY_DYNAMIC | VIEW_VOLUME_BODY_ACTIVE);

    return body;
}

// 格子の点を物の局所座標へ(回転は直交なので逆は転置)
float3 ToBodyLocal(BodyView body, float3 location) {
    return mul(location - body.center, body.rotation);
}

struct BodyHit {
    bool hit;
    float t;
    float3 normal;  // 格子の向き
    float3 local;   // 当たった点(局所)
    float3 halfExtent;
};

// 光線が一番手前で当たる物(局所座標で箱と交わる)
BodyHit IntersectBodies(ViewConstants constants, Ray ray) {
    BodyHit best;
    best.hit = false;
    best.t = 1e30;
    best.normal = 0;
    best.local = 0;
    best.halfExtent = 0;
    const uint32_t count = BodyViewCount(constants.extraction);
    for (uint32_t index = 0; index < count; ++index) {
        const BodyView body = LoadBodyView(constants, index);
        if (!body.visible)
            continue;

        Ray local;
        local.origin = ToBodyLocal(body, ray.origin);
        local.direction = mul(ray.direction, body.rotation);
        const float3 inverse = 1.0 / local.direction;
        const float3 near = (-body.halfExtent - local.origin) * inverse;
        const float3 far = (body.halfExtent - local.origin) * inverse;
        const float3 low = min(near, far);
        const float enter = max(max(low.x, low.y), low.z);
        const float3 high = max(near, far);
        const float exit = min(min(high.x, high.y), high.z);
        if (enter > exit || enter <= 0.0 || enter >= best.t)
            continue;

        // 入った面の軸(一番遅く入った板)と、光線に向かう側の法線
        const float3 axisMask = float3(low.x == enter, low.y == enter && low.x != enter,
                                       low.z == enter && low.x != enter && low.y != enter);
        const float3 localNormal = -sign(local.direction) * axisMask;
        best.hit = true;
        best.t = enter;
        best.normal = mul(body.rotation, localNormal);
        best.local = local.origin + local.direction * enter;
        best.halfExtent = body.halfExtent;
    }

    return best;
}

// 物の面の色(向きで明るさを変え、辺は暗く)
float3 BodyFaceColor(ViewConstants constants, BodyHit hit) {
    const float light = 0.35 + 0.65 * saturate(dot(hit.normal, normalize(BODY_LIGHT)));
    const float width = LINE_WIDTH_PIXELS * PixelSize(constants, hit.t);

    return OnBoxEdge(hit.local, -hit.halfExtent, hit.halfExtent, width) ? BODY_EDGE_COLOR : BODY_COLOR * light;
}

// 断面の点が物の中なら、切り口の色(縁は暗く)。どの物にも入っていなければ false
bool BodySliceColor(ViewConstants constants, float3 location, float width, out float3 color) {
    color = 0;
    const uint32_t count = BodyViewCount(constants.extraction);
    for (uint32_t index = 0; index < count; ++index) {
        const BodyView body = LoadBodyView(constants, index);
        if (!body.visible)
            continue;

        const float3 inside = body.halfExtent - abs(ToBodyLocal(body, location));
        if (any(inside < 0.0))
            continue;

        color = min(min(inside.x, inside.y), inside.z) < width ? BODY_EDGE_COLOR : BODY_COLOR;
        return true;
    }

    return false;
}

// --- 格子を辿る ---

struct March {
    float3 color;        // 前から重ねた色(ボリューム)
    float opacity;       // 前から重ねた不透明度
    float maximum;       // 光線の上の最大(0〜1)
    float activeLength;  // 活性なブロックの中を通った長さ(セル)
};

// 試験用の描画の負荷(--render-load。T-1576): 絵を変えない計算を iterations 回(いつも 0 を返すが、コンパイラが消せないように値に依る)
float RenderLoad(uint32_t iterations, float seed) {
    float value = seed;
    for (uint32_t index = 0; index < iterations; ++index)
        value = frac(sin(value * 12.9898 + 78.233) * 43758.5453);

    return value < -1.0 ? value : 0.0;  // frac は 0 以上なのでいつも 0(絵は変えない)
}

// セルごとに前から重ねる(吸収と発光)。最大値と活性なブロックの長さも数える
March MarchGrid(ViewConstants constants, Ray ray, float2 range) {
    March march;
    march.color = 0;
    march.opacity = 0;
    march.maximum = 0;
    march.activeLength = 0;
    const float directionLength = length(ray.direction);
    const float3 inverse = 1.0 / ray.direction;
    const float3 start = ray.origin + ray.direction * range.x;
    const int cellsPerSide = (int)ViewCellsPerSide();
    const uint32_t maxSteps = MaxMarchSteps();
    int3 cell = clamp((int3)floor(start + ray.direction * 1e-4), 0, cellsPerSide - 1);
    const int3 step = int3(sign(ray.direction));
    const float3 nextBoundary = (float3)cell + max(float3(step), 0.0);
    float3 tMax = select(step != 0, (nextBoundary - ray.origin) * inverse, (float3)1e30);
    const float3 tDelta = select(step != 0, abs(inverse), (float3)1e30);
    float t = range.x;

    // 描画の質の段(T-1576): marchStride セルごとに読み、間のセルは読んだ値で埋める(読みと計算が 1 / marchStride になる)
    float amount = 0;
    bool active = false;
    for (uint32_t index = 0; index < maxSteps && t < range.y; ++index) {
        const float tNext = min(min(min(tMax.x, tMax.y), tMax.z), range.y);
        const float segment = max(tNext - t, 0.0) * directionLength;
        if (index % constants.marchStride == 0) {
            const uint3 current = (uint3)cell;
            amount = CellAmount(constants, current) + RenderLoad(constants.renderLoad, segment);
            active = (constants.flags & VIEW_FLAG_ACTIVE_BLOCKS) != 0 && IsBlockActive(constants.extraction, current);
        }

        march.maximum = max(march.maximum, amount);
        march.activeLength += active ? segment : 0.0;
        const float alpha = 1.0 - exp(-(amount * amount * amount * VOLUME_DENSITY + (active ? ACTIVE_DENSITY : 0.0)) *
                                      segment);
        const float3 emitted = amount > 0.0 ? HeatColor(amount) * 1.5 : ACTIVE_COLOR;
        march.color += (1.0 - march.opacity) * alpha * emitted;
        march.opacity += (1.0 - march.opacity) * alpha;
        if (constants.mode == VIEW_MODE_VOLUME && march.opacity > OPAQUE_ENOUGH)
            break;

        // 次のセルへ(いちばん近い境界の軸)
        if (tMax.x <= tMax.y && tMax.x <= tMax.z) {
            cell.x += step.x;
            tMax.x += tDelta.x;
        } else if (tMax.y <= tMax.z) {
            cell.y += step.y;
            tMax.y += tDelta.y;
        } else {
            cell.z += step.z;
            tMax.z += tDelta.z;
        }

        t = tNext;
        if (any(cell < 0) || any(cell >= cellsPerSide))
            break;
    }

    return march;
}

// --- 断面 ---

struct SliceHit {
    bool hit;
    float t;
    float3 location;
};

// 断面(軸 sliceAxis の座標 = 位置 + 0.5)と光線の交わり(格子の中だけ)
SliceHit IntersectSlice(ViewConstants constants, Ray ray) {
    SliceHit result;
    result.hit = false;
    result.t = 0;
    result.location = 0;
    const float along = ray.direction[constants.sliceAxis];
    if (abs(along) < 1e-6)
        return result;

    const float plane = (float)constants.slicePosition + 0.5;
    result.t = (plane - ray.origin[constants.sliceAxis]) / along;
    result.location = ray.origin + ray.direction * result.t;
    // 軸の座標はちょうど面に(丸めの揺れで上下のセルが混ざらないように)
    result.location[constants.sliceAxis] = plane;
    result.hit = result.t >= 0.0 && all(result.location >= 0.0) && all(result.location < ViewGridExtent());

    return result;
}

// 断面の色(活性なブロックは薄い色を重ねる)
float3 SliceColor(ViewConstants constants, float3 location) {
    const uint3 cell = min((uint3)location, ViewCellsPerSide() - 1);
    const float amount = CellAmount(constants, cell);
    const float3 color = amount > 0.0 ? HeatColor(amount) : COLD_SLICE_COLOR;

    const bool active = (constants.flags & VIEW_FLAG_ACTIVE_BLOCKS) != 0 && IsBlockActive(constants.extraction, cell);

    return active ? lerp(color, ACTIVE_COLOR, 0.25) : color;
}

// 断面の四角の縁(軸以外の 2 つの軸のどちらかが格子の端)
bool OnSliceFrame(ViewConstants constants, float3 location, float width) {
    const float3 distance = min(location, ViewGridExtent() - location);
    float nearest = 1e30;
    [unroll] for (uint32_t axis = 0; axis < 3; ++axis) {
        if (axis != constants.sliceAxis)
            nearest = min(nearest, distance[axis]);
    }

    return nearest < width;
}

// --- 凡例(左下の色の帯)---

bool Legend(float2 pixel, float2 viewport, uint32_t flags, out float3 color) {
    const float2 size = float2(256.0, 12.0);
    const float2 inside = pixel - float2(16.0, viewport.y - 28.0);
    color = 0;
    if (any(inside < -1.0) || any(inside > size + 1.0))
        return false;

    if (any(inside < 0.0) || any(inside > size)) {
        color = FRAME_COLOR;  // 帯の縁(1 画素)
        return true;
    }

    const float2 local = inside / size;
    color = HeatColor(local.x);
    // 目盛り: 対数なら 10 倍ごと(幅の 1/1000・1/100・1/10・1)、線形なら 1/4 ごと
    const float divisions = (flags & VIEW_FLAG_LOGARITHMIC) != 0 ? 3.0 : 4.0;
    const float tickDistancePixels = abs(frac(local.x * divisions + 0.5) - 0.5) / divisions * size.x;
    if (tickDistancePixels < 0.75 && local.y > 0.5)
        color = 1.0;

    return true;
}

// --- 入口 ---

struct VertexOutput {
    float4 position : SV_Position;
};

// 頂点バッファなしで画面を覆う三角形(頂点 3 つ)
VertexOutput VSMain(uint vertexId : SV_VertexID) {
    const float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
    VertexOutput output;
    output.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);

    return output;
}

float4 PSMain(VertexOutput input) : SV_Target {
    const ViewConstants constants = LoadConstants();
    const float2 pixel = input.position.xy;
    float3 legend;
    if (Legend(pixel, constants.viewport, constants.flags, legend))
        return float4(legend, 1);

    const Ray ray = MakeRay(constants, pixel);
    const float2 range = IntersectGrid(ray);
    BodyHit body = (BodyHit)0;  // 断面の表示では物は切り口だけ(BodySliceColor)
    if (constants.mode != VIEW_MODE_SLICE)
        body = IntersectBodies(constants, ray);

    if (range.x >= range.y)
        return float4(body.hit ? BodyFaceColor(constants, body) : BACKGROUND, 1);

    const float3 enter = ray.origin + ray.direction * range.x;
    const float3 exit = ray.origin + ray.direction * range.y;
    const bool frontEdge = OnGridEdge(enter, LINE_WIDTH_PIXELS * PixelSize(constants, range.x));
    const bool backEdge = OnGridEdge(exit, LINE_WIDTH_PIXELS * PixelSize(constants, range.y));
    const SliceHit slice = IntersectSlice(constants, ray);
    const bool sliceFrame = slice.hit &&
                            OnSliceFrame(constants, slice.location, LINE_WIDTH_PIXELS * PixelSize(constants, slice.t));

    // 断面の表示: 断面だけを不透明に(枠は上に)
    if (constants.mode == VIEW_MODE_SLICE) {
        const float slicePixel = PixelSize(constants, slice.t);
        if (sliceFrame)
            return float4(SLICE_FRAME_COLOR, 1);

        float3 bodySlice;
        if (slice.hit && BodySliceColor(constants, slice.location, LINE_WIDTH_PIXELS * slicePixel, bodySlice))
            return float4(bodySlice, 1);

        if (slice.hit)
            return float4(SliceColor(constants, slice.location), 1);

        return float4(frontEdge || backEdge ? FRAME_COLOR : BACKGROUND, 1);
    }

    // 物に当たったら、格子はその手前までだけ辿り、後ろを物の面にする
    const float2 marchRange = float2(range.x, body.hit ? min(range.y, max(body.t, range.x)) : range.y);
    const float3 behind = body.hit ? BodyFaceColor(constants, body) : BACKGROUND;
    const March march = MarchGrid(constants, ray, marchRange);
    float3 color;
    if (constants.mode == VIEW_MODE_MAXIMUM) {
        color = march.maximum > 0.0 ? HeatColor(march.maximum) : behind;
        color = lerp(color, ACTIVE_COLOR, (1.0 - exp(-march.activeLength * ACTIVE_DENSITY * 2.0)) * 0.5);
    } else
        color = march.color + (1.0 - march.opacity) * behind;

    // 奥の枠は中身の後ろ(暗く)、手前の枠と断面の枠は上に
    if (backEdge)
        color = lerp(color, FRAME_COLOR, (1.0 - march.opacity) * 0.6);

    if (sliceFrame)
        color = lerp(color, SLICE_FRAME_COLOR, 0.8);

    if (frontEdge)
        color = FRAME_COLOR;

    return float4(color, 1);
}
