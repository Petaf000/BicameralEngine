// debug_view.h — 世界の見る体積(N³ のセル。sim/world_port.h の WorldViewVolume・並びは common/view_volume.hlsli)のデバッグ表示を描く
// (shaders/render/debug_view.hlsl。T-0004・T-0015。前の名前は probe_view = T-1572 で世界に依らない名前へ)。
//
// データの流れ: 世界(新しい世界か仮の世界)の抽出(7 組。compute キューが書く。全部のセル + ブロックの活性の印)
//   + フレームの定数(CPU がフレームごとに書く: どの抽出を読むか・大きさ・表示・カメラ。render/debug_view_constants.h)
//   → 画面いっぱいの三角形 1 枚(画素ごとに格子を光線で辿る)→ バックバッファ。
// Record() はフレームのループ(frame/frame_loop)がバックバッファごとに 1 度だけ呼び、そのリストを毎フレーム使い回す。
// 本物の描画(10-rendering.md)は M7 から。これは原理の確認(M1)の間、世界の中を見るための道具。
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string>

#include "gpu/com_ptr.h"
#include "render/debug_view_constants.h"

namespace bicameral::render {

    struct DebugViewTarget {
        ID3D12Resource* backBuffer = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE renderTargetView{};
        uint32_t width = 0;
        uint32_t height = 0;
    };

    struct DebugViewInputs {
        std::array<D3D12_GPU_VIRTUAL_ADDRESS, DEBUG_VIEW_EXTRACTION_COUNT> extractions{};  // 抽出の組(t0〜t6)
        D3D12_GPU_VIRTUAL_ADDRESS constants = 0;                                           // DebugViewConstants
    };

    class DebugView {
    public:
        [[nodiscard]] static std::expected<DebugView, std::string> Create(ID3D12Device* device,
                                                                          DXGI_FORMAT renderTargetFormat);

        // PRESENT → RENDER_TARGET → 描く → PRESENT を記録する
        void Record(ID3D12GraphicsCommandList* list, const DebugViewTarget& target,
                    const DebugViewInputs& inputs) const;

    private:
        DebugView() = default;

        ComPtr<ID3D12RootSignature> m_rootSignature;
        ComPtr<ID3D12PipelineState> m_pipeline;
    };

}  // namespace bicameral::render
