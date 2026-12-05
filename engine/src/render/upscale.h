// upscale.h — 描画の質の段で解像度を下げた時(T-1599・D-745・ADR-0630)の、小さい描画の的と、バックバッファへの引き伸ばし。
//
// データの流れ: render/debug_view が Target() の的(バックバッファと同じ大きさのテクスチャの左上の範囲)へ見る体積を描く
//   → Record() がその範囲をバックバッファいっぱいに線形の補間で引き伸ばす(shaders/render/upscale.hlsl)。
// 的は 1 枚を全部のフレームで使い回す(描画は direct キューの 1 本で順に走るので、前のフレームの引き伸ばしが読み終えてから次が描く)。
// 的のふだんの状態は PIXEL_SHADER_RESOURCE。大きさは窓の大きさが変わった時だけ作り直す(呼ぶ側が GPU を待ってから。frame/frame_loop)。
// 引き伸ばしは線形だけ(今の描画は原理の確認の道具。本物の拡大〔時間方向にためるもの〕は描画の研究 M7)。
#pragma once

#include <cstdint>
#include <expected>
#include <string>

#include "gpu/com_ptr.h"

namespace bicameral::render {

    struct DebugViewTarget;

    class Upscale {
    public:
        Upscale() = default;

        [[nodiscard]] static std::expected<Upscale, std::string> Create(ID3D12Device* device, DXGI_FORMAT format);

        // 的をバックバッファの大きさで作る(同じ大きさなら何もしない)
        [[nodiscard]] bool Resize(ID3D12Device* device, uint32_t width, uint32_t height);

        // 的の左上 width × height の範囲へ描くための的(width・height は Resize の大きさ以下)
        [[nodiscard]] DebugViewTarget Target(uint32_t width, uint32_t height) const;

        // 的の左上 sourceWidth × sourceHeight を output(バックバッファ。ふだんの状態は output.restingState)いっぱいに引き伸ばす
        void Record(ID3D12GraphicsCommandList* list, const DebugViewTarget& output, uint32_t sourceWidth,
                    uint32_t sourceHeight) const;

    private:
        ComPtr<ID3D12RootSignature> m_rootSignature;
        ComPtr<ID3D12PipelineState> m_pipeline;
        ComPtr<ID3D12DescriptorHeap> m_shaderHeap;  // 的の SRV 1 つ(シェーダーから見える)
        ComPtr<ID3D12DescriptorHeap> m_targetHeap;  // 的の RTV 1 つ
        ComPtr<ID3D12Resource> m_texture;
        DXGI_FORMAT m_format = DXGI_FORMAT_UNKNOWN;
        uint32_t m_width = 0;
        uint32_t m_height = 0;
    };

}  // namespace bicameral::render
