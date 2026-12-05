// debug_view.cpp — 見る体積のデバッグ表示を描く(T-0004・T-1572)。使い方は debug_view.h。
#include "render/debug_view.h"

#include <array>

#include "core/hresult.h"
#include "core/log.h"
#include "gpu/com_ptr.h"
#include "gpu/resources.h"

namespace bicameral::render {
    namespace {

        // t0〜t6 抽出の 7 組・t7 フレームの定数(debug_view.hlsl)
        constexpr gpu::RootSignatureLayout ROOT_LAYOUT{.srvCount = DEBUG_VIEW_EXTRACTION_COUNT + 1};

    }  // namespace

    std::expected<DebugView, std::string> DebugView::Create(ID3D12Device* device, DXGI_FORMAT renderTargetFormat) {
        DebugView view;
        view.m_rootSignature = gpu::CreateRootSignature(device, ROOT_LAYOUT);
        if (!view.m_rootSignature)
            return std::unexpected("描画のルート署名を作れない");

        const auto vertexShader = gpu::LoadShader("render/debug_view_vs.cso");
        const auto pixelShader = gpu::LoadShader("render/debug_view_ps.cso");
        if (!vertexShader)
            return std::unexpected(vertexShader.error());

        if (!pixelShader)
            return std::unexpected(pixelShader.error());

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{
            .pRootSignature = view.m_rootSignature.Get(),
            .VS = {.pShaderBytecode = vertexShader->data(), .BytecodeLength = vertexShader->size()},
            .PS = {.pShaderBytecode = pixelShader->data(), .BytecodeLength = pixelShader->size()},
            .BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT),
            .SampleMask = UINT_MAX,
            .RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT),
            .DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT),
            .PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
            .NumRenderTargets = 1,
            .SampleDesc = {.Count = 1},
        };

        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.DepthStencilState.DepthEnable = FALSE;  // 深度バッファは使わない
        desc.RTVFormats[0] = renderTargetFormat;
        const HRESULT result = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&view.m_pipeline));
        if (FAILED(result))
            return std::unexpected("描画のパイプラインを作れない: " + DescribeHresult(result));

        auto upscale = Upscale::Create(device, renderTargetFormat);
        if (!upscale)
            return std::unexpected(upscale.error());

        view.m_upscale = std::move(*upscale);

        return view;
    }

    bool DebugView::Resize(ID3D12Device* device, uint32_t width, uint32_t height) {
        return m_upscale.Resize(device, width, height);
    }

    // 解像度を下げる段(T-1599・ADR-0630): 小さい的の左上へ描き、target いっぱいに引き伸ばす。100 % は今までどおり直接描く
    void DebugView::Record(ID3D12GraphicsCommandList* list, const DebugViewTarget& target,
                           const DebugViewInputs& inputs, uint32_t resolutionPercent) const {
        if (resolutionPercent >= 100) {
            RecordVolume(list, target, inputs);
            return;
        }

        const DebugViewTarget scaled = m_upscale.Target(ScaledPixels(target.width, resolutionPercent),
                                                        ScaledPixels(target.height, resolutionPercent));
        RecordVolume(list, scaled, inputs);
        m_upscale.Record(list, target, scaled.width, scaled.height);
    }

    void DebugView::RecordVolume(ID3D12GraphicsCommandList* list, const DebugViewTarget& target,
                                 const DebugViewInputs& inputs) const {
        const D3D12_RESOURCE_BARRIER toRenderTarget = gpu::Transition(target.backBuffer, target.restingState,
                                                                      D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ResourceBarrier(1, &toRenderTarget);

        // --- 描く ---
        list->OMSetRenderTargets(1, &target.renderTargetView, FALSE, nullptr);
        list->ClearRenderTargetView(target.renderTargetView, DEBUG_VIEW_CLEAR_COLOR.data(), 0, nullptr);
        const D3D12_VIEWPORT viewport{
            .Width = static_cast<float>(target.width), .Height = static_cast<float>(target.height), .MaxDepth = 1.0f};
        const D3D12_RECT scissor{
            .left = 0, .top = 0, .right = static_cast<LONG>(target.width), .bottom = static_cast<LONG>(target.height)};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->SetGraphicsRootSignature(m_rootSignature.Get());
        for (uint32_t index = 0; index < DEBUG_VIEW_EXTRACTION_COUNT; ++index)
            list->SetGraphicsRootShaderResourceView(ROOT_LAYOUT.SrvIndex(index), inputs.extractions[index]);

        list->SetGraphicsRootShaderResourceView(ROOT_LAYOUT.SrvIndex(DEBUG_VIEW_EXTRACTION_COUNT), inputs.constants);
        list->SetPipelineState(m_pipeline.Get());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);

        const D3D12_RESOURCE_BARRIER toResting = gpu::Transition(target.backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                                 target.restingState);
        list->ResourceBarrier(1, &toResting);
    }

}  // namespace bicameral::render
