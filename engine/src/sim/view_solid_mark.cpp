// view_solid_mark.cpp — 見る体積の固い物の印の区画を読み戻す(T-1441。説明は view_solid_mark.h)。
#include "sim/view_solid_mark.h"

#include <span>

#include "common/view_volume.hlsli"
#include "core/log.h"
#include "gpu/resources.h"

namespace bicameral::sim {

    std::expected<ViewSolidMarkReadback, std::string> ViewSolidMarkReadback::Create(ID3D12Device* device,
                                                                                    const WorldViewVolume& volume,
                                                                                    uint32_t slotCount) {
        ViewSolidMarkReadback result;
        if (!volume.solidMark)
            return result;

        result.m_offsetWords = ViewVolumeSolidMarkOffset(volume.cellsPerSide);
        result.m_words = ViewVolumeSolidMarkWords(volume.cellsPerSide);
        result.m_slots.resize(slotCount);
        for (Slot& slot : result.m_slots) {
            slot.readback = gpu::CreateBuffer(device, uint64_t{result.m_words} * 4, gpu::BufferKind::Readback);
            if (!slot.readback)
                return std::unexpected("固い物の印の読み戻しを作れない");
        }

        return result;
    }

    void ViewSolidMarkReadback::RecordCopy(ID3D12GraphicsCommandList10* list, ID3D12Resource* view, uint32_t slot,
                                           uint64_t tick) {
        if (!m_enabled || slot >= m_slots.size() || view == nullptr)
            return;

        // --- 区画だけを読み戻しへ(書き先は UAV に戻す。描画や後ろの段が UAV の状態を前提にする)---
        Slot& frame = m_slots[slot];
        const D3D12_RESOURCE_BARRIER toCopy = gpu::Transition(view, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                              D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &toCopy);
        list->CopyBufferRegion(frame.readback.Get(), 0, view, uint64_t{m_offsetWords} * 4, uint64_t{m_words} * 4);
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(view, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);
        frame.tick = tick;
        frame.recorded = true;
    }

    std::optional<ViewSolidMark> ViewSolidMarkReadback::Read(uint32_t slot) {
        if (slot >= m_slots.size() || !m_slots[slot].recorded)
            return std::nullopt;

        Slot& frame = m_slots[slot];
        frame.recorded = false;
        ViewSolidMark mark{.tick = frame.tick, .words = std::vector<uint32_t>(m_words)};
        if (!gpu::ReadBuffer(frame.readback.Get(), std::as_writable_bytes(std::span(mark.words)))) {
            Log(Channel::Gpu, Level::Warning, "固い物の印を読み戻せない(枠 {})", slot);
            return std::nullopt;
        }

        return mark;
    }

}  // namespace bicameral::sim
