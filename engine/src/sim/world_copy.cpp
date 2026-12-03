// world_copy.cpp — 世界のスナップショットの早送り(T-0412・ADR-0198・T-1529)。使い方と約束は world_copy.h。
//
// 写しの世界は呼ぶ側が作った同じ作りの世界(仮の世界なら ProbeWorld・新しい世界なら GpuWorld)。写すのは WorldFrameInput::adoptFrom
// (写す元は読むだけ)。条件の材料は口の要約と問い合わせの答えだけ(T-1529。前はセルと熱の配列を丸ごと読み戻していた)。
// GPU にある写しのリストは 1 つだけなので、世界のフレームの枠は 0 だけを使う。
#include "sim/world_copy.h"

#include <algorithm>

#include "core/aliases.h"
#include "core/log.h"

namespace bicameral::sim {
    namespace {

        constexpr uint32_t SLOT = 0;
        // 1 フレームに足すコマンドの上限(仮の世界の 1 フレームの上限 PROBE_MAX_COMMANDS と同じ。世界の空きが少なければそれまで)
        constexpr size_t MAX_COMMANDS_PER_FRAME = 256;

    }  // namespace

    // --- 作る ---

    WorldCopy WorldCopy::Create(std::unique_ptr<World> world, uint64_t vramBytes) {
        WorldCopy copy;
        copy.m_world = std::move(world);
        copy.m_vramBytes = vramBytes;
        copy.m_costs = TickCostAccumulator(copy.m_world->UnitsPerTick());
        Log(Channel::Sim, Level::Info, "写しの世界を作った(VRAM {} MiB)", vramBytes >> 20);

        return copy;
    }

    // --- 記録する ---

    std::vector<ID3D12CommandList*> WorldCopy::RecordInitialization() {
        if (m_pending || m_initialized)
            return {};

        ID3D12CommandList* list = m_world->RecordFrame(SLOT, {.firstTick = 0, .unitCount = 0});
        if (list == nullptr)
            return {};

        m_pending = true;

        return {list};
    }

    std::vector<ID3D12CommandList*> WorldCopy::RecordStart(const World& source, uint64_t tick, WorldCopyQuery query) {
        const bool ordered = rng::is_sorted(query.commands, CommandPrecedes) &&
                             (query.commands.empty() || query.commands.front().targetTick >= tick);
        if (m_pending || !m_initialized || query.maxTicks == 0 || !ordered) {
            Log(Channel::Sim, Level::Error,
                "写しの早送りを始められない: 待ち {} 初期化 {} 上限 {} ティック、コマンドの並び {}(ティック {} "
                "以上・昇順)",
                m_pending, m_initialized, query.maxTicks, ordered, tick);
            return {};
        }

        m_query = std::move(query);
        m_result = {.startTick = tick, .endTick = tick};
        m_tick = tick;
        m_nextCommand = 0;
        m_costs.Reset();
        m_running = true;
        m_finished = false;

        // 写す(単位 0 個)。始めのティックも問う
        const bool ask = m_query.sampleIntervalTicks > 0 && !m_query.questions.empty();
        ID3D12CommandList* list = RecordFrame(0, {}, ask, &source);
        if (list == nullptr) {
            Fail("写しを取るリストを記録できない");
            return {};
        }

        m_pendingAsk = ask;
        m_pendingStart = true;
        m_pending = true;

        return {list};
    }

    std::vector<ID3D12CommandList*> WorldCopy::RecordNext(uint64_t maxTicks) {
        if (m_pending || !m_running || maxTicks == 0)
            return {};

        // 上限・1 リストの単位の上限・次に問うティックで切る
        const uint64_t end = m_result.startTick + m_query.maxTicks;
        uint64_t ticks = std::min({maxTicks, end - m_tick, uint64_t{m_world->MaxUnitsPerFrame() / UnitsPerTick()}});
        if (m_query.sampleIntervalTicks > 0) {
            const uint64_t interval = m_query.sampleIntervalTicks;
            const uint64_t nextSample = m_result.startTick + ((m_tick - m_result.startTick) / interval + 1) * interval;
            ticks = std::min(ticks, nextSample - m_tick);
        }

        const std::vector<Command> commands = TakeCommands(ticks);
        if (ticks == 0) {
            Fail("1 ティックのコマンドが世界のコマンドの空きに入りきらない");
            return {};
        }

        const bool ask = !m_query.questions.empty() && IsSampleTick(m_tick + ticks);
        ID3D12CommandList* list = RecordFrame(ticks, commands, ask, nullptr);
        if (list == nullptr) {
            Fail("早送りのリストを記録できない");
            return {};
        }

        m_nextCommand += commands.size();
        m_tick += ticks;
        m_result.ticksRun += ticks;
        m_pendingAsk = ask;
        m_pending = true;

        return {list};
    }

    ID3D12CommandList* WorldCopy::RecordFrame(uint64_t ticks, std::span<const Command> commands, bool ask,
                                              const World* adoptFrom) {
        const WorldFrameInput input{
            .firstTick = m_tick,
            .unitCount = static_cast<uint32_t>(ticks * UnitsPerTick()),
            .commands = commands,
            .adoptFrom = adoptFrom,
            .queries = ask ? std::span<const WorldQuery>(m_query.questions) : std::span<const WorldQuery>{}};
        return m_world->RecordFrame(SLOT, input);
    }

    // このリストで当てるコマンド(ティック m_tick + ticks より前のもの)。世界の空きに入りきらなければ、入らない最初のコマンドの
    // ティックの前で ticks を切る(そのティックは次のリストで。同じティックのコマンドを全部足すまで、そのティックは走らせない)
    std::vector<Command> WorldCopy::TakeCommands(uint64_t& ticks) {
        const size_t limit = std::min<size_t>(m_world->FreeCommandSlots(), MAX_COMMANDS_PER_FRAME);
        std::vector<Command> taken;
        for (size_t index = m_nextCommand; index < m_query.commands.size(); ++index) {
            const Command& command = m_query.commands[index];
            if (command.targetTick >= m_tick + ticks)
                break;

            if (taken.size() == limit) {
                ticks = command.targetTick - m_tick;
                std::erase_if(taken, [&](const Command& kept) { return kept.targetTick >= command.targetTick; });
                break;
            }

            taken.push_back(command);
        }

        return taken;
    }

    bool WorldCopy::IsSampleTick(uint64_t tick) const {
        const uint64_t interval = m_query.sampleIntervalTicks;
        return interval > 0 && tick >= m_result.startTick && (tick - m_result.startTick) % interval == 0;
    }

    // --- 終えたリストを読む ---

    void WorldCopy::Complete() {
        if (!m_pending)
            return;

        m_pending = false;
        const WorldFrameReadback readback = m_world->ReadFrame(SLOT);
        m_result.debugAssertCount += readback.debugAssertCount;
        if (!m_running) {
            m_initialized = true;  // 初期化のリスト(と、失敗して止めた後のリスト)
            return;
        }

        ++m_result.frames;
        for (const uint64_t ticks : readback.unitGpuTicks)
            m_result.gpuTimestampTicks += ticks;

        const bool asked = std::exchange(m_pendingAsk, false);
        if (asked && readback.queryAnswers.size() != m_query.questions.size()) {
            Fail("問い合わせの答えを読めない");
            return;
        }

        // 問うたのはこのリストの終わりのティック(始めのリストなら始めのティック)
        const uint64_t askedTick = asked ? m_tick : UINT64_MAX;
        const auto answersAt = [&](uint64_t tick) {
            return tick == askedTick ? std::span<const uint64_t>(readback.queryAnswers) : std::span<const uint64_t>{};
        };

        // 始めのティック S(t) は要約が無い
        if (std::exchange(m_pendingStart, false) && Judge(m_result.startTick, nullptr, answersAt(m_result.startTick)))
            return;

        // ティックごとの GPU の時間(写しのリストはいつもティックの境界からティックの境界まで。数えられないティックは 0)
        std::vector<TickCost> costs;
        (void)m_costs.Add(readback, costs);
        auto cost = costs.begin();
        for (const WorldTickSummary& summary : readback.summaries) {
            while (cost != costs.end() && cost->tick < summary.tick)
                ++cost;

            m_result.summaries.push_back(summary);
            m_result.tickGpuTimestampTicks.push_back(
                cost != costs.end() && cost->tick == summary.tick ? cost->gpuTimestampTicks : 0);
            if (Judge(summary.tick, &summary, answersAt(summary.tick)))
                return;
        }

        if (m_tick >= m_result.startTick + m_query.maxTicks)
            Finish(m_tick, false);
    }

    bool WorldCopy::Judge(uint64_t tick, const WorldTickSummary* summary, std::span<const uint64_t> answers) {
        if (!m_query.until || !m_query.until({.tick = tick, .summary = summary, .answers = answers}))
            return false;

        Finish(tick, true);

        return true;
    }

    void WorldCopy::Finish(uint64_t endTick, bool reached) {
        m_result.endTick = endTick;
        m_result.reached = reached;
        m_running = false;
        m_finished = true;
        Log(Channel::Sim, Level::Info, "写しの早送り: ティック {} → {}({}。{} ティック走らせた・{} リスト)",
            m_result.startTick, endTick, reached ? "条件に着いた" : "上限", m_result.ticksRun, m_result.frames);
    }

    void WorldCopy::Fail(std::string_view reason) {
        Log(Channel::Sim, Level::Error, "写しの早送り: {}(ティック {})", reason, m_tick);
        m_result.failed = true;
        m_result.endTick = m_tick;
        m_running = false;
        m_finished = true;
    }

}  // namespace bicameral::sim
