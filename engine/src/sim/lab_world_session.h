// lab_world_session.h — 新しい世界(sim::GpuWorld)の「箱の形・輪なし」の実験室(R-12・T-1532・ADR-0589。design-rehome §2.3・§3)。
//
// 仮の世界の実験室(sim/lab_session)は自分の箱(GpuLabBox)を 1 ティックずつ待って進め、毎ティック CPU とビット一致を比べた。
// D-709(決定性は同じ機械まで・CPU は許容誤差つきの参照)の後は、実験室も世界と同じ GpuWorld を使い、
//   - 進め方: フレームの枠(GpuWorld::FRAME_SLOT_COUNT)に数ティックずつ記録して投げ、待たない(Poll で終えた枠を読む)
//   - CPU との並べ比べ: 頼まれた時だけ(パネルのボタン・試験)。今のティックの状態を GPU から読み戻し、初めの箱から CPU の参照
//     (StepLabBox)で同じコマンドを流し直して、セルごとのエネルギーと物質の量の差が許容の内かを見る
//   - 記録と再生: コマンドの列 + ティックごとの GpuWorld の要約のハッシュ(同じ機械で同じ列。LabRecording の hashes に入れる)
// データの流れ: パネルの置く・温度 → Place 等(次のティックのコマンド。CPU は箱に触れない = D-107)→ Step(n) → Poll → ハッシュの列。
// 表の差し替え(T-1533・ADR-0595): 差し替えの印(ティック・表の版)はコマンドとは別に持ち、GPU には WorldFrameInput::tableSwaps で、
//   CPU の参照はそのティックで表を替えて流す。記録では仮の世界と同じ印のコマンド(MakeLabTableCommand)にする。
//   物質の一覧が変わる表(T-1542・ADR-0603)は、印のティックのコマンドの前に GPU(GpuWorld)と CPU の参照(RemapLabBox)が箱の全部のセルを
//   名前で付け替える。まだ投げていない置く操作の材料も新しい表の ID にする(RemapLabCommand。消えた物質の材料は落ちる)。
// 箱の根は x・y・z に違う数だけ並べてよい(T-1558)。
// 細かくする(T-1557・ADR-0614): 細かくする枠を持つ箱では Refine が細かくする印のコマンドを置く(GpuWorld が CPU に控えて当てる単位の頭で
//   木の要求にする)。CPU との並べ比べは箱のセルに加えて細かくしたブロックのセルも比べる(CPU の参照の StepLabBox は前から細かくする)。
// 計器(T-1543): 読み戻した状態(断面・CPU との比べ・ティックごとの読み)のたびに見るセルと箱全体の値を取る(sim/lab_gauge。
//   世界に何も返さない)。既定は待たない(読めたティックだけ = 間が空く)。比べる画面(sim/lab_comparison)はティックごとに読む。
// 浮動小数点は使わない。
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "gpu/queue.h"
#include "sim/gpu_world.h"
#include "sim/lab_box.h"
#include "sim/lab_gauge.h"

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
        // shape は根を x・y・z に 1〜4 個ずつ並べた箱(T-1558。細かくする枠は持ってよい = T-1557)。初めの箱は表の既定の材料(実験室と同じ)
        [[nodiscard]] static std::expected<LabWorldSession, std::string> Create(
            ID3D12Device5* device, const BakedReactionTable& table, uint64_t tableVersion = 0,
            lab::LabBoxShape shape = LAB_SINGLE_ROOT_SHAPE);

        // 新しい世界の箱にできる形か(根を 1〜4 個ずつ・細かくする枠は枠の上限まで。lab::LabShapeValid)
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
        // 箱の範囲を levels 段細かくする(T-1557・MakeLabRefineCommand。仮の世界の実験室の LabSession::Refine と同じ)。
        // 細かくする枠を持つ箱(形の refineBlocks > 0)でなければ当てる所が無く、何も変わらない
        bool Refine(LabCellRange range, uint32_t levels);

        // --- 進める(待たない)---
        // tickCount ティックを投げる予定に足す(空いている枠があればすぐ記録して投げる)
        [[nodiscard]] std::expected<void, std::string> Step(uint32_t tickCount);
        // GPU が終えた枠を読み、予定の残りを空いた枠へ投げる(毎フレーム。待たない)
        [[nodiscard]] std::expected<void, std::string> Poll();
        // 今のティックの状態の読み戻しを頼む(待たない。読めたら State()・StateTick() が新しくなる。断面の絵。T-1533)。
        // 読み戻しの枠がまだ GPU にある・空いた枠が無いなら何もしない(次のフレームでまた頼む)
        void RequestState();
        // 予定を全部投げ、投げた枠を全部読むまで待つ(試験・人がいない確認・並べ比べの前)
        [[nodiscard]] std::expected<void, std::string> Finish();

        // 反応表を替える(T-1533): 次のティック NextTick() から table で続ける(印を置く。同じティックにもう一度替えたら最後の表だけ)。
        // 物質の一覧が変わる表は、印のティックに箱のセルを名前で付け替える(T-1542)。替えられない表(GpuWorld::CheckTableChange)は
        // 理由つきで断る。tableBytes は記録に残す中身(空 = 分からない)
        [[nodiscard]] std::expected<void, std::string> ChangeTable(const BakedReactionTable& table,
                                                                   uint64_t tableVersion, std::string tableBytes = {});
        // 記録を再生するための表を足す(記録の中身から作り直した表。最新の表は変えない)
        void AddTable(const BakedReactionTable& table, uint64_t tableVersion, std::string tableBytes);
        [[nodiscard]] bool HasTable(uint64_t tableVersion) const { return m_tables.contains(tableVersion); }

        // CPU と並べて比べる(ボタン。D-709): Finish → 今のティックの状態を読み戻し → 初めの箱から CPU で流し直して比べる。
        // 読み戻した状態は State() で見られる
        [[nodiscard]] std::expected<LabWorldComparison, std::string> CompareWithCpu(
            const LabWorldTolerance& tolerance = {});

        // 初めの箱に戻し、記録を空にする(世界を作り直す。表は最新の表)
        [[nodiscard]] std::expected<void, std::string> Reset();

        // 初めの箱から記録のコマンドを流し直す(待たない)。ハッシュが記録と違った最初のティックは ReplayDivergence()。
        // 記録の箱の形がこの実験室と違う・記録の表(ティック 0 と印)をこの実験室が持たない・印の表が差し替えられないなら流さずにエラー
        [[nodiscard]] std::expected<void, std::string> Replay(const LabRecording& recording);

        // --- 見る ---
        [[nodiscard]] uint64_t NextTick() const { return m_scheduledTicks; }       // 次に置くコマンドのティック
        [[nodiscard]] uint64_t CompletedTicks() const { return m_hashes.size(); }  // GPU が終えて読んだティックの数
        [[nodiscard]] bool Busy() const { return CompletedTicks() < m_scheduledTicks; }
        [[nodiscard]] lab::LabBoxShape Shape() const { return m_shape; }
        [[nodiscard]] const BakedReactionTable& Table() const { return m_tables.at(m_latestVersion); }  // 最新の表
        [[nodiscard]] uint64_t TableVersion() const { return m_latestVersion; }
        [[nodiscard]] uint32_t TableChanges() const { return static_cast<uint32_t>(m_marks.size()); }
        [[nodiscard]] size_t PendingCommands() const { return m_pending.size(); }
        [[nodiscard]] bool Replaying() const { return m_replayEnd > CompletedTicks(); }
        [[nodiscard]] std::optional<uint64_t> ReplayDivergence() const { return m_replayDivergence; }
        [[nodiscard]] uint32_t AssertCount() const { return m_assertCount; }
        // 最後に読み戻した状態(CompareWithCpu・RequestState)と、その状態のティック S(t)
        [[nodiscard]] bool HasState() const { return m_hasState; }
        [[nodiscard]] const MultiresNest& State() const { return m_state; }
        [[nodiscard]] uint64_t StateTick() const { return m_stateTick; }
        [[nodiscard]] LabRecording Recording() const;

        // --- 計器(T-1543。仮の世界の実験室の LabSession::Gauge と同じ値の形)---
        // 状態を読み戻すたびに、刻み S(t) − 1 を終えた箱の値を 1 つ取る(同じ状態は 1 回だけ)。待たない既定では読めたティックだけ。
        // ティックごとに読む(SetGaugeEveryTick)と、1 ティックの枠ごとに読み戻しを付けて投げる。読み戻しの置き場は 1 つなので
        // GPU には 1 ティックずつ(仮の世界の実験室と同じ遅さ。待たないのは変わらない)。見るセル・初めの箱・物質の一覧が変わると値を捨てる
        void SetGaugeCell(uint32_t cellWord);
        [[nodiscard]] uint32_t GaugeCell() const { return m_gaugeCell; }
        void SetGaugeEveryTick(bool everyTick) { m_gaugeEveryTick = everyTick; }
        [[nodiscard]] bool GaugeEveryTick() const { return m_gaugeEveryTick; }
        [[nodiscard]] const std::vector<LabGaugeSample>& Gauge() const { return m_gauge; }

    private:
        struct Slot {
            uint64_t fence = 0;
            bool busy = false;
            bool readsState = false;  // 単位の後ろで世界の木を読み戻した枠
            uint64_t stateTick = 0;   // その状態のティック
        };

        // 表を替えた印(ティック tick の当てる前から表 version)
        struct TableMark {
            uint64_t tick = 0;
            uint32_t sequence = 0;
            uint64_t version = 0;
        };

        LabWorldSession(ID3D12Device5* device, BakedReactionTable table, uint64_t tableVersion, lab::LabBoxShape shape,
                        std::unique_ptr<GpuWorld> world, gpu::Queue queue);

        [[nodiscard]] static GpuWorldOptions WorldOptions(lab::LabBoxShape shape);
        // 世界を表 version の初めの箱で作り直し、記録を空にする
        [[nodiscard]] std::expected<void, std::string> ResetTo(uint64_t version);
        bool Queue(const Command& command);
        // 予定のティックのうち、まだ記録していない分を空いた枠へ(枠が無ければ止まる)
        [[nodiscard]] std::expected<void, std::string> SubmitFrames();
        // 1 つの枠を記録して投げる(readState なら単位の後ろで世界の木を読み戻す)
        [[nodiscard]] std::expected<void, std::string> SubmitFrame(uint32_t tickCount, bool readState);
        // 一番古い枠が終えていれば読む(読んだら true)
        [[nodiscard]] std::expected<bool, std::string> ReadOldest(bool wait);
        // 状態の読み戻しの枠が GPU にあるか(置き場は 1 つ)
        [[nodiscard]] bool StateReadInFlight() const;
        // 状態 S(tick) を作った表(ティック 0 の表と、tick より前の印)
        [[nodiscard]] const BakedReactionTable& TableAt(uint64_t tick) const;
        // 読み戻した状態から計器の値を 1 つ取る
        void RecordGauge();

        // --- 世界と GPU ---
        ID3D12Device5* m_device = nullptr;
        std::map<uint64_t, BakedReactionTable> m_tables;  // 今まで見た表(版ごと。再生と CPU の参照で使う)
        std::map<uint64_t, std::string> m_tableBytes;     // その中身(分かるものだけ。記録に残す)
        uint64_t m_initialVersion = 0;                    // ティック 0 の表
        uint64_t m_latestVersion = 0;                     // 最新の表(ChangeTable で最後に渡したもの)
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
        std::vector<TableMark> m_marks;    // 表を替えた印(ティックの順。まだ枠に記録していないものも)

        // --- ハッシュと再生 ---
        std::vector<uint64_t> m_hashes;  // ティックごとの GpuWorld の要約のハッシュ(S(t + 1))
        std::vector<uint64_t> m_replayHashes;
        uint64_t m_replayEnd = 0;
        std::optional<uint64_t> m_replayDivergence;

        // --- 読み戻した状態(CompareWithCpu)---
        MultiresNest m_state;
        uint64_t m_stateTick = 0;
        bool m_hasState = false;

        // --- 計器(T-1543)---
        uint32_t m_gaugeCell = LabCellPosition{.x = 3, .y = 3, .z = 3}.Index();
        bool m_gaugeEveryTick = false;
        std::vector<LabGaugeSample> m_gauge;
        std::vector<std::string> m_gaugeSpecies;  // 値を取った表の物質の一覧(変われば値を捨てる)
    };

}  // namespace bicameral::sim
