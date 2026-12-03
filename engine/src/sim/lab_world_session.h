// lab_world_session.h — 新しい世界(sim::GpuWorld)の「箱の形・輪なし」の実験室(R-12・T-1532・ADR-0589。design-rehome §2.3・§3)。
//
// 仮の世界の実験室(sim/lab_session)は自分の箱(GpuLabBox)を 1 ティックずつ待って進め、毎ティック CPU とビット一致を比べた。
// D-709(決定性は同じ機械まで・CPU は許容誤差つきの参照)の後は、実験室も世界と同じ GpuWorld を使い、
//   - 進め方: フレームの枠(GpuWorld::FRAME_SLOT_COUNT)に数ティックずつ記録して投げ、待たない(Poll で終えた枠を読む)
//   - CPU との並べ比べ: 頼まれた時だけ(パネルのボタン・試験)。今のティックの状態を GPU から読み戻し、初めの箱から CPU の参照
//     (StepLabBox)で同じコマンドを流し直して、セルごとのエネルギーと物質の量の差が許容の内かを見る
//   - 記録と再生: コマンドの列 + ティックごとの GpuWorld の要約のハッシュ(同じ機械で同じ列。LabRecording の hashes に入れる)
// データの流れ: パネルの置く・温度 → Place 等(次のティックのコマンド。CPU は箱に触れない = D-107)→ Step(n) → Poll → ハッシュの列。
// まだの所(T-1533): 表の差し替えと物質の付け替え・細かくする・根が立方体に並ばない箱・計器(lab_gauge)・
//   記録のファイル(BLAB に「ハッシュの種類」と機械の指紋を足す)。浮動小数点は使わない(engine/src/sim は検査の対象)。
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "gpu/queue.h"
#include "sim/gpu_world.h"
#include "sim/lab_box.h"

namespace bicameral::sim {

    // CPU の参照との許容(D-709。一旦の決定 = gpu_world_reference_test と同じ値): 差 ≤ 絶対の値か、値の 1/relativeDivisor の大きい方
    struct LabWorldTolerance {
        int64_t energyMilliJoules = 1000;
        uint64_t amountMicromoles = 1000;
        uint64_t relativeDivisor = 1000;
    };

    // CPU との並べ比べの結果
    struct LabWorldComparison {
        uint64_t tick = 0;     // 比べた状態 S(tick)
        uint32_t cells = 0;    // 比べたセルの数
        uint32_t outside = 0;  // 許容の外のセルの数
        int64_t maxEnergyDifference = 0;
        uint64_t maxAmountDifference = 0;
        std::string first;  // 最初に外れたセルの説明(無ければ空)

        [[nodiscard]] bool Inside() const { return outside == 0; }
    };

    class LabWorldSession {
    public:
        // shape は立方体に並べた根(rootsX = rootsY = rootsZ・細かくする枠なし)だけ。初めの箱は表の既定の材料(実験室と同じ)
        [[nodiscard]] static std::expected<LabWorldSession, std::string> Create(
            ID3D12Device5* device, const BakedReactionTable& table, uint64_t tableVersion = 0,
            lab::LabBoxShape shape = LAB_SINGLE_ROOT_SHAPE);

        // 立方体に並べた根か(新しい世界の箱にできる形か)
        [[nodiscard]] static bool SupportsShape(lab::LabBoxShape shape);

        LabWorldSession(LabWorldSession&&) noexcept = default;
        LabWorldSession& operator=(LabWorldSession&&) noexcept = default;
        LabWorldSession(const LabWorldSession&) = delete;
        LabWorldSession& operator=(const LabWorldSession&) = delete;
        ~LabWorldSession();

        // --- 置く(次に投げるティック NextTick() のコマンドにする。1 ティックに LAB_MAX_COMMANDS_PER_TICK まで)---
        bool Place(LabCellPosition cell, std::span<const SpeciesAmount> contents, uint32_t temperatureMilliKelvin);
        bool SetTemperature(LabCellPosition cell, uint32_t temperatureMilliKelvin);
        bool PlaceRegion(LabCellRange range, std::span<const SpeciesAmount> contents, uint32_t temperatureMilliKelvin);
        bool SetTemperatureRegion(LabCellRange range, uint32_t temperatureMilliKelvin);

        // --- 進める(待たない)---
        // tickCount ティックを投げる予定に足す(空いている枠があればすぐ記録して投げる)
        [[nodiscard]] std::expected<void, std::string> Step(uint32_t tickCount);
        // GPU が終えた枠を読み、予定の残りを空いた枠へ投げる(毎フレーム。待たない)
        [[nodiscard]] std::expected<void, std::string> Poll();
        // 予定を全部投げて終えるまで待つ(試験・人がいない確認・並べ比べの前)
        [[nodiscard]] std::expected<void, std::string> Finish();

        // CPU と並べて比べる(ボタン。D-709): Finish → 今のティックの状態を読み戻し → 初めの箱から CPU で流し直して比べる。
        // 読み戻した状態は State() で見られる
        [[nodiscard]] std::expected<LabWorldComparison, std::string> CompareWithCpu(
            const LabWorldTolerance& tolerance = {});

        // 初めの箱に戻し、記録を空にする(世界を作り直す)
        [[nodiscard]] std::expected<void, std::string> Reset();

        // 初めの箱から記録のコマンドを流し直す(待たない)。ハッシュが記録と違った最初のティックは ReplayDivergence()。
        // 記録の箱の形がこの実験室と違えば流さずにエラー
        [[nodiscard]] std::expected<void, std::string> Replay(const LabRecording& recording);

        // --- 見る ---
        [[nodiscard]] uint64_t NextTick() const { return m_scheduledTicks; }       // 次に置くコマンドのティック
        [[nodiscard]] uint64_t CompletedTicks() const { return m_hashes.size(); }  // GPU が終えて読んだティックの数
        [[nodiscard]] bool Busy() const { return CompletedTicks() < m_scheduledTicks; }
        [[nodiscard]] lab::LabBoxShape Shape() const { return m_shape; }
        [[nodiscard]] const BakedReactionTable& Table() const { return m_table; }
        [[nodiscard]] size_t PendingCommands() const { return m_pending.size(); }
        [[nodiscard]] bool Replaying() const { return m_replayEnd > CompletedTicks(); }
        [[nodiscard]] std::optional<uint64_t> ReplayDivergence() const { return m_replayDivergence; }
        [[nodiscard]] uint32_t AssertCount() const { return m_assertCount; }
        [[nodiscard]] const MultiresNest& State() const { return m_state; }  // 最後に読み戻した状態(CompareWithCpu)
        [[nodiscard]] uint64_t StateTick() const { return m_stateTick; }
        [[nodiscard]] LabRecording Recording() const;

    private:
        struct Slot {
            uint64_t fence = 0;
            bool busy = false;
        };

        LabWorldSession(ID3D12Device5* device, BakedReactionTable table, uint64_t tableVersion, lab::LabBoxShape shape,
                        std::unique_ptr<GpuWorld> world, gpu::Queue queue);

        [[nodiscard]] static GpuWorldOptions WorldOptions(lab::LabBoxShape shape);
        bool Queue(const Command& command);
        // 予定のティックのうち、まだ記録していない分を空いた枠へ(枠が無ければ止まる)
        [[nodiscard]] std::expected<void, std::string> SubmitFrames();
        // 1 つの枠を記録して投げる(readState なら単位の後ろで世界の木を読み戻す)
        [[nodiscard]] std::expected<void, std::string> SubmitFrame(uint32_t tickCount, bool readState);
        // 一番古い枠が終えていれば読む(読んだら true)
        [[nodiscard]] std::expected<bool, std::string> ReadOldest(bool wait);

        // --- 世界と GPU ---
        ID3D12Device5* m_device = nullptr;
        BakedReactionTable m_table;
        uint64_t m_tableVersion = 0;
        lab::LabBoxShape m_shape = LAB_SINGLE_ROOT_SHAPE;
        std::unique_ptr<GpuWorld> m_world;
        std::optional<gpu::Queue> m_queue;
        std::array<Slot, GpuWorld::FRAME_SLOT_COUNT> m_slots{};
        uint32_t m_nextSlot = 0;    // 次に記録する枠
        uint32_t m_oldestSlot = 0;  // 次に読む枠

        // --- ティック ---
        uint64_t m_recordedTicks = 0;   // 枠に記録したティック
        uint64_t m_scheduledTicks = 0;  // 投げる予定のティック(Step で足す)
        uint32_t m_sequence = 0;
        uint32_t m_assertCount = 0;

        // --- コマンド ---
        std::vector<Command> m_pending;    // 置いたが、まだ枠に記録していない
        std::vector<Command> m_scheduled;  // 再生中の記録のうち、まだ枠に記録していない
        std::vector<Command> m_history;    // 枠に記録した(記録に入る)

        // --- ハッシュと再生 ---
        std::vector<uint64_t> m_hashes;  // ティックごとの GpuWorld の要約のハッシュ(S(t + 1))
        std::vector<uint64_t> m_replayHashes;
        uint64_t m_replayEnd = 0;
        std::optional<uint64_t> m_replayDivergence;

        // --- 読み戻した状態(CompareWithCpu)---
        MultiresNest m_state;
        uint64_t m_stateTick = 0;
    };

}  // namespace bicameral::sim
