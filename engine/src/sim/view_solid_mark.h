// view_solid_mark.h — 見る体積の固い物の印の区画(T-1441・D-733)を CPU へ読み戻す。筆の「面に沿って置く」(T-0332・
// docs/design/14 §2)が使う。View のためだけ(世界の結果にも再生ファイルにも入らない。D-107・D-403)。
//
// データの流れ(世界の口の見る体積を書いた後のフック WorldFrameInput::afterExtract。どの世界でも同じ道):
//   世界が見る体積の区画へ印を書く(WorldFrameInput::writeSolidMark のフレームだけ。仮の世界は shaders/sim/probe_surface.hlsl、
//   新しい世界は shaders/sim/gpu_world.hlsl の ExtractWorldSolidMark)→ RecordCopy が区画だけをフレームの枠ごとの読み戻しへ写す
//   → そのフレームのリストが終わったら Read(枠)→ editor/surface_pick が光線を格子に通す。
// 区画はエディタの時だけ世界が持つ(WorldViewVolume::solidMark)。持たない世界では読み戻しも作らず、Enabled() はいつも偽。
// 数フレーム遅れてよい(置く位置はコマンドとして記録されるので、再生は印を使わない)。
// 浮動小数点は使わない(engine/src/sim は検査の対象)。
#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

#include "gpu/com_ptr.h"
#include "sim/world_port.h"

namespace bicameral::sim {

    // 読み戻した印(語 w のビット b = 見る体積のセルの番号 32w + b。N³ / 32 語)と、それが表す状態の刻み S(tick)
    struct ViewSolidMark {
        uint64_t tick = 0;
        std::vector<uint32_t> words;
    };

    class ViewSolidMarkReadback {
    public:
        // volume: 世界の見る体積(solidMark が偽なら何も作らない)。slotCount: 世界のフレームの枠の数(World::FrameSlotCount)
        [[nodiscard]] static std::expected<ViewSolidMarkReadback, std::string> Create(ID3D12Device* device,
                                                                                      const WorldViewVolume& volume,
                                                                                      uint32_t slotCount);

        // 読み戻すか(筆が「面に沿って」の時だけ。区画を持たない世界では効かない。止めても前に読んだ印は呼ぶ側が持つ)
        void SetEnabled(bool enabled) { m_enabled = enabled && !m_slots.empty(); }
        [[nodiscard]] bool Enabled() const { return m_enabled; }

        // 見る体積を書いた後のフックで呼ぶ(そのフレームを writeSolidMark で記録した時だけ)。view は UAV の状態で受けて UAV の状態で返す
        void RecordCopy(ID3D12GraphicsCommandList10* list, ID3D12Resource* view, uint32_t slot, uint64_t tick);

        // 枠 slot のリストが GPU で終わった後に呼ぶ。そのリストで記録していれば印(取ったら忘れる)
        [[nodiscard]] std::optional<ViewSolidMark> Read(uint32_t slot);

    private:
        struct Slot {
            ComPtr<ID3D12Resource> readback;
            uint64_t tick = 0;
            bool recorded = false;
        };

        std::vector<Slot> m_slots;
        uint32_t m_offsetWords = 0;  // 書き先の中の区画の先頭(view_volume.hlsli の ViewVolumeSolidMarkOffset)
        uint32_t m_words = 0;        // 区画の語の数
        bool m_enabled = false;
    };

}  // namespace bicameral::sim
