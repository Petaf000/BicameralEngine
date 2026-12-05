// world.h — 世界の口 sim::World(名前は仮。R-1・T-1405・ADR-0547。設計 docs/design/25-reset/design-rehome.md §2.1)。
//
// 窓(frame/frame_loop)・写しの早送り・遊びの指標・重さの見張りが、世界の作りを知らずに使う唯一の口。
//   - 書く口はコマンドの列だけ(WorldFrameInput::commands。D-107)
//   - 進め方: 1 刻み = UnitsPerTick() 個の単位。単位 0 はいつも「コマンドを当てる単位」(編集の状態の (E, 1)・プレイの P がこの約束に乗る。T-0509)
//   - 操作: 保存点へ写す / 戻す・写しの早送り(同じ作りの別の世界から写す)・表の差し替え・見る体積を書く
//   - 読む口: ReadFrame(刻みの要約・出来事・GPU の時間・問い合わせの答え。T-1529)・見る体積(ViewVolume / ViewTarget)
// 1 フレームに数回しか呼ばないので仮想関数の費用は無視できる。
// 今の実装は仮の世界の包み(sim/probe_world)だけ。新しい世界(GpuWorld。R-6)も同じ口に差す。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "gpu/com_ptr.h"
#include "sim/command.h"
#include "sim/world_port.h"

namespace bicameral::sim {

    // 保存点を使わない(WorldFrameInput::saveTo・restoreFrom の既定)
    inline constexpr uint32_t WORLD_NO_SAVE_POINT = UINT32_MAX;

    // 見る体積を書いた後のフック(WorldFrameInput::afterExtract)に渡すもの
    struct WorldExtractContext {
        uint64_t tick = 0;                        // 書いた刻みの境界(S(tick))
        uint32_t slot = 0;                        // フレームの枠(RecordFrame の slot)
        ID3D12Resource* view = nullptr;           // 書き終えた見る体積(UAV の状態。読むだけ)
        D3D12_GPU_VIRTUAL_ADDRESS debugRing = 0;  // シミュのデバッグのリング
        // このリストを GPU が終えるまで持つもの
        std::vector<ComPtr<ID3D12Resource>>* keepAlive = nullptr;
    };

    class World;

    struct WorldFrameInput {
        uint64_t firstTick = 0;  // 最初の単位の刻み
        uint32_t firstUnit = 0;  // 最初の単位の、刻みの中の番号(0〜UnitsPerTick()-1)
        uint32_t unitCount = 0;  // 投げる単位の数(0〜MaxUnitsPerFrame()。0 なら見る体積を書くだけ)

        bool extract = false;           // 単位の後ろで、刻みの境界の状態を見る体積へ書くか
        uint32_t extractionTarget = 0;  // 見る体積の書き先(0〜ViewVolume().targetCount-1)
        // 固い物の印の区画も書くか(extract のフレームだけ。区画を持たない世界〔ViewVolume().solidMark が偽〕は何もしない。
        // 筆が「面に沿って」の時だけ頼む = エディタでも使わない時は費用 0。T-1441・D-733)
        bool writeSolidMark = false;
        // 1 つ前のティックの境界も抽出する(T-1593・ADR-0623): E = 単位の後ろのカーソルの刻みのとき、単位の途中でカーソルが
        // (E − 1, 0) に来た所の状態 S(E − 1) を previousExtractionTarget へ(extractionTarget とは別の書き先)。
        // 呼ぶ側の約束: extract が真・ExtractsPreviousTick() が真・E ≥ 1・最初の単位の場所が (E − 1, 0) 以前。
        // 1 フレームで 2 ティック以上進んでも、描画が隣り合う 2 ティックの間を混ぜられるように(ティックごとに抽出すると費用が増えるので最後の 2 つだけ)
        bool extractPrevious = false;
        uint32_t previousExtractionTarget = 0;

        // GPU のキューへ足す新しいコマンド。(targetTick, sequence) の昇順・targetTick は NextApplyTick 以上・数は FreeCommandSlots() 以下
        std::span<const Command> commands;

        // 物の状態と統計をフレームの終わりに読み戻す(試験用)
        bool readBodies = false;

        // 見る体積を書いた後に同じリストへ記録するもの(書く体積のフレームだけ呼ぶ)。約束: 世界は読むだけ(D-403)
        std::function<void(ID3D12GraphicsCommandList10* list, const WorldExtractContext& context)> afterExtract;

        // --- 保存点(刻みの境界から始まるフレーム = firstUnit == 0 だけ・同時には使えない)---
        uint32_t saveTo = WORLD_NO_SAVE_POINT;       // 単位の前に S(firstTick) をこの保存点へ写す
        uint32_t restoreFrom = WORLD_NO_SAVE_POINT;  // 単位の前にこの保存点へ戻す(待っていたコマンドは捨てる)

        // 写しの早送り: 単位の前に、同じ作りの別の世界の S(firstTick) をこの世界へ写す(写す元は読むだけ。D-403)
        const World* adoptFrom = nullptr;

        // 反応表の差し替え(刻みの適用の単位の前)
        std::span<const WorldTableSwap> tableSwaps;

        // 問い合わせ(T-1529): 単位の後ろの状態に問い、答えを ReadFrame の queryAnswers へ(フレームがティックの境界で終わる時だけ。
        // 同時に GPU にあってよい問い合わせのフレームは 1 つ = 読み戻しの置き場は 1 つ)
        std::span<const WorldQuery> queries;
    };

    class World {
    public:
        World() = default;
        World(const World&) = delete;
        World& operator=(const World&) = delete;
        World(World&&) = delete;
        World& operator=(World&&) = delete;
        virtual ~World() = default;

        // --- 進め方 ---
        [[nodiscard]] virtual uint32_t FrameSlotCount() const = 0;    // 同時に GPU にあってよいフレームのリストの数
        [[nodiscard]] virtual uint32_t MaxUnitsPerFrame() const = 0;  // 1 フレームに投げてよい単位の数
        [[nodiscard]] virtual uint32_t UnitsPerTick() const = 0;
        // 次に記録する単位が (tick, unit) のとき、まだ記録していない最初の適用の単位の刻み
        [[nodiscard]] virtual uint64_t NextApplyTick(uint64_t tick, uint32_t unit) const = 0;
        [[nodiscard]] virtual uint32_t FreeCommandSlots() const = 0;
        // WorldFrameInput::extractPrevious を受けるか(作れない世界は偽 = 呼ぶ側は最後の 1 ティックだけを抽出する。T-1593)
        [[nodiscard]] virtual bool ExtractsPreviousTick() const { return false; }

        // slot のリストに単位を記録して返す。呼ぶ側の約束: slot の前のリストを GPU が終えている。失敗なら nullptr(理由はログ)
        [[nodiscard]] virtual ID3D12CommandList* RecordFrame(uint32_t slot, const WorldFrameInput& input) = 0;
        // slot のリストを GPU が終えた後に呼ぶ(待たない)
        [[nodiscard]] virtual WorldFrameReadback ReadFrame(uint32_t slot) = 0;

        // --- 保存点(VRAM に置く刻みの境界の状態の写し)---
        [[nodiscard]] virtual bool CreateSavePoints(ID3D12Device5* device, uint32_t count) = 0;
        [[nodiscard]] virtual uint32_t SavePointCount() const = 0;
        [[nodiscard]] virtual uint64_t SavePointTick(uint32_t index) const = 0;  // まだ写していなければ UINT64_MAX
        virtual void DiscardSavePointsAfter(uint64_t tick) = 0;
        // 保存点 1 個の VRAM の大きさ(バイト。ログ用)。0 = 分からない(T-1422)
        [[nodiscard]] virtual uint64_t SavePointBytes() const { return 0; }

        // --- 反応表 ---
        [[nodiscard]] virtual const BakedReactionTable& Table() const = 0;  // GPU が今使っている表(最後の差し替えの後)
        // 表 table へ差し替えられるか(断る時は理由)。物質の一覧が変わる表は、差し替えのティックのコマンドの前に世界のセルを
        // 名前で付け替える(仮の世界・GpuWorld とも。ADR-0065・ADR-0603)。呼ぶ側はそのティックからのコマンドを新しい表の ID で作る
        [[nodiscard]] virtual std::expected<void, std::string> CheckTableSwap(
            const BakedReactionTable& table) const = 0;

        // --- 見る体積 ---
        [[nodiscard]] virtual WorldViewVolume ViewVolume() const = 0;
        [[nodiscard]] virtual ID3D12Resource* ViewTarget(uint32_t target) const = 0;  // 描画は読むだけ
    };

}  // namespace bicameral::sim
