// gpu_world.h — 新しい世界の骨組み GpuWorld(名前は仮。R-6・T-1434・ADR-0557。設計 docs/design/25-reset/design-rehome.md §2.3・§3)。
//
// 世界の口 sim::World(sim/world.h)を、実験室の箱の GPU(sim/gpu_lab_box = 多重解像度の木 GpuMultires に根を並べた箱)を育てた形で
// 実装する。中身の法則は今の GpuMultires のまま(反応 + 熱の伝導)。新しいセルの法則(design-cells)は C の列が後でこの裏へ差す。
// 実験室(sim/lab_session)は R-12 でこの世界の「箱の形・輪なし」の使い手に載せ替える(世界の作りを 1 つにする)。
//
// データの流れ(1 フレーム = 1 本のリストに数刻み。毎刻み GPU を待たない。design-rehome §2.3 の「使えない」形を避ける):
//   RecordFrame: 新しいコマンドを CPU の待ち列へ (targetTick, sequence) の順に足す → このフレームの刻みの分を枠の写しへ 1 度に写す
//     → 刻みごとに [表の差し替え → コマンドを当てて刻む(GpuLabBox::RecordTickFromBuffer)→ 要約の段(SummarizeWorld)]
//     → 頼まれたフレームだけ見る体積を書く(ExtractWorldView)→ 要約・タイムスタンプ・デバッグのリングを枠の読み戻しへ写す
//   ReadFrame: 枠のリストを GPU が終えた後(呼ぶ側がフェンスで数フレーム遅れて呼ぶ)に、刻みの要約・GPU の時間・出来事を読む。
//   世界の状態を毎刻み CPU へ読み戻さない・CPU と比べない(D-709。CPU とは許容誤差で別の試験が比べる)。
//
// 進め方: 1 刻み = 1 単位(コマンドを当てる単位 = 刻む単位)。
// まだの所(骨組み): 保存点・戻す・写しの早送り(R-8a・R-8b)・GPU の出来事のリング(R-6b)・コマンドの GPU の待ち列
//   (今は CPU が刻みまで持って、その刻みのフレームで写す)・256 スレッドで当てる(今は lab_box の 1 スレッド)・輪(R-11)。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "common/gpu_world.hlsli"
#include "gpu/com_ptr.h"
#include "gpu/debug_ring.h"
#include "sim/gpu_lab_box.h"
#include "sim/world.h"

namespace bicameral::sim {

    struct GpuWorldOptions {
        D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        // 根を並べた数(今は x・y・z が同じ数 = 見る体積が立方体。細かくする枠は使わない)
        lab::LabBoxShape shape = LAB_SINGLE_ROOT_SHAPE;
        // 見る体積に量を書く物質(表の ID。仮の世界の見る物質 3 つと同じ役。口には選ぶ欄が無い = T-1434「口に足りないもの」)
        std::array<uint32_t, gpuworld::GW_VIEW_SPECIES_COUNT> viewSpecies{};
    };

    class GpuWorld final : public World {
    public:
        static constexpr uint32_t FRAME_SLOT_COUNT = 4;
        static constexpr uint32_t MAX_UNITS_PER_FRAME = 64;
        static constexpr uint32_t COMMAND_CAPACITY = 1024;  // 待ち列(まだ当てていないコマンド)の上限
        // 見る体積の書き先の数(仮の世界の抽出の組と同じ。描画と書く側が別の書き先を使う)
        static constexpr uint32_t VIEW_TARGET_COUNT = 3;
        static constexpr uint32_t CELL_SIZE_MM = 500;  // 箱のレベル 0 のセル(0.5 m)

        // 表の既定の材料を満たした箱(MakeLabBoxNest)を最初のフレームで GPU へ写す
        [[nodiscard]] static std::expected<std::unique_ptr<GpuWorld>, std::string> Create(
            ID3D12Device5* device, const BakedReactionTable& table, const GpuWorldOptions& options = {});

        ~GpuWorld() override = default;

        // --- World: 進め方 ---
        [[nodiscard]] uint32_t FrameSlotCount() const override { return FRAME_SLOT_COUNT; }
        [[nodiscard]] uint32_t MaxUnitsPerFrame() const override { return MAX_UNITS_PER_FRAME; }
        [[nodiscard]] uint32_t UnitsPerTick() const override { return 1; }
        // 1 刻み = 1 単位なので、単位 0 から記録すればその刻みのコマンドはまだ当てていない
        [[nodiscard]] uint64_t NextApplyTick(uint64_t tick, uint32_t unit) const override {
            return unit == 0 ? tick : tick + 1;
        }
        [[nodiscard]] uint32_t FreeCommandSlots() const override {
            return COMMAND_CAPACITY - static_cast<uint32_t>(m_pending.size());
        }

        [[nodiscard]] ID3D12CommandList* RecordFrame(uint32_t slot, const WorldFrameInput& input) override;
        [[nodiscard]] WorldFrameReadback ReadFrame(uint32_t slot) override;

        // --- World: 保存点(まだ。R-8a)---
        [[nodiscard]] bool CreateSavePoints(ID3D12Device5* device, uint32_t count) override;
        [[nodiscard]] uint32_t SavePointCount() const override { return 0; }
        [[nodiscard]] uint64_t SavePointTick(uint32_t /*index*/) const override { return UINT64_MAX; }
        void DiscardSavePointsAfter(uint64_t /*tick*/) override {}

        // --- World: 反応表(物質の一覧が同じ表だけ。付け替えは R-8 で)---
        [[nodiscard]] const BakedReactionTable& Table() const override { return m_table; }
        [[nodiscard]] std::expected<void, std::string> CheckTableSwap(const BakedReactionTable& table) const override;

        // --- World: 見る体積 ---
        [[nodiscard]] WorldViewVolume ViewVolume() const override;
        [[nodiscard]] ID3D12Resource* ViewTarget(uint32_t target) const override {
            return target < VIEW_TARGET_COUNT ? m_views[target].Get() : nullptr;
        }

    private:
        struct FrameSlot {
            ComPtr<ID3D12CommandAllocator> allocator;
            ComPtr<ID3D12GraphicsCommandList10> list;

            // --- このフレームのコマンド(刻み i の分は commandBegin[i] から commandBegin[i + 1] まで)---
            ComPtr<ID3D12Resource> commandUpload;  // CPU が書く写し(COMMAND_CAPACITY 個)
            ComPtr<ID3D12Resource> commands;       // 当てる段が読む(UAV)
            std::vector<Command> frameCommands;
            std::vector<uint32_t> commandBegin;

            // --- 読み戻し ---
            ComPtr<ID3D12Resource> summaries;  // 刻みの要約(MAX_UNITS_PER_FRAME × GW_SUMMARY_WORDS 語。UAV)
            ComPtr<ID3D12Resource> summaryReadback;
            ComPtr<ID3D12Resource> timestampReadback;  // (MAX_UNITS_PER_FRAME + 2) × 8 バイト
            uint64_t firstTick = 0;
            uint32_t tickCount = 0;
            std::vector<WorldEvent> cpuEvents;  // CPU が見つけた出来事(刻みを過ぎたコマンド)

            // このリストを GPU が終えるまで持つもの(差し替えた前の表・フックが置いたもの)
            std::vector<ComPtr<ID3D12Resource>> keepAlive;
        };

        GpuWorld(BakedReactionTable table, GpuLabBox box, gpu::DebugRing ring, MultiresNest initial,
                 const GpuWorldOptions& options);

        [[nodiscard]] bool CreateResources(ID3D12Device5* device);
        [[nodiscard]] bool ValidateInput(uint32_t slot, const WorldFrameInput& input) const;
        // 新しいコマンドを待ち列へ足し、このフレームの刻みの分を枠へ移す(刻みを過ぎたコマンドは捨てて出来事に)
        void TakeFrameCommands(FrameSlot& frame, const WorldFrameInput& input);
        [[nodiscard]] bool RecordCommandUpload(ID3D12GraphicsCommandList10* list, FrameSlot& frame);
        void RecordSummaryClear(ID3D12GraphicsCommandList10* list, FrameSlot& frame);
        [[nodiscard]] bool RecordUnits(ID3D12GraphicsCommandList10* list, uint32_t slot, const WorldFrameInput& input);
        void RecordSummarize(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint32_t unit);
        void RecordExtract(ID3D12GraphicsCommandList10* list, uint32_t slot, const WorldFrameInput& input);
        void RecordReadbacks(ID3D12GraphicsCommandList10* list, uint32_t slot);
        [[nodiscard]] uint32_t ViewCellsPerSide() const;

        BakedReactionTable m_table;
        GpuLabBox m_box;
        gpu::DebugRing m_ring;
        GpuWorldOptions m_options;

        // --- 最初のフレームで写す初めの箱 ---
        MultiresNest m_initial;
        bool m_uploaded = false;

        // --- 段 ---
        ComPtr<ID3D12PipelineState> m_summarizePipeline;
        ComPtr<ID3D12PipelineState> m_extractPipeline;

        // --- 枠・見る体積・待ち列 ---
        std::array<FrameSlot, FRAME_SLOT_COUNT> m_slots;
        std::array<ComPtr<ID3D12Resource>, VIEW_TARGET_COUNT> m_views;
        ComPtr<ID3D12Resource> m_summaryZeros;  // 要約の欄を 0 にする写しの元
        ComPtr<ID3D12QueryHeap> m_timestamps;   // 枠 × (MAX_UNITS_PER_FRAME + 2)
        std::vector<Command> m_pending;         // まだ枠へ移していないコマンド((targetTick, sequence) の昇順)
    };

}  // namespace bicameral::sim
