// world_copy.h — 世界のスナップショットの早送り(T-0412・ADR-0198・T-1529。D-470・D-482 ④・docs/design/14 §2「重さの検査と写しの早送り」)。
//
// 本物の世界のティックの境界の状態 S(t) を、別に作った同じ作りの世界(写し)へ GPU → GPU で写し、写しだけを早送りして
// 「何ティックで条件に着くか」(何分で火が消えるか)に答える。写しは本物の世界に返さない(D-403。写す元は読むだけ)。
// 世界の口 sim::World だけを使う(T-1529): 写すのは WorldFrameInput::adoptFrom・早送りは RecordFrame・条件の材料は
// ティックの要約(WorldTickSummary)と問い合わせ(WorldQuery。design-rehome §2.1 の読む口 4)。仮の世界も新しい世界も同じ道。
// 同じ機械・同じプロセスなので、写しに本物と同じコマンドの列を当てれば本物と同じ要約の列になる(D-709・design-rehome §4。tests/gpu_world_copy_test)。
//
// 流れ(呼ぶ側が写す元と同じキューに順に投げる。キューの順で写す元の状態が決まるので、別のキューには投げない):
//   1. Create(写す元と同じ作りの世界。呼ぶ側が作る)→ RecordInitialization を 1 回投げる(写しの世界の初期化)
//   2. RecordStart(写す元, t, 問い): 写す元の最後のリストがティック t の境界で終わった後・写す元の次のリストより前に投げる
//   3. RecordNext(最大のティック数) → 投げる → GPU が終えたら Complete() → Finished() まで繰り返す
//   どれも返したリストを順に 1 回で投げ、GPU が終えて Complete() を呼ぶまで次を記録しない(GPU にある写しのリストは 1 つだけ)。
//   早送りは本物のティックの合間(フレームの余った予算)で回す(D-468: 写しのせいで本物が遅れてはいけない。frame/frame_loop)。
//   同じ写しは何度でも RecordStart から使い直せる(VRAM は写し 1 つ分のまま)。
// 測り方: ティックごとの要約と、決まった間隔のティックの問い合わせの答えを条件(until)に渡す。エンジンは中身を持たない(D-454)ので、
// 「火が消えた」のような意味は呼ぶ側(エディタ・遊びの指標)が問いと条件で書く。
// 浮動小数点は使わない(engine/src/sim は検査の対象)。GPU の時間はタイムスタンプのティックのまま返す。
#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "sim/command.h"
#include "sim/tick_cost.h"
#include "sim/world.h"

namespace bicameral::sim {

    // 条件に渡す 1 ティックの様子
    struct WorldCopySample {
        uint64_t tick = 0;                          // S(tick)
        const WorldTickSummary* summary = nullptr;  // S(tick) の要約(写しの始めのティックは nullptr)
        // 問うティック(始めのティックと、そこから sampleIntervalTicks ごと)だけ、問い(WorldCopyQuery::questions)の順の答え。ほかは空
        std::span<const uint64_t> answers;
    };

    // 早送りの問い
    struct WorldCopyQuery {
        uint64_t maxTicks = 0;             // 早送りの上限(始めのティックから。1 以上)
        uint32_t sampleIntervalTicks = 0;  // 問い合わせる間隔(始めのティックから数える。0 = 問わない)
        // 写しに当てるコマンド((targetTick, sequence) の昇順・targetTick は始めのティック以上)。本物に当てるのと同じ列なら本物と同じ結果
        std::vector<Command> commands;
        // 問うティックに世界へ問うこと(答えは WorldCopySample::answers)
        std::vector<WorldQuery> questions;
        // 真になった最初のティックで止める(無ければ上限まで)。始めのティック S(t) からティックの順に呼ぶ。問わないティックは answers が空
        std::function<bool(const WorldCopySample&)> until;
    };

    struct WorldCopyResult {
        uint64_t startTick = 0;
        uint64_t endTick = 0;                     // 止めたティック(S(endTick) で条件が真になった、か上限)
        bool reached = false;                     // 条件が真になった
        bool failed = false;                      // 記録できなかった・コマンドが入らなかった(理由はログ)
        std::vector<WorldTickSummary> summaries;  // S(startTick + 1)〜S(endTick) の要約(ティックの順)

        // --- 重さ(重さの検査 T-0413 の材料。docs/perf.md)---
        uint64_t gpuTimestampTicks = 0;  // 早送りのリストの GPU の時間の和(タイムスタンプのティック)
        uint64_t ticksRun = 0;           // 早送りしたティックの数(条件のティックより先まで走った分を含む)
        uint32_t frames = 0;             // 投げたリストの数
        uint32_t debugAssertCount = 0;   // シェーダーの assert(写しの世界の分)
        // summaries[i] と同じ並びで、S(summaries[i].tick) を作ったティックの GPU の時間(数えられなかったティックは 0。sim/tick_cost)。
        // 活性のブロックの数は summaries[i].scheduledBlocks
        std::vector<uint64_t> tickGpuTimestampTicks;
    };

    class WorldCopy {
    public:
        // world: 写しの世界(写す元と同じ作り = 同じ型・同じ形・同じ表で呼ぶ側が作った物。初めの状態は写す元で上書きする)。
        // vramBytes: 写しの VRAM(ログ・パネル用。呼ぶ側が分かる値。0 = 分からない)
        [[nodiscard]] static WorldCopy Create(std::unique_ptr<World> world, uint64_t vramBytes);

        // 写しの世界を初期化するリスト(作った後に 1 回。いつ投げてもよい)。投げて終えたら Complete()
        [[nodiscard]] std::vector<ID3D12CommandList*> RecordInitialization();

        // source の S(tick) を写して問いを始めるリスト(写す元の約束はファイルの先頭)。問いが不正なら空(理由はログ)
        [[nodiscard]] std::vector<ID3D12CommandList*> RecordStart(const World& source, uint64_t tick,
                                                                  WorldCopyQuery query);

        // 次の早送りのリスト(maxTicks ティックまで。1 以上。問うティック・上限・1 リストの単位の上限で短く切る)。走らせる物が無ければ空
        [[nodiscard]] std::vector<ID3D12CommandList*> RecordNext(uint64_t maxTicks);

        // 返したリストを GPU が終えた後に呼ぶ(要約・答えを読む・条件の判定)
        void Complete();

        [[nodiscard]] bool Pending() const { return m_pending; }  // 返したリストの Complete() を待っている
        [[nodiscard]] bool Initialized() const { return m_initialized; }
        [[nodiscard]] bool Running() const { return m_running; }    // RecordStart の後で、まだ終わっていない
        [[nodiscard]] bool Finished() const { return m_finished; }  // 問いが終わった(Result が揃った)
        [[nodiscard]] uint64_t Tick() const { return m_tick; }      // 写しが次に始めるティック(早送りの進み)
        [[nodiscard]] const WorldCopyQuery& Query() const { return m_query; }
        [[nodiscard]] const WorldCopyResult& Result() const { return m_result; }
        [[nodiscard]] uint32_t UnitsPerTick() const { return m_world->UnitsPerTick(); }
        [[nodiscard]] uint64_t VramBytes() const { return m_vramBytes; }

        // 写しの世界(試験が読むだけ)
        [[nodiscard]] const World& Copy() const { return *m_world; }
        [[nodiscard]] World& Copy() { return *m_world; }

    private:
        WorldCopy() = default;

        // 1 フレームのリスト(ticks ティック・コマンド・問うなら問い)
        [[nodiscard]] ID3D12CommandList* RecordFrame(uint64_t ticks, std::span<const Command> commands, bool ask,
                                                     const World* adoptFrom);
        [[nodiscard]] std::vector<Command> TakeCommands(uint64_t& ticks);
        [[nodiscard]] bool IsSampleTick(uint64_t tick) const;
        bool Judge(uint64_t tick, const WorldTickSummary* summary, std::span<const uint64_t> answers);
        void Finish(uint64_t endTick, bool reached);
        void Fail(std::string_view reason);

        std::unique_ptr<World> m_world;
        uint64_t m_vramBytes = 0;
        TickCostAccumulator m_costs{1};  // 単位の GPU 時間をティックごとに(Create で写しの単位の数に)

        // --- 問いと進み ---
        WorldCopyQuery m_query;
        WorldCopyResult m_result;
        uint64_t m_tick = 0;          // 次に記録するティック(写しのカーソル。いつもティックの境界)
        size_t m_nextCommand = 0;     // まだ足していないコマンドの添字
        bool m_pendingAsk = false;    // 返したリストが問い合わせを持つ
        bool m_pendingStart = false;  // 返したリストが写しを取るリスト(始めのティックを判定する)
        bool m_pending = false;
        bool m_initialized = false;
        bool m_running = false;
        bool m_finished = false;
    };

}  // namespace bicameral::sim
