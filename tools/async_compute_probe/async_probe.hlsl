// async_probe.hlsl — T-1594【研究】非同期 compute の捨てる試作のシェーダー(tools/async_compute_probe。shaders/ の共通部分に足さない)。
// シミュ風の仕事は整数だけ(結果のハッシュで、同じキュー / 別のキューで結果が同じかを見る。D-709)。
// 描画風の仕事は画面いっぱいの三角形の PS(float。描画なので float でよい)。
// ルート: b0 = ルート定数 4 語・u0 / u1 = 作業のバッファ・u2 = ハッシュ(2 語)。大きさはルート定数で渡す(GetDimensions を使わない。T-0024)。

struct Constants {
    uint iterations;  // 回す数(帯域の組ではパスの番号)
    uint count;       // 要素の数
    uint seed;
    uint unused;
};

ConstantBuffer<Constants> g_constants : register(b0);
RWStructuredBuffer<uint> g_a : register(u0);
RWStructuredBuffer<uint> g_b : register(u1);
RWStructuredBuffer<uint> g_hash : register(u2);

// --- 整数の混ぜ(lowbias32) ---
uint Mix(uint x) {
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

// --- 初期値(毎フレーム同じ所から始める)・ハッシュを 0 に ---
[numthreads(256, 1, 1)] void InitCs(uint id : SV_DispatchThreadID) {
    if (id == 0) {
        g_hash[0] = 0;
        g_hash[1] = 0;
    }
    if (id >= g_constants.count)
        return;

    g_a[id] = Mix(id ^ g_constants.seed);
}

    // --- ALU が重い整数の仕事(幅いっぱい・狭い連鎖の両方に使う。前の値を読んで書く) ---
    [numthreads(64, 1, 1)] void AluCs(uint id : SV_DispatchThreadID) {
    if (id >= g_constants.count)
        return;

    uint x = g_a[id];
    [loop] for (uint i = 0; i < g_constants.iterations; ++i) x = Mix(x + i);

    g_a[id] = x;
}

// --- 局所の配列を動的な添字で読み書きする仕事(T-0098 で別のキューの割り込みと重なって結果が変わった形に似せる) ---
[numthreads(64, 1, 1)] void LocalCs(uint id : SV_DispatchThreadID) {
    if (id >= g_constants.count)
        return;

    uint slots[64];
    uint x = g_a[id];
    [loop] for (uint k = 0; k < 64; ++k) {
        x = Mix(x + k);
        slots[k] = x;
    }

    [loop] for (uint i = 0; i < g_constants.iterations; ++i) {
        x = Mix(x ^ slots[x & 63]);
        slots[(x >> 8) & 63] = x + i;
    }

    g_a[id] = x;
}

    // --- 帯域が重い仕事(読んで書くだけ。u0 → u1 を交互に入れ替えて呼ぶ) ---
    [numthreads(256, 1, 1)] void StreamCs(uint id : SV_DispatchThreadID) {
    if (id >= g_constants.count)
        return;

    g_b[id] = g_a[id] * 1664525U + 1013904223U + g_constants.iterations;
}

// --- 結果のハッシュ(XOR と和 = 足す順に依らない) ---
[numthreads(256, 1, 1)] void HashCs(uint id : SV_DispatchThreadID) {
    if (id >= g_constants.count)
        return;

    const uint value = g_a[id];
    InterlockedXor(g_hash[0], Mix(value + id));
    InterlockedAdd(g_hash[1], Mix(value ^ (id * 2654435761U)));
}

// --- 描画: 画面いっぱいの三角形 ---
struct VsOut {
    float4 position : SV_Position;
};

VsOut FullVs(uint vertexId : SV_VertexID) {
    const float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
    VsOut output;
    output.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return output;
}

float4 RenderPs(VsOut input) : SV_Target {
    float a = input.position.x * 0.001 + g_constants.seed * 0.0001;
    float b = input.position.y * 0.001;
    [loop] for (uint k = 0; k < g_constants.iterations; ++k) {
        a = sin(a * 1.7 + b);
        b = cos(b * 1.3 - a);
    }
    return float4(a, b, a * b, 1) * 0.01;
}
