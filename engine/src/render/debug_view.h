// debug_view.h — 世界の見る体積(N³ のセル。sim/world_port.h の WorldViewVolume・並びは common/view_volume.hlsli)のデバッグ表示を描く
// (shaders/render/debug_view.hlsl。T-0004・T-0015。前の名前は probe_view = T-1572 で世界に依らない名前へ)。
//
// データの流れ: 世界(新しい世界か仮の世界)の抽出(7 組。compute キューが書く。全部のセル + ブロックの活性の印)
//   + フレームの定数(CPU がフレームごとに書く: どの抽出を読むか・大きさ・表示・カメラ。render/debug_view_constants.h)
//   → 画面いっぱいの三角形 1 枚(画素ごとに格子を光線で辿る)→ バックバッファ。
// 描画の質の段が解像度を下げる時(T-1599・ADR-0630)は、小さい描画の的(render/upscale)へ描いてからバックバッファへ引き伸ばす。
// Record() はフレームのループ(frame/frame_loop)がバックバッファと解像度の段ごとに 1 度だけ呼び、そのリストを毎フレーム使い回す。
// 本物の描画(10-rendering.md)は M7 から。これは原理の確認(M1)の間、世界の中を見るための道具。
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string>

#include "gpu/com_ptr.h"
#include "render/debug_view_constants.h"
#include "render/upscale.h"

namespace bicameral::render {

    // 背景の色(描く前に消す色。render/upscale の的も同じ色を覚える)
    inline constexpr std::array<float, 4> DEBUG_VIEW_CLEAR_COLOR = {0.02f, 0.02f, 0.03f, 1.0f};

    struct DebugViewTarget {
        ID3D12Resource* backBuffer = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE renderTargetView{};
        uint32_t width = 0;
        uint32_t height = 0;
        D3D12_RESOURCE_STATES
            restingState = D3D12_RESOURCE_STATE_PRESENT;  // 描く前と後の状態(バックバッファは PRESENT)
    };

    struct DebugViewInputs {
        std::array<D3D12_GPU_VIRTUAL_ADDRESS, DEBUG_VIEW_EXTRACTION_COUNT> extractions{};  // 抽出の組(t0〜t6)
        D3D12_GPU_VIRTUAL_ADDRESS constants = 0;                                           // DebugViewConstants
    };

    class DebugView {
    public:
        [[nodiscard]] static std::expected<DebugView, std::string> Create(ID3D12Device* device,
                                                                          DXGI_FORMAT renderTargetFormat);

        // 解像度を下げる段の描画の的を、バックバッファの大きさで作る(作る時と窓の大きさが変わった時。GPU が的を使い終えてから)
        [[nodiscard]] bool Resize(ID3D12Device* device, uint32_t width, uint32_t height);

        // PRESENT → RENDER_TARGET → 描く → PRESENT を記録する。resolutionPercent < 100 なら、ScaledPixels の大きさで
        // 小さい的へ描いてから target へ引き伸ばす(フレームの定数の width・height も同じ大きさにすること。frame/frame_loop)
        void Record(ID3D12GraphicsCommandList* list, const DebugViewTarget& target, const DebugViewInputs& inputs,
                    uint32_t resolutionPercent = 100) const;

    private:
        DebugView() = default;

        // 見る体積を target へ描く(状態は target.restingState → RENDER_TARGET → target.restingState)
        void RecordVolume(ID3D12GraphicsCommandList* list, const DebugViewTarget& target,
                          const DebugViewInputs& inputs) const;

        ComPtr<ID3D12RootSignature> m_rootSignature;
        ComPtr<ID3D12PipelineState> m_pipeline;
        Upscale m_upscale;  // 解像度を下げる段の的と引き伸ばし(T-1599)
    };

}  // namespace bicameral::render
