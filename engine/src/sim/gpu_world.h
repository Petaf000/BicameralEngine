// gpu_world.h — 新しい世界の骨組み GpuWorld(名前は仮。R-6・T-1434・T-1436・ADR-0557・ADR-0561。設計 docs/design/25-reset/design-rehome.md §2.3・§3)。
//
// 世界の口 sim::World(sim/world.h)を、実験室の箱の GPU(sim/gpu_lab_box = 多重解像度の木 GpuMultires に根を並べた箱)を育てた形で
// 実装する。中身の法則は今の GpuMultires のまま(反応 + 熱の伝導)。新しいセルの法則(design-cells)は C の列が後でこの裏へ差す。
// 実験室(sim/lab_session)は R-12 でこの世界の「箱の形・輪なし」の使い手に載せ替える(世界の作りを 1 つにする)。
//
// データの流れ(1 フレーム = 1 本のリストに数刻み。毎刻み GPU を待たない。design-rehome §2.3 の「使えない」形を避ける):
//   RecordFrame: 新しいコマンドを枠の写しへ写し、GPU のコマンドのリング(common/gpu_world.hlsli。仮の世界のキューと同じ形)の末尾へ足す
//     (EnqueueWorldCommands。コマンドは自分の刻みまでリングで待つ。CPU は中身を持たず、空きを数えるための刻みごとの数だけ持つ)
//     → 刻みごとに [単位 0: 表の差し替え → リングの先頭からこの刻みのコマンドを 256 スレッドで当てる(ApplyWorldCommands)
//        → 単位 1: 刻む(GpuLabBox::RecordTickFromBuffer をコマンドなしで = 反応 + 熱の伝導)
//        → 要約の段(SummarizeWorld = 帳簿の量・SummarizeWorldRegion = 状態の区画ごと。T-1435)]。フレームは単位の途中で区切れる
//     → 頼まれたフレームだけ見る体積を書く(ExtractWorldView)→ 要約・タイムスタンプ・デバッグのリングを枠の読み戻しへ写す
//   ReadFrame: 枠のリストを GPU が終えた後(呼ぶ側がフェンスで数フレーム遅れて呼ぶ)に、刻みの要約・GPU の時間・出来事を読む。
//     状態のハッシュは、CPU の状態の区画の一覧(VisitNestState)のうちハッシュに入る区画ごとの GPU の要約を、一覧の順に混ぜたもの
//     (T-1435。区画の一覧は作る時に CPU の初めの木から作り、GPU の置き場 GpuMultires::StateRegionSpans と大きさを突き合わせる)。
//     出来事(置いた・つついた。場所は世界の mm)は当てる段が GPU のリストに書く(T-1435)。
//   世界の状態を毎刻み CPU へ読み戻さない・CPU と比べない(D-709。CPU とは許容誤差で別の試験が比べる)。
//
// 進め方: 1 刻み = 2 単位(T-1513)。単位 0 = 表の差し替え + コマンドを当てる・単位 1 = 刻む + 要約。口の約束
//   「単位 0 はいつもコマンドを当てる単位」(world.h)を仮の世界と同じに守る = 編集の状態は (E, 1) で止まり、置いた物は当たって
//   見えるが刻み E はまだ進まない(T-0509)。保存点・戻すは刻みの境界(単位 0 の前)だけ。
// 初めの世界(GpuWorldOptions::start): 表の既定の材料で満たした箱(実験室と同じ)か、パッケージの世界の組み立て(world_cells)。
// 保存点(R-8a・T-1512・ADR-0583。gpu_world_save_point.cpp): 状態を 1 KiB のチャンクに切り、前の保存点と同じチャンクは共有して変わったチャンクだけ
//   プールへ写す(VRAM は変わった量だけ使う)。戻すと待っていたコマンドを捨て、保存点の境界の表へ戻す。
// スナップショットの早送り(R-8b・T-1528。gpu_world_adopt.cpp): WorldFrameInput::adoptFrom = 同じ作りの別の GpuWorld の S(firstTick) を
//   GPU → GPU で写す(セーブポイントと同じ状態の置き場 + 写す元の表)。写す元は読むだけ。
// 新しいセルのページの器(T-1539・T-1541・ADR-0593・ADR-0598): GpuWorldOptions::cellPages でページの見出し + 密な並びと疎なフィールドの
//   置き場の束を持つ(最初のフレームで空の像を写す)。中身を書く段はまだ無い(C の列)。状態の置き場(StateSpans)に入るので、
//   セーブポイントと早送りは木の置き場と同じ形(1 KiB のチャンク・前と同じチャンクは共有)でこれも写す。
//   器を持つ世界は、刻む単位の初めに器の段(要求を当てる)と C-6 の制御(器が尽きたら粗くする D-725。既定は眠らせて計器だけ)を回す
//   (T-1565・ADR-0607。gpu_world_cell_pages.cpp)。要求を書く法則の段と、輪のセルを粗くする段はまだ無い。
// 表の差し替え(T-1533・T-1542・ADR-0603): 物質の一覧が変わる表なら、差し替えのティックのコマンドの前に世界の全部のセルを名前で付け替える
//   (GpuLabBox::RecordSpeciesRemap = CPU の RemapLabBox と同じ RxRemapCell)。表から決まるもの(GPU の表・要約の帳簿の印(液体・押す物質)・見る物質)は
//   RecordTableChange が一緒に替える(差し替え・セーブポイントへ戻す・早送りの 3 か所が同じ道)。帳簿の列の数は作った時の表のまま。
// 細かくする印(T-1557・ADR-0614): 箱の形が細かくする枠を持てば(LabBoxShape::refineBlocks)、実験室の細かくする印
//   (LAB_COMMAND_TYPE_REFINE)をリングへ入れず CPU に控え、その刻みの当てる単位の頭(表の差し替えの後・コマンドの前)で木の要求の組
//   (LabRefineRounds。CPU の ApplyLabRefines と同じ組・同じ順)にして GpuMultires の要求の段に流す。要求の写しの元は枠ごと
//   (数フレームが GPU に載っていても上書きしない)。刻みの段は LabStepOptions(細かいレベルの熱を陰解法で)。見る体積は、細かくした
//   (覆われた)レベル 0 のセルを葉の体積の重みの平均で書く(gpu_world.hlsl の GwLoadViewValues)。
// 真実の置き場を 48 B のページへ移す途中(ADR-0643・D-767。段 1〜7 の間は既定が木 = GpuWorldOptions::truth): Pages の道は、
//   初めの世界の木から作ったページの像(sim/gpu_world_pages.h = レベルごとのページの表・ページのプール・一様の値・器の見出し)を
//   最初のフレームで GPU へ写し、状態の置き場(StateSpans)に入れる(セーブポイント・早送りが写す。T-1652 = 段 2)。
//   段 2 では刻む段はまだページを読まない・書かない(真実は木のまま・状態のハッシュの区画も木のまま)。段 3 から入口・出口・法則を足す。
// まだの所(骨組み): 輪(R-11)・組み立ての層(settled_umol。箱の木は層を持たない)。
// 浮動小数点は使わない(engine/src/sim は検査の対象。04 §4)。
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/gpu_world.hlsli"
#include "gpu/com_ptr.h"
#include "gpu/debug_ring.h"
#include "sim/cell_coarsen.h"
#include "sim/cell_page_store.h"
#include "sim/gpu_lab_box.h"
#include "sim/gpu_physics.h"
#include "sim/gpu_world_pages.h"
#include "sim/world.h"

namespace bicameral::sim {

    // 初めの世界の中身(T-1436)
    enum class GpuWorldStart : uint8_t {
        LabFill,  // 表の既定の材料(editor_defaults の lab_fill)で満たした箱(MakeLabBoxNest。実験室と同じ)
        Layout,   // パッケージの世界の組み立て(world_cells。仮の世界の初めの世界と同じ格子のセル)
    };

    struct GpuWorldOptions {
        D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        // 根を並べた数(x・y・z 別でよい。T-1558)。細かくする枠(refineBlocks)を持てば細かくする印を当てる(T-1557)
        lab::LabBoxShape shape = LAB_SINGLE_ROOT_SHAPE;
        // 見る体積に量を書く物質(表の ID。仮の世界の見る物質 3 つと同じ役。口には選ぶ欄が無い = T-1434「口に足りないもの」)
        std::array<uint32_t, VIEW_VOLUME_SPECIES_COUNT> viewSpecies{};
        // 初めの世界(T-1436)
        GpuWorldStart start = GpuWorldStart::LabFill;

        // --- 箱を世界のどこに置くか・見る体積(T-1500)---
        // 箱の最小の角(世界のセル = 0.5 m。組み立ては箱の場所のセルから読む。世界の長さのコマンドもこの場所で箱のセルへ直す)
        std::array<uint32_t, 3> boxOriginCells{};
        // 見る体積の 1 辺のセルの数。0 = 箱と同じ(原点も箱)。1 以上なら世界の原点からの N³(箱はその中。窓の描画は N = 64 を読む)
        uint32_t viewCellsPerSide = 0;
        // 見る体積の書き先に固い物の印の区画を持つ(エディタの時だけ。偽なら書き先は前と同じ大きさで、印の段も作らない。T-1441・D-733)
        bool viewSolidMark = false;

        // --- 保存点(T-1512)---
        // プールのスロット(1 KiB のチャンク)の数。0 = 自動(どの保存点も全部変わっても入る数。ただし SAVE_POOL_AUTO_LIMIT_BYTES まで)。
        // 小さくすると VRAM は減るが、変わった量がプールに入らない保存点は失敗する(SavePointTick が UINT64_MAX = 戻れない)
        uint32_t savePointPoolChunks = 0;

        // --- 新しいセルのページの器(T-1541・ADR-0598)---
        // ページのプールの大きさと疎なフィールドの容量。poolPages = 0 なら持たない(既定。状態の置き場も今のまま)
        CellPageStoreSizes cellPages{};
        // C-6 器が尽きたらその場所のセルを粗くする(D-725・T-1565・ADR-0607): 作り手が決める制御の値。器を持つ世界だけが使う。
        // 既定は眠らせる(enabled = 偽: 断った要求を計器で数えるだけ)。ページのプールの上限は上の cellPages
        CellCoarsenSettings coarsen{};

        // --- 真実の置き場(ADR-0643・T-1652。段 1〜7 の間は既定が木 = window_newworld_*・gpu_world のハッシュを変えない)---
        // Pages ならページの表・プール・一様の値を持つ(プールのスロットの数は上の cellPages.poolPages。0 = 初めの世界が使う数)
        GpuWorldTruth truth = GpuWorldTruth::Tree;
        // 一様の値のスロットの数(Pages の時。0 = 初めの世界が使う数)
        uint32_t uniformSlots = 0;

        // --- 物(T-1685 = T-1641 段 a・ADR-0659 Proposed。gpu_world_objects.cpp)---
        // 物の場面(nullptr = 物を持たない。物の段は 0 パス・状態の置き場もハッシュも前と同じ)。作る時だけ読む(呼んだ後は持たなくてよい。
        // GpuWorld::Options() では nullptr に戻してある)。物の刻みは刻む単位(単位 1)のセルの段の後ろで、物の状態のハッシュは
        // 要約の欄 GW_SUMMARY_BODY_HASH_* → WorldTickSummary::bodyHash(仮の世界と同じ式 PxHashBody)
        const PhysicsScene* physicsScene = nullptr;
        physics::PxParameters physicsParameters = physics::PxDefaultParameters();
        GpuPhysicsOptions physicsOptions{};
    };

    // 初めの世界の木(CPU。GpuWorld が最初のフレームで GPU へ写すもの = CPU の参照の試験の出発点)。根は x → y → z の順に枠 0 から・
    // どの根も頁を持つ(コマンドは頁のセルにだけ当たる = 実験室の箱の約束)。Layout は根のセル 1 つ = 組み立ての格子のセル 1 つ
    // (sim::PlaceLayoutRootBlock と同じ読み方。層は持たない。箱の最小の角は boxOriginCells の格子のセル)
    [[nodiscard]] MultiresNest MakeGpuWorldNest(const BakedReactionTable& table, const GpuWorldOptions& options);

    // 刻みの要約の状態の部分と帳簿の量(T-1435)。GPU の要約の段と同じ値(区画の値は語ごとの混ぜた値の和・帳簿は本物のブロックのセルの和)
    struct GpuWorldNestSummary {
        std::vector<std::string> regionNames;  // ハッシュに入る区画(VisitNestState の順)
        std::vector<uint64_t> regionHashes;    // 区画ごと(道 0 | 道 1 << 32)
        uint64_t stateHash = 0;                // 区画ごとの値を一覧の順に混ぜたもの(WorldTickSummary::cellHash)
        uint64_t energy = 0;                   // mJ の和の mod 2^64
        uint64_t liquidAmount = 0;             // 表の相が液体の物質の µmol の和
        uint64_t pushedAmount = 0;  // 表の押す物質(パッケージの pushed)の µmol の和(T-1596。液体と同じ数え方)
        uint64_t bodyEnergy = 0;    // 体のエネルギーの合計(mJ の和の mod 2^64。T-1596 = 口だけ)
        uint32_t realBlocks = 0;
    };

    // CPU の参照(試験用): nest の要約を GPU の要約の段と同じ関数で。GPU から読み戻した木なら GPU の要約とビット単位で同じ
    // (同じ機械・同じ状態。D-709 の CPU の参照ではなく、要約の段そのものの答え合わせ)。GPU が同じ並びで持たない区画があれば理由。
    // bodyEnergies = 体ごとのエネルギーの帳簿の合計(mJ。蓄えの分け方は体の段の約束)。体の状態はまだ無い = 口だけ
    // (T-1596・ADR-0622。体の段が入ったら、その段が GPU の要約の欄 GW_SUMMARY_BODY_ENERGY_* へ同じ和を足す。D-709 で差 0 を守る)
    [[nodiscard]] std::expected<GpuWorldNestSummary, std::string> SummarizeGpuWorldNest(
        const MultiresNest& nest, const BakedReactionTable& table, std::span<const uint64_t> bodyEnergies = {});

    // --- CPU の参照(D-709: GPU とは許容誤差で比べる。T-1538。当てる段と問い合わせは GpuWorld と同じ関数)---

    // 箱の軸ごとのセルの数(根を x・y・z に違う数だけ並べてよい。T-1558)
    [[nodiscard]] std::array<uint32_t, 3> GpuWorldBoxCells(lab::LabBoxShape shape);

    // 世界の長さのコマンド(つつく・置く)を箱のセルの形へ直す(GW_COMMAND_TYPE_*。T-1500)。箱の外・押すは無し(当てない)。
    // ほかの型(実験室の箱のセルのコマンド)はそのまま。GpuWorld がリングへ足す前に通すものと同じ
    [[nodiscard]] std::optional<Command> ToGpuWorldBoxCommand(const Command& command, const GpuWorldOptions& options);

    // Pages の道(options.truth = Pages。T-1653): 置くは GW_COMMAND_TYPE_PLACE_PAGE_CELLS(量 = レベル 0 のセルあたりの体積の単位。
    // GpuWorldPlaceUnits = Q241 の仮)・つつくは同じ・実験室の箱のコマンドは無し(Pages の道ではまだ当てない)。Tree は上と同じ
    [[nodiscard]] std::optional<Command> ToGpuWorldBoxCommand(const Command& command, const GpuWorldOptions& options,
                                                              const BakedReactionTable& table);

    // CPU の参照の 1 刻み(GpuWorld の単位 0 + 単位 1 と同じ順): 細かくする印(ApplyLabRefines。T-1557)→ 世界の長さのコマンドを
    // 箱のセルへ直し、並びの順に当てる(つつく・置くは gpu_world.hlsl の GwApplyBoxCellCommand・ほかは ApplyLabCommands)
    // → 当てた根をつつく → StepNest。commands は刻み tick のコマンド((targetTick, sequence) の昇順)。表の差し替えは扱わない
    void StepGpuWorldReference(MultiresNest& nest, const BakedReactionTable& table, uint64_t tick,
                               std::span<const Command> commands, const GpuWorldOptions& options);

    // StepGpuWorldReference の前半(単位 0 = 細かくする印・コマンドを当てる・当てた根をつつく)と後半(単位 1 = StepNest)。
    // 続けて呼ぶと StepGpuWorldReference と同じ。間で木を写すと「コマンドの後・刻む前」の状態が取れる(坂の計器。T-1608)
    void ApplyGpuWorldReferenceCommands(MultiresNest& nest, const BakedReactionTable& table,
                                        std::span<const Command> commands, const GpuWorldOptions& options);
    void StepGpuWorldReferenceNest(MultiresNest& nest, const BakedReactionTable& table, uint64_t tick,
                                   const GpuWorldOptions& options);

    // 箱のセル(レベル 0)を世界の mm で足した問い合わせの答え(GpuWorld が ReadFrame で返す答えと同じ関数。T-1529)
    [[nodiscard]] std::vector<uint64_t> AnswerGpuWorldQueries(const MultiresNest& nest, const BakedReactionTable& table,
                                                              const GpuWorldOptions& options,
                                                              std::span<const WorldQuery> queries);

    class GpuWorld final : public World {
    public:
        static constexpr uint32_t FRAME_SLOT_COUNT = 4;
        // 1 刻みの単位(T-1513): 単位 0 = 当てる・単位 1 = 刻む + 要約
        static constexpr uint32_t UNITS_PER_TICK = 2;
        static constexpr uint32_t APPLY_UNIT = 0;
        static constexpr uint32_t TICK_UNIT = 1;
        static constexpr uint32_t MAX_UNITS_PER_FRAME = 128;
        static constexpr uint32_t MAX_TICKS_PER_FRAME = MAX_UNITS_PER_FRAME /
                                                        UNITS_PER_TICK;  // 1 フレームの要約の数の上限
        // リング(まだ当てていないコマンド)の上限
        static constexpr uint32_t COMMAND_CAPACITY = gpuworld::GW_RING_CAPACITY;
        // 見る体積の書き先の数(仮の世界の抽出の組と同じ。描画と書く側が別の書き先を使う。書いている分 4 組〔1 フレーム 2 組 ×
        // GPU にある 2 フレーム〕+ 描画が補間に選べる 3 組 = 7 組。T-1575・T-1593・ADR-0621・ADR-0623)
        static constexpr uint32_t VIEW_TARGET_COUNT = 7;
        static constexpr uint32_t CELL_SIZE_MM = gpuworld::GW_CELL_SIZE_MM;  // 箱のレベル 0 のセル(0.5 m)

        // 初めの世界(MakeGpuWorldNest)を最初のフレームで GPU へ写す
        [[nodiscard]] static std::expected<std::unique_ptr<GpuWorld>, std::string> Create(
            ID3D12Device5* device, const BakedReactionTable& table, const GpuWorldOptions& options = {});

        ~GpuWorld() override = default;

        // --- World: 進め方 ---
        [[nodiscard]] uint32_t FrameSlotCount() const override { return FRAME_SLOT_COUNT; }
        [[nodiscard]] uint32_t MaxUnitsPerFrame() const override { return MAX_UNITS_PER_FRAME; }
        [[nodiscard]] uint32_t UnitsPerTick() const override { return UNITS_PER_TICK; }
        // 単位 0(当てる単位)から記録すればその刻みのコマンドはまだ当てていない
        [[nodiscard]] uint64_t NextApplyTick(uint64_t tick, uint32_t unit) const override {
            return unit == 0 ? tick : tick + 1;
        }
        [[nodiscard]] uint32_t FreeCommandSlots() const override { return COMMAND_CAPACITY - m_queuedCommandCount; }
        [[nodiscard]] bool ExtractsPreviousTick() const override { return true; }

        [[nodiscard]] ID3D12CommandList* RecordFrame(uint32_t slot, const WorldFrameInput& input) override;
        [[nodiscard]] WorldFrameReadback ReadFrame(uint32_t slot) override;

        // --- 状態の置き場(T-1541): 木の置き場(GpuMultires::SaveSpans)+ セルのページの器(持つ時。見出し + 密な並び・置き場の束)。
        // セーブポイント・早送りが写す並び
        [[nodiscard]] std::vector<GpuMultires::StateSpan> StateSpans() const;
        // セルのページの器のバッファ(持たなければ nullptr。並びは common/cell_page_store.hlsli・CPU の参照は CellPageStore)
        [[nodiscard]] ID3D12Resource* CellPageSide() const { return m_cellPageSide.Get(); }
        [[nodiscard]] ID3D12Resource* CellPageBundle() const { return m_cellPageBundle.Get(); }
        [[nodiscard]] uint64_t CellPageSideBytes() const { return m_cellPageSideBytes; }
        [[nodiscard]] uint64_t CellPageBundleBytes() const { return m_cellPageBundleBytes; }
        // セルのページの要求の語(CPS_REQUEST_* × poolPages。T-1565): 法則の段(液体・スリープ・押す物質の流れ)が原子的な OR で書き、
        // 次のティックの初めの器の段が当てて 0 に戻す。C-6 の制御の並び(common/cell_coarsen.hlsli の CC_*。CC_W_PAGE_SHORTAGE・
        // CC_W_USED_PAGES・CC_W_PREDICT はページの表の段が書くインターフェース)
        [[nodiscard]] ID3D12Resource* CellPageRequests() const { return m_cellPageRequests.Get(); }
        [[nodiscard]] ID3D12Resource* CellCoarsenState() const { return m_cellCoarsen.Get(); }
        [[nodiscard]] uint64_t CellCoarsenBytes() const { return m_cellCoarsenBytes; }

        // --- ページの道の置き場(Pages の時だけ。持たなければ nullptr / 0。並びは common/cell_page_table.hlsli・CPU の像は
        // BuildGpuWorldPages。T-1652)---
        [[nodiscard]] ID3D12Resource* PageTable() const { return m_pageTable.Get(); }
        [[nodiscard]] ID3D12Resource* PagePool() const { return m_pagePool.Get(); }
        [[nodiscard]] ID3D12Resource* PageUniform() const { return m_pageUniform.Get(); }
        [[nodiscard]] uint64_t PageTableBytes() const { return m_pageTableBytes; }
        [[nodiscard]] uint64_t PagePoolBytes() const { return m_pagePoolBytes; }
        [[nodiscard]] uint64_t PageUniformBytes() const { return m_pageUniformBytes; }
        // 作った時の大きさ(Pages の時。poolPages・uniformSlots は自動で決めた値)
        [[nodiscard]] const GpuWorldOptions& Options() const { return m_options; }

        // --- World: 保存点(T-1512。gpu_world_save_point.cpp)---
        // 保存点が全部変わっても入るプールの自動の上限(これを超える世界では自動の数を縮める = 古い保存点が失敗しうる)
        static constexpr uint64_t SAVE_POOL_AUTO_LIMIT_BYTES = uint64_t{256} << 20;

        [[nodiscard]] bool CreateSavePoints(ID3D12Device5* device, uint32_t count) override;
        [[nodiscard]] uint32_t SavePointCount() const override { return static_cast<uint32_t>(m_saveRows.size()); }
        // 失敗した保存点(プールが尽きた。ReadFrame で分かる)は UINT64_MAX
        [[nodiscard]] uint64_t SavePointTick(uint32_t index) const override;
        void DiscardSavePointsAfter(uint64_t tick) override;
        // 置き場全体(プール + 表)を保存点の数で割った値(呼ぶ側が × 数で VRAM を数える)
        [[nodiscard]] uint64_t SavePointBytes() const override;

        // 保存点の置き場の使い方(試験・計測用。usedChunks は最後に ReadFrame した保存点のフレームの時の値)
        struct SavePointUsage {
            uint32_t stateChunks = 0;  // 世界の状態のチャンクの数(1 個を丸ごと写すと、この数のスロットを使う)
            uint32_t poolChunks = 0;   // プールのスロットの数
            uint32_t usedChunks = 0;   // 使っているスロットの数
            uint64_t storeBytes = 0;   // 置き場全体(VRAM)
        };
        [[nodiscard]] SavePointUsage SavePointUse() const;

        // --- World: 反応表(物質の一覧が変わる表は、差し替えのティックに世界のセルを名前で付け替える。T-1542・ADR-0603)---
        [[nodiscard]] const BakedReactionTable& Table() const override { return m_table; }
        // Pages の道は、物質が消える差し替えと ID が u8 を超える表を断る(付け替えは ID の名前の付け替えだけ。T-1653)
        [[nodiscard]] std::expected<void, std::string> CheckTableSwap(const BakedReactionTable& table) const override;

        // 表 from から表 to へ替えられるか(差し替えが続く時は 1 つ前の表から。断る時は理由)。物質の数が要約の帳簿の印(液体・押す物質)と
        // 見る物質の欄(16 bit)に入り、名前で付け替えられる(BuildSpeciesRemap)こと
        [[nodiscard]] static std::expected<void, std::string> CheckTableChange(const BakedReactionTable& from,
                                                                               const BakedReactionTable& to);

        // 見る体積に量を書く物質(作った時の GpuWorldOptions::viewSpecies を、物質の一覧が変わるたびに名前で追う。消えた物質は 0 = 無し)
        [[nodiscard]] const std::array<uint32_t, VIEW_VOLUME_SPECIES_COUNT>& ViewSpecies() const {
            return m_viewSpecies;
        }

        // --- World: 見る体積 ---
        [[nodiscard]] WorldViewVolume ViewVolume() const override;
        [[nodiscard]] ID3D12Resource* ViewTarget(uint32_t target) const override {
            return target < VIEW_TARGET_COUNT ? m_views[target].Get() : nullptr;
        }

        // 試験用: WorldFrameInput::readBodies のフレームの終わりに写した世界の木を読む(そのリストを GPU が終えた後。置き場は 1 つで、
        // 次の readBodies のフレームが上書きする)。CPU の参照と許容誤差で比べる試験が使う(D-709)
        [[nodiscard]] bool ReadState(MultiresNest& nest) const { return m_box.Read(nest); }

        // 状態のハッシュに入る区画の名前(VisitNestState の順。CPU の一覧と同じかを試験が比べる。T-1435)
        [[nodiscard]] std::vector<std::string> SummarizedRegions() const;
        // 最後の ReadFrame の最後の刻みの、区画ごとの要約(SummarizedRegions の順。試験で違った区画を名指す)
        [[nodiscard]] const std::vector<uint64_t>& LastRegionHashes() const { return m_lastRegionHashes; }
        // 最後の ReadFrame の刻みごとの、要約の段(帳簿 + 区画)の GPU の時間(タイムスタンプの刻み。計測用)
        [[nodiscard]] const std::vector<uint64_t>& LastSummaryGpuTicks() const { return m_lastSummaryTicks; }
        // 最後に読んだフレームの刻みごとの器の段(器の 8 パス + 返す要求 + C-6 の制御 + 要求を 0 に = 11 パス)の GPU の時間
        // (タイムスタンプの刻み。器を持つ世界だけ・持たなければ空。T-1566)
        [[nodiscard]] const std::vector<uint64_t>& LastCellPageGpuTicks() const { return m_lastCellPageTicks; }

        // --- 物(T-1685。持たなければ nullptr)---
        // WorldFrameInput::readBodies のフレームは物の読み戻しも写す(そのリストを GPU が終えた後に ReadBodies)
        [[nodiscard]] const GpuPhysics* Physics() const { return m_physics.get(); }

    private:
        struct FrameSlot {
            ComPtr<ID3D12CommandAllocator> allocator;
            ComPtr<ID3D12GraphicsCommandList10> list;

            // --- このフレームに足すコマンド(リングの末尾へ写す元)---
            ComPtr<ID3D12Resource> commandUpload;  // CPU が書く写し(COMMAND_CAPACITY 個)
            ComPtr<ID3D12Resource> commands;       // Enqueue が読む(UAV の u5)
            std::vector<Command> newCommands;

            // --- 細かくする要求の写しの元(T-1557。細かくする枠を持つ箱だけ。REFINE_UPLOAD_BYTES を前から詰めて使う)---
            ComPtr<ID3D12Resource> refineUpload;
            uint64_t refineUploadUsed = 0;

            // --- 読み戻し ---
            ComPtr<ID3D12Resource> summaries;  // 刻みの要約(MAX_TICKS_PER_FRAME × GW_SUMMARY_WORDS 語。UAV)
            ComPtr<ID3D12Resource> summaryReadback;
            ComPtr<ID3D12Resource> timestampReadback;  // TIMESTAMPS_PER_SLOT × 8 バイト(gpu_world.cpp)
            ComPtr<ID3D12Resource> events;             // 出来事のリスト(GW_EVENT_LIST_WORDS 語。UAV。当てる段の u5)
            ComPtr<ID3D12Resource> eventReadback;
            uint64_t firstTick = 0;
            uint32_t firstUnit = 0;             // 最初の単位の、刻みの中の番号
            uint32_t unitCount = 0;             // 投げた単位の数
            uint32_t summaryCount = 0;          // 終えた刻みの数(単位 1 の数。要約 i は S(firstTick + i + 1))
            std::vector<WorldEvent> cpuEvents;  // CPU が見つけた出来事(刻みを過ぎたコマンド)
            std::vector<WorldQuery> queries;    // このフレームの問い合わせ(T-1529。答えは ReadFrame で木を読んで作る)

            // このリストを GPU が終えるまで持つもの(差し替えた前の表・フックが置いたもの)
            std::vector<ComPtr<ID3D12Resource>> keepAlive;

            // --- 保存点(T-1512): このフレームで写した保存点と、置き場の見出しの読み戻し ---
            uint32_t savedRow = WORLD_NO_SAVE_POINT;
            uint32_t savedGeneration = 0;
            bool saveStatusRecorded = false;
            ComPtr<ID3D12Resource> saveStatusReadback;
        };

        // 保存点 1 つ(CPU の側。中身は GPU の置き場の表)
        struct SaveRow {
            uint64_t tick = UINT64_MAX;                       // 戻れる刻み(失敗・捨てた・まだなら UINT64_MAX)
            bool releasePending = false;                      // 次のフレームの先頭で GPU の表を捨てる
            uint32_t generation = 0;                          // 写すたびに + 1(読み戻しが別の回の写しの失敗を当てない)
            std::shared_ptr<const BakedReactionTable> table;  // 保存点の境界の表(戻すと、この表へ)
        };

        GpuWorld(BakedReactionTable table, GpuLabBox box, gpu::DebugRing ring, MultiresNest initial,
                 const GpuWorldOptions& options);

        [[nodiscard]] bool CreateResources(ID3D12Device5* device);
        [[nodiscard]] bool CreateCellPageStore(ID3D12Device5* device);  // gpu_world_save_point.cpp
        [[nodiscard]] bool CreatePageTruth(ID3D12Device5* device);      // ページの道の置き場(gpu_world_save_point.cpp)
        void RecordPageTruthUpload(ID3D12GraphicsCommandList10* list);  // 最初のフレーム(gpu_world_save_point.cpp)
        // --- Pages の道の入口と出口の段(gpu_world_page_steps.cpp。T-1653)---
        [[nodiscard]] bool CreatePageSteps(ID3D12Device5* device);
        // 状態のハッシュの区画をページの置き場(表・プール・一様の値・器の見出し・器の束・C-6 の制御)にする(木の区画は外す)
        void MakePageStateRegions();
        void RecordPageApply(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint64_t tick);
        void RecordPageSummarize(ID3D12GraphicsCommandList10* list, uint32_t slot, uint32_t summaryIndex);
        void RecordPageView(ID3D12GraphicsCommandList10* list, uint32_t target, bool writeSolidMark);
        // 温度の伝導の 1 ティック(刻む単位の器の段の後・要約の前。T-1654 の段 4a)
        void RecordPageConduct(ID3D12GraphicsCommandList10* list, uint64_t tick);
        // 物質の付け替え(newIds = 今の ID → 新しい ID)と物質の印の写し直し(表 table の)
        [[nodiscard]] bool RecordPageRemap(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                           std::span<const uint32_t> newIds);
        [[nodiscard]] bool RecordPageMasks(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                           const BakedReactionTable& table);
        void BindPageSteps(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS out,
                           D3D12_GPU_VIRTUAL_ADDRESS in, const std::array<uint32_t, 4>& constants);
        [[nodiscard]] uint32_t PackedPages() const;
        [[nodiscard]] uint32_t Level0PageCount() const;
        // --- セルのページの器の段と C-6 の制御(gpu_world_cell_pages.cpp。T-1565)---
        [[nodiscard]] bool CreateCellPageStep(ID3D12Device5* device);
        // --- 物(gpu_world_objects.cpp。T-1685)---
        // 物の場面から物の物理と、物の状態のハッシュの段を作る(場面が無ければ何もしない)
        [[nodiscard]] std::expected<void, std::string> CreateObjects(ID3D12Device5* device);
        // 最初のフレーム: 物の初めの状態を置く
        void RecordObjectsUpload(ID3D12GraphicsCommandList10* list);
        // 刻む単位(ティック tick)のセルの段の後ろ: 物の 1 刻み → 物の状態のハッシュを要約 summaryIndex へ(物が無ければ 0 パス)
        [[nodiscard]] bool RecordObjectsTick(ID3D12GraphicsCommandList10* list, uint32_t slot, uint32_t summaryIndex,
                                             uint64_t tick);
        // セーブポイントへ戻した・早送りで写した後: 物の刻みの位置をティック tick の境界へ(状態は置き場ごと写してある)
        void ResetObjectsCursor(uint64_t tick);
        // 刻み tick の単位 0 のセルの段の前: 刻み tick の押すコマンドを物へ(T-1686)
        void RecordObjectsCommands(ID3D12GraphicsCommandList10* list, uint64_t tick);
        // 表を替える前: 環境の重力が変われば物の重力も(T-1686)
        void ChangeObjectsGravity(const BakedReactionTable& table);
        // ティック tick の初め: 押す物質の流れが止まったページを返す → 器の段 → C-6 の制御(要約 summaryIndex へ計器)→ 要求を 0 に
        void RecordCellPageTick(ID3D12GraphicsCommandList10* list, uint32_t slot, uint32_t summaryIndex, uint64_t tick);
        [[nodiscard]] bool ValidateInput(uint32_t slot, const WorldFrameInput& input) const;
        [[nodiscard]] bool PreviousExtractionFits(const WorldFrameInput& input) const;
        // 新しいコマンドを枠へ移す(刻みを過ぎたコマンドは捨てて出来事に)。並びがリングの末尾より前なら false(何も変えない)
        [[nodiscard]] bool TakeFrameCommands(FrameSlot& frame, const WorldFrameInput& input);
        void RecordRingClear(ID3D12GraphicsCommandList10* list);
        [[nodiscard]] bool RecordEnqueue(ID3D12GraphicsCommandList10* list, FrameSlot& frame);
        void RecordApply(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint64_t tick);
        // 刻み tick の細かくする印(控えたもの)を木の要求の組にして流し、控えから外す(T-1557。無ければ何もしない)
        [[nodiscard]] bool RecordRefines(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint64_t tick);
        // 刻み endTick の前までを記録したので、その刻みのコマンドの数をリングの空きへ返す
        void RetireQueuedTicks(uint64_t endTick);
        void RecordSummaryClear(ID3D12GraphicsCommandList10* list, FrameSlot& frame);
        // 区画の一覧(VisitNestState)から GPU の置き場の一覧を作る(大きさが合わなければ false)
        [[nodiscard]] bool MakeStateRegions();
        [[nodiscard]] bool RecordUnits(ID3D12GraphicsCommandList10* list, uint32_t slot, const WorldFrameInput& input);
        void RecordSummarize(ID3D12GraphicsCommandList10* list, uint32_t slot, uint32_t summaryIndex);
        void RecordExtract(ID3D12GraphicsCommandList10* list, uint32_t slot, const WorldFrameInput& input);
        void RecordViewVolume(ID3D12GraphicsCommandList10* list, uint32_t target, bool writeSolidMark);
        void RecordReadbacks(ID3D12GraphicsCommandList10* list, uint32_t slot);
        // 問い合わせの答え(T-1529。読み戻した木から CPU で。sim/world_query)
        [[nodiscard]] std::vector<uint64_t> AnswerQueries(std::span<const WorldQuery> queries);
        // 見る体積の 1 辺。見る体積を決めていなければ箱を囲む立方体(箱の一番長い辺。T-1558)
        [[nodiscard]] uint32_t ViewCellsPerSide() const;
        // 箱の最小の角の、見る体積のセル(見る体積が箱と同じなら 0)
        [[nodiscard]] std::array<uint32_t, 3> BoxOffsetInView() const;

        // --- スナップショットの早送り(gpu_world_adopt.cpp)---
        [[nodiscard]] bool CreateAdoptPipeline(ID3D12Device5* device);
        // 写す元(adoptFrom)が同じ作りの GpuWorld か(違えば理由)
        [[nodiscard]] std::expected<const GpuWorld*, std::string> CheckAdoptSource(const WorldFrameInput& input) const;
        [[nodiscard]] bool RecordAdopt(ID3D12GraphicsCommandList10* list, FrameSlot& frame, const GpuWorld& source);

        // --- 保存点(gpu_world_save_point.cpp)---
        [[nodiscard]] bool ValidateSaveInput(const WorldFrameInput& input) const;
        // フレームの先頭(コマンドを足す前): 置き場を空にする(最初だけ)→ 捨てる → 戻す / 写す → 締め
        [[nodiscard]] bool RecordSavePoints(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                            const WorldFrameInput& input);
        void RecordSaveRelease(ID3D12GraphicsCommandList10* list, uint32_t row);
        // 状態の置き場ごとに、チャンクを 1 グループずつ(起動のグループの上限で分ける)
        void RecordSaveSpans(ID3D12GraphicsCommandList10* list, ID3D12PipelineState* pipeline, uint32_t rowWord);
        [[nodiscard]] bool RecordRestoreTable(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint32_t row);

        // 表を table へ替える(GPU の表・要約の帳簿の印(液体・押す物質)・見る物質を一緒に)。remapCells なら物質の一覧の違いを世界のセルへ名前で
        // 付け替える(差し替えの印。セーブポイントへ戻す・早送りは状態が表と一緒に来るので付け替えない)。T-1542
        [[nodiscard]] bool RecordTableChange(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                             const BakedReactionTable& table, bool remapCells);
        void RecordSaveStatus(ID3D12GraphicsCommandList10* list, FrameSlot& frame);
        void ReadSaveStatus(FrameSlot& frame);

        BakedReactionTable m_table;
        GpuLabBox m_box;
        std::array<uint32_t, VIEW_VOLUME_SPECIES_COUNT> m_viewSpecies{};  // 今の表の ID(ViewSpecies)
        gpu::DebugRing m_ring;
        GpuWorldOptions m_options;

        // --- 最初のフレームで写す初めの箱 ---
        MultiresNest m_initial;
        bool m_uploaded = false;

        // --- 段 ---
        ComPtr<ID3D12PipelineState> m_enqueuePipeline;
        ComPtr<ID3D12PipelineState> m_applyPipeline;
        ComPtr<ID3D12PipelineState> m_summarizePipeline;
        ComPtr<ID3D12PipelineState> m_summarizeRegionPipeline;
        ComPtr<ID3D12PipelineState> m_extractPipeline;
        ComPtr<ID3D12PipelineState> m_extractSolidPipeline;  // 固い物の印(viewSolidMark の時だけ。T-1441)
        ComPtr<ID3D12PipelineState> m_adoptPipeline;         // スナップショットの早送り(R-8b)

        // --- 枠・見る体積・コマンドのリング ---
        std::array<FrameSlot, FRAME_SLOT_COUNT> m_slots;
        std::array<ComPtr<ID3D12Resource>, VIEW_TARGET_COUNT> m_views;
        ComPtr<ID3D12Resource> m_summaryZeros;  // 要約の欄を 0 にする写しの元
        ComPtr<ID3D12QueryHeap> m_timestamps;   // 枠 × TIMESTAMPS_PER_SLOT(gpu_world.cpp)
        ComPtr<ID3D12Resource> m_commandRing;   // コマンドのリング(UAV の u4。common/gpu_world.hlsli)

        // --- 要約(T-1435): 帳簿の物質の印(液体・押す物質。作る時の表から。最初のフレームで写す)・状態の区画の GPU の置き場 ---
        std::vector<uint32_t> m_ledgerMaskWords;
        ComPtr<ID3D12Resource> m_ledgerMaskUpload;
        ComPtr<ID3D12Resource> m_ledgerMask;

        struct StateRegion {
            std::string name;
            uint32_t readAs = 0;  // GW_REGION_*
            std::vector<GpuMultires::StateSpan> spans;
        };

        std::vector<StateRegion> m_regions;  // ハッシュに入る区画(VisitNestState の順)
        std::vector<uint64_t> m_lastRegionHashes;
        std::vector<uint64_t> m_lastSummaryTicks;
        std::vector<uint64_t> m_lastCellPageTicks;

        // --- 問い合わせ(T-1529): 答えを待っている枠(無ければ WORLD_NO_SAVE_POINT)・読み戻した木の置き場 ---
        uint32_t m_querySlot = WORLD_NO_SAVE_POINT;
        MultiresNest m_queryNest;

        // リングの CPU の側(中身は持たない): 末尾の通し番号・まだ当てていない刻みごとの数(空きを数える)・最後に足したコマンド(並びを守る)
        struct QueuedTick {
            uint64_t targetTick = 0;
            uint32_t count = 0;
        };

        uint32_t m_ringTail = 0;
        std::vector<QueuedTick> m_queuedTicks;
        uint32_t m_queuedCommandCount = 0;
        std::optional<Command> m_lastEnqueued;
        // 細かくする印(T-1557): リングへ入れず CPU に控える((targetTick, sequence) の昇順。当てる単位で外す・戻す / 写すと捨てる)
        std::vector<Command> m_refines;

        // --- セルのページの器(T-1541): 見出し + 密な並び・置き場の束と、最初のフレームで写す空の像 ---
        ComPtr<ID3D12Resource> m_cellPageSide;
        ComPtr<ID3D12Resource> m_cellPageBundle;
        ComPtr<ID3D12Resource> m_cellPageSideUpload;
        ComPtr<ID3D12Resource> m_cellPageBundleUpload;
        uint64_t m_cellPageSideBytes = 0;
        uint64_t m_cellPageBundleBytes = 0;

        // --- ページの道(T-1652): 最初のフレームで写す像(写した後は捨てる)と置き場 ---
        std::optional<GpuWorldPagesImage> m_pagesInitial;
        ComPtr<ID3D12Resource> m_pageTable;
        ComPtr<ID3D12Resource> m_pagePool;
        ComPtr<ID3D12Resource> m_pageUniform;
        ComPtr<ID3D12Resource> m_pageTableUpload;
        ComPtr<ID3D12Resource> m_pagePoolUpload;
        ComPtr<ID3D12Resource> m_pageUniformUpload;
        uint64_t m_pageTableBytes = 0;
        uint64_t m_pagePoolBytes = 0;
        uint64_t m_pageUniformBytes = 0;
        // --- Pages の道の段(T-1653): ルート署名(u0 表・u1 プール・u2 一様・u3 器の見出し・u4 出口・u5 入口 / 定数 4 語)・物質の印 ---
        ComPtr<ID3D12RootSignature> m_pageRoot;
        std::vector<ComPtr<ID3D12PipelineState>> m_pagePipelines;  // gpu_world_page_steps.cpp の PAGE_SHADERS の順
        ComPtr<ID3D12Resource> m_pageMask;
        ComPtr<ID3D12Resource> m_pageMaskUpload;
        std::vector<uint32_t> m_pageMaskWords;
        // 物質の熱の表(表の差し替えで写し直す)と伝導の作業の置き場(ティックの中だけ。状態の区画に入れない。T-1654)
        ComPtr<ID3D12Resource> m_pageHeat;
        ComPtr<ID3D12Resource> m_pageHeatUpload;
        std::vector<uint32_t> m_pageHeatWords;
        ComPtr<ID3D12Resource> m_pageConduct;

        // --- 器の段と C-6 の制御(T-1565): 要求の語・前置和の作業・制御の並び(状態の置き場に入る)と段 ---
        ComPtr<ID3D12Resource> m_cellPageRequests;
        ComPtr<ID3D12Resource> m_cellPageScan;
        ComPtr<ID3D12Resource> m_cellCoarsen;
        ComPtr<ID3D12Resource> m_cellCoarsenUpload;
        uint64_t m_cellCoarsenBytes = 0;
        ComPtr<ID3D12RootSignature> m_cellPageRoot;
        std::vector<ComPtr<ID3D12PipelineState>>
            m_cellPagePipelines;  // gpu_world_cell_pages.cpp の CELL_PAGE_SHADERS の順

        // --- 保存点(T-1512)---
        std::vector<SaveRow> m_saveRows;
        std::vector<GpuMultires::StateSpan> m_saveSpans;  // 世界の状態の置き場(StateSpans)
        std::vector<uint32_t> m_saveSpanFirstChunk;       // 置き場ごとの最初のチャンクの通し番号
        uint32_t m_saveChunks = 0;
        uint32_t m_savePool = 0;
        uint32_t m_saveUsed = 0;
        uint64_t m_saveStoreBytes = 0;
        bool m_saveInitPending = false;
        uint32_t m_saveReference = WORLD_NO_SAVE_POINT;  // 次に写す時に比べる保存点(最後に写した・戻した保存点)
        std::shared_ptr<const BakedReactionTable> m_tableSnapshot;  // 今の表の写し(差し替えるまで保存点どうしで共有)
        ComPtr<ID3D12Resource> m_saveStore;
        ComPtr<ID3D12PipelineState> m_saveInitPipeline;
        ComPtr<ID3D12PipelineState> m_saveReleasePipeline;
        ComPtr<ID3D12PipelineState> m_saveChunksPipeline;
        ComPtr<ID3D12PipelineState> m_saveRestorePipeline;
        ComPtr<ID3D12PipelineState> m_saveFinishPipeline;

        // --- 物(T-1685)---
        std::unique_ptr<GpuPhysics> m_physics;
        ComPtr<ID3D12PipelineState> m_summarizeBodiesPipeline;  // 物の状態のハッシュ(shaders/sim/gpu_world_bodies.hlsl)
        ComPtr<ID3D12PipelineState> m_applyPushesPipeline;      // 押すコマンド(同じファイル。T-1686)
        int64_t m_physicsRate = 0;                              // 物理の 1 秒あたりの小刻みの数(押す力積の式)
    };

}  // namespace bicameral::sim
