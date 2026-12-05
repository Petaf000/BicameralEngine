// upscale.cpp — 解像度を下げた段の描画の的と引き伸ばし(T-1599・ADR-0630)。使い方は upscale.h。
#include "render/upscale.h"

#include <array>

#include "core/hresult.h"
#include "gpu/resources.h"
#include "render/debug_view.h"

namespace bicameral::render {
    namespace {

        // ルートの並び: 0 = ルート定数 4 つ(b0。upscale.hlsl の UpscaleConstants)・1 = 的の SRV の記述子の表(t0)。
        // 線形・端で止めるサンプラー(s0)はルート署名に焼き込む
        constexpr uint32_t UPSCALE_CONSTANT_COUNT = 4;
        constexpr uint32_t ROOT_CONSTANTS = 0;
        constexpr uint32_t ROOT_SOURCE_TABLE = 1;

        ComPtr<ID3D12RootSignature> CreateUpscaleRootSignature(ID3D12Device* device) {
            const D3D12_DESCRIPTOR_RANGE1 sourceRange{.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
                                                      .NumDescriptors = 1,
                                                      .BaseShaderRegister = 0,
                                                      .RegisterSpace = 0,
                                                      .Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE,
                                                      .OffsetInDescriptorsFromTableStart = 0};
            const std::array<D3D12_ROOT_PARAMETER1, 2> parameters = {{
                {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS,
                 .Constants = {.ShaderRegister = 0, .RegisterSpace = 0, .Num32BitValues = UPSCALE_CONSTANT_COUNT},
                 .ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL},
                {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
                 .DescriptorTable = {.NumDescriptorRanges = 1, .pDescriptorRanges = &sourceRange},
                 .ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL},
            }};
            const D3D12_STATIC_SAMPLER_DESC sampler{.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR,
                                                    .AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                                    .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                                    .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                                    .MaxLOD = D3D12_FLOAT32_MAX,
                                                    .ShaderRegister = 0,
                                                    .RegisterSpace = 0,
                                                    .ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL};

            D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{.Version = D3D_ROOT_SIGNATURE_VERSION_1_1};
            desc.Desc_1_1 = {.NumParameters = static_cast<UINT>(parameters.size()),
                             .pParameters = parameters.data(),
                             .NumStaticSamplers = 1,
                             .pStaticSamplers = &sampler};

            ComPtr<ID3DBlob> blob;
            ComPtr<ID3DBlob> error;
            if (FAILED(D3D12SerializeVersionedRootSignature(&desc, &blob, &error)))
                return nullptr;

            ComPtr<ID3D12RootSignature> rootSignature;
            if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                   IID_PPV_ARGS(&rootSignature)))) {
                return nullptr;
            }

            return rootSignature;
        }

        ComPtr<ID3D12DescriptorHeap> CreateHeap(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type,
                                                bool shaderVisible) {
            const D3D12_DESCRIPTOR_HEAP_DESC desc{
                .Type = type,
                .NumDescriptors = 1,
                .Flags = shaderVisible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
            ComPtr<ID3D12DescriptorHeap> heap;
            if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap))))
                return nullptr;

            return heap;
        }

    }  // namespace

    std::expected<Upscale, std::string> Upscale::Create(ID3D12Device* device, DXGI_FORMAT format) {
        Upscale upscale;
        upscale.m_format = format;
        upscale.m_rootSignature = CreateUpscaleRootSignature(device);
        if (!upscale.m_rootSignature)
            return std::unexpected("引き伸ばしのルート署名を作れない");

        upscale.m_shaderHeap = CreateHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, true);
        upscale.m_targetHeap = CreateHeap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, false);
        if (!upscale.m_shaderHeap || !upscale.m_targetHeap)
            return std::unexpected("引き伸ばしの記述子のヒープを作れない");

        const auto vertexShader = gpu::LoadShader("render/upscale_vs.cso");
        const auto pixelShader = gpu::LoadShader("render/upscale_ps.cso");
        if (!vertexShader)
            return std::unexpected(vertexShader.error());

        if (!pixelShader)
            return std::unexpected(pixelShader.error());

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{
            .pRootSignature = upscale.m_rootSignature.Get(),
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
        desc.DepthStencilState.DepthEnable = FALSE;
        desc.RTVFormats[0] = format;
        const HRESULT result = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&upscale.m_pipeline));
        if (FAILED(result))
            return std::unexpected("引き伸ばしのパイプラインを作れない: " + DescribeHresult(result));

        return upscale;
    }

    bool Upscale::Resize(ID3D12Device* device, uint32_t width, uint32_t height) {
        if (m_texture && width == m_width && height == m_height)
            return true;

        // 消す色を的に覚えさせる(debug_view の ClearRenderTargetView と同じ色 = 速い消し方で debug layer の警告も出ない)
        D3D12_CLEAR_VALUE clear{.Format = m_format};
        std::copy(DEBUG_VIEW_CLEAR_COLOR.begin(), DEBUG_VIEW_CLEAR_COLOR.end(), clear.Color);
        const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Tex2D(m_format, width, height, 1, 1, 1, 0,
                                                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        m_texture.Reset();
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear,
                                                   IID_PPV_ARGS(&m_texture)))) {
            return false;
        }

        device->CreateRenderTargetView(m_texture.Get(), nullptr, m_targetHeap->GetCPUDescriptorHandleForHeapStart());
        device->CreateShaderResourceView(m_texture.Get(), nullptr, m_shaderHeap->GetCPUDescriptorHandleForHeapStart());
        m_width = width;
        m_height = height;

        return true;
    }

    DebugViewTarget Upscale::Target(uint32_t width, uint32_t height) const {
        return {.backBuffer = m_texture.Get(),
                .renderTargetView = m_targetHeap->GetCPUDescriptorHandleForHeapStart(),
                .width = std::min(width, m_width),
                .height = std::min(height, m_height),
                .restingState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    }

    void Upscale::Record(ID3D12GraphicsCommandList* list, const DebugViewTarget& output, uint32_t sourceWidth,
                         uint32_t sourceHeight) const {
        const D3D12_RESOURCE_BARRIER toRenderTarget = gpu::Transition(output.backBuffer, output.restingState,
                                                                      D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ResourceBarrier(1, &toRenderTarget);

        // --- 引き伸ばす(的は debug_view が描いた後に PIXEL_SHADER_RESOURCE へ戻してある)---
        list->OMSetRenderTargets(1, &output.renderTargetView, FALSE, nullptr);
        const D3D12_VIEWPORT viewport{
            .Width = static_cast<float>(output.width), .Height = static_cast<float>(output.height), .MaxDepth = 1.0f};
        const D3D12_RECT scissor{
            .left = 0, .top = 0, .right = static_cast<LONG>(output.width), .bottom = static_cast<LONG>(output.height)};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);

        ID3D12DescriptorHeap* heaps[] = {m_shaderHeap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(m_rootSignature.Get());
        const std::array<uint32_t, UPSCALE_CONSTANT_COUNT> constants = {sourceWidth, sourceHeight, m_width, m_height};
        list->SetGraphicsRoot32BitConstants(ROOT_CONSTANTS, UPSCALE_CONSTANT_COUNT, constants.data(), 0);
        list->SetGraphicsRootDescriptorTable(ROOT_SOURCE_TABLE, m_shaderHeap->GetGPUDescriptorHandleForHeapStart());
        list->SetPipelineState(m_pipeline.Get());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);

        const D3D12_RESOURCE_BARRIER toResting = gpu::Transition(output.backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                                 output.restingState);
        list->ResourceBarrier(1, &toResting);
    }

}  // namespace bicameral::render
