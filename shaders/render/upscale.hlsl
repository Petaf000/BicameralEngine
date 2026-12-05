// upscale.hlsl — 描画の質の段で解像度を下げた時(T-1599・D-745・ADR-0630)、小さく描いた絵をバックバッファいっぱいに引き伸ばす(線形の補間)。
// データの流れ: render/debug_view が描画の的(バックバッファと同じ大きさのテクスチャ)の左上の sourcePixels の範囲へ見る体積を描く
//   → ここで画面いっぱいの三角形 1 枚が、その範囲をバックバッファの全部の画素へ線形に補間して写す(render/upscale.cpp が記録する)。
// 定数はルート定数 4 つ(render/upscale.cpp の UPSCALE_CONSTANT_COUNT と同じ並び)。
// 浮動小数点はここ(描画)だけ。決定性は求めない(描画は世界に入らない)。

Texture2D<float4> source : register(t0);
SamplerState linearClamp : register(s0);

cbuffer UpscaleConstants : register(b0) {
    uint2 sourcePixels;   // 描いた範囲(画素)
    uint2 texturePixels;  // 描画の的のテクスチャの大きさ(画素)
};

struct VertexOutput {
    float4 position : SV_Position;
    float2 screen : TEXCOORD0;  // 画面の 0〜1(左上が 0)
};

// 頂点バッファなしで画面を覆う三角形(頂点 3 つ。debug_view.hlsl の VSMain と同じ形)
VertexOutput UpscaleVS(uint vertexId : SV_VertexID) {
    const float2 corner = float2((vertexId << 1) & 2, vertexId & 2);
    VertexOutput output;
    output.position = float4(corner * float2(2, -2) + float2(-1, 1), 0, 1);
    output.screen = corner;

    return output;
}

float4 UpscalePS(VertexOutput input) : SV_Target {
    const float2 texel = 1.0 / float2(texturePixels);
    const float2 drawn = float2(sourcePixels);

    // 描いた範囲の外(前に描いた大きい段の絵が残っている所)を混ぜないよう、端の画素の中心で止める
    const float2 sourceUv = clamp(input.screen * drawn * texel, 0.5 * texel, (drawn - 0.5) * texel);

    return float4(source.SampleLevel(linearClamp, sourceUv, 0).rgb, 1);
}
