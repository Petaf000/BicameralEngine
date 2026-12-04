// gpu_multires.h — 多重解像度の木(sim/multires_nest の CPU リファレンスと同じ形)を GPU に置き、
// 世界の木の要求の処理(Compute の段 shaders/sim/multires_tree.hlsl + Work Graph shaders/sim/multires_graph.hlsl。T-0018)・
// 観察の影を作る・引き戻す(Work Graph の再帰)・反応の刻み(Compute。multires_step.hlsl)を記録する(T-0017)。
// 活性のブロックだけ刻む(Work Graph の ActivitySeedNode → WakeFaceNode → ActivityStepNode。T-0100)と、
// 静かな葉を粗くする要求を作る(Compute の TreeQuiet。T-0101)・静かで一様になった頁を畳む(TreeFoldCheck → TreeFold。T-0103)もできる。
// 活性の種の一覧は 2 本を刻みごとに入れ替える(この刻みの種 = GPU の入力、次の刻みの種 = u13 に書き足す)。
// 熱の伝導(MultiresStepOptions::conduction。T-0107)は Compute の段 shaders/sim/multires_conduct.hlsl(印 → 頁 → 端数の枠 → 埋める →
// 面の流れ → 変化を足して反応)。活性の刻みでは Work Graph が刻むブロックを伝導の一覧に足し、段はその一覧のブロックだけを受け持つ。
// 細かいレベルの小刻み(subcycleBaseLevel・maxSubcycleGap。T-0109)は、印 〜 流れを小刻みごとに積み、小刻みの終わりに変化を足して
// (ConductEnd)変わったブロックの隣を活性のグラフで起こす。
// 伝導の面の流れは運ぶ計算の共通の土台の当てる段(common/transport_apply.hlsli の TxFlowCell。CPU と同じ関数。T-0766)。世界の端
// (MultiresNest::edges。T-0773)は RecordUpload が表の語(t2。common/multires_table_words.hlsli)に写し、開いた端の面は外の柱と流れる。
// 細かいレベルの熱の陰解法(MultiresStepOptions::implicitConduction。T-0132)は、流れの段が基準より細かいブロックを飛ばし、流れの後に
// 陰解法の段(sim/gpu_multires_implicit。EnableImplicitConduction で作る)が系を作って解き、変化を伝導の表へ足す(ConductApply が足す)。
//
// 使い方(テスト。1 刻み = 要求の処理と影の出来事 → 刻む → 影の引き戻し。CPU の test::StepMultiresScene と同じ順。
// 刻むのは RecordStep〔全部〕か RecordStepActive〔活性だけ。CPU の StepActive〕):
//   auto gpu = GpuMultires::Create(device, table, capacity);
//   gpu->RecordUpload(list, nest);                 // 最初だけ
//   gpu->RecordRequests(list, requests); gpu->RecordProcessRequests(list, ring);
//   gpu->RecordStep(list, ring, seed, tick); gpu->RecordPullBack(list, ring, ...);
//   gpu->RecordReadback(list);  → 投げて待つ →  gpu->Read(nest);
// 各操作の後に UAV のバリアを入れる(次の操作は前の書き込みを読む)。
// 外の段(実験室の箱・太陽の影の柱・新しい世界の段など)は、同じルート署名で自分の Compute を起動する: SetExternalViews で u4・u5 に
// 外のバッファを結び、RecordExternalDispatch で外の定数 4 語つきで投げる(前は覗き窓が最初の使い手。T-0096。D-724 で消した)。
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/cell_view.hlsli"
#include "gpu/com_ptr.h"
#include "gpu/pipeline_cache.h"
#include "gpu/resources.h"
#include "gpu/work_graph.h"
#include "sim/multires_fields.h"
#include "sim/multires_nest.h"
#include "sim/reaction_table.h"

namespace bicameral::sim {

    struct GpuMultiresOptions {
        // 活性の Work Graph(shaders/sim/multires_activity_graph.hlsl)を作る。RecordStepActive に要る。
        // 反応の核を含んで大きい(debug の GPU-based validation で作るのに数分)ので、使う時だけ
        bool activity = false;

        // 活性の刻みの熱の伝導の段(埋める・流れ・足す)を Work Graph(shaders/sim/multires_conduct_graph.hlsl)で投げる。
        // 無ければ Compute(全部の枠の数だけグループを投げ、一覧の数を超えたグループは何もしない)。T-0107 で両方を測り、差は揺れの中で
        // Compute がわずかに安かったので既定は Compute(D-302。docs/perf.md)
        bool conductionGraph = false;

        // 成分の二段(T-0176。CPU の EnableWideCells の世界と同じ): セルは「インライン 8 + 頁ごとの溢れ」で、全部を刻む Compute
        // (RecordStep の伝導なし)が 9 種目以上の生成物を待たせずに作る。溢れは u6 の後ろに、頁ごとの見出し(288 B)と、使う分だけ配る
        // 4 KiB の塊の置き場に取る(shaders/common/multires_wide.hlsli。T-0236)。伝導の段(陽解法)も溢れを読む(T-0211)。
        // 要求の処理は細かくする(子の頁へ溢れを写す・親を覆う)と頁を返す・配る時に空にするまで(T-0237)。粗くする和集合・端数の溢れ
        // (T-0311)・影と畳む(T-0312)・陰解法・活性のグラフ・覗き窓(T-0238・T-0212)はまだ溢れを読まない。陰解法は使えない
        bool wideCells = false;
        // 溢れの塊の置き場の塊の数(1 塊 4 KiB。0 = 既定: 頁の数 × 2 と、1 頁の両面を全部の溢れで埋める数の大きい方)。
        // 尽きた時だけ溢れるセルを待たせて MR_COUNTER_LIMIT_PRODUCTS に数える(T-0236)
        uint32_t wideChunks = 0;
        // 速い形に入らないセルを刻む作業場の段のグループの数(T-0380。0 = 既定 MR_WIDE_SPACE_GROUPS)。作業場の VRAM はグループの数に
        // 比例し(1 グループ 64 スレッド × 8 語 × 1 セルの上限)、同時に刻めるブロックの数もグループの数まで
        uint32_t wideSpaceGroups = 0;

        // セルの成分ごとの層の量(T-1221。ADR-0481 の 5): 層の頁(層のある頁だけ。1 頁 48 KiB)の数。0 = 層を持たない(今と同じ。
        // CPU の頁に層があっても GPU は層を知らず、読み戻しは CPU の前の層を付け替えるだけ)。0 でなければ RecordUpload が層のある頁を写し、
        // 刻み(RecordStep・RecordStepActive)の後に層を合わせる段が層 = min(前の層, 今の量) に付け替え、Read が CPU の頁の層を GPU の層で置き換える。
        // 細かくする(要求の鎖・影の鎖)は子の頁へ親の層を写す(層の頁は空きのスタックから取る。T-1240 の 2 段目)。層の頁が尽きたら
        // 層のある所を細かくする要求を断って ReadLayerShortage に数える(量は変わらない。仮・ユーザー未確認)。
        // 粗くする(子の層の和 ÷ 8)・畳む(層まで一様な時だけ。一様の枠の層へ)・広げる(一様の枠の層を頁へ)も CPU と同じに配る(T-1240 の 3 段目)。
        // 一様の枠の層は枠ごとに決まった場所(枠 1 つ 96 B。layerPages > 0 の世界だけ。尽きない)。粗くする親に層の頁が要る時に尽きたら
        // 粗くする要求も断る。影の鎖・広げる時は断れないので、尽きたら数えて層なし(layerPages を影の鎖・広げる分まで持つ約束)。
        // まだの所: 溢れを使う世界の層は写さない(RecordUpload が false。T-1240 の 5)。層を使う世界(EnableCellLayers)は
        // layerPages = 0 の GPU には写さない(RecordUpload が false。粒の印を知らないと結果が変わる。D-428)
        uint32_t layerPages = 0;

        // 登録した欄のうち配り手の欄・この刻みだけの欄(T-1252 段 2。ADR-0500 の 3・ADR-0532)の、欄ごとの欄の頁の数と値の数の和の上限。
        // 0 = 持たない(載せる欄がある世界は RecordUpload が false。GPU が欄を知らないまま木を動かすと結果が CPU と変わる。D-428)。
        // 置き場は層の置き場の後ろ(u4 の同じバッファ。並びは common/multires_field_pages.hlsli の「欄の区画」)。RecordUpload が写し、Read が戻す。
        // 木の段の要求の処理(割り当て・細かくする鎖・粗くする・解放。TreeSettle の一様のままの判定)は区画を読み書きし、CPU と
        // 頁の番号までビット一致(T-1252 段 2 の 4 本目。試験 gpu_field_region)。欄の頁が尽きたら細かく/粗くする要求を断る(GPU だけ。数える)。
        // 影の鎖(RecordRefineShadow・RecordPullBack)・畳む(RecordFoldPages)・広げる(刻みの TreeExpand)も区画を読み書きする(5 本目)。
        // 影・広げる段で欄の頁が尽きたら頁なしで数える(断れない。CPU とずれる = fieldPages を足りる数に)。
        // 集めて書く段(RecordGather)も区画の欄へ書く(6 本目。書き手 = T-1227・T-1228 はまだ無い)。
        // 保存量の配り手の欄は粗くする余りを世界の帳簿の列へ(CPU と同じ列・同じ段。7 本目)。
        // 相の層の配り手の欄(セルを読む)は頁を持つ親の細かく/粗くでセルを読んで配る(CPU と同じ式・同じ頁。T-1231・ADR-0537)
        uint32_t fieldPages = 0;
        uint32_t fieldValues = 0;  // 載せる欄の値の数の和の上限(0 = state_field の SF_MAX_COMPONENTS)

        // 作ったルート署名・パイプライン・Work Graph のプログラムを使い回す置き場(T-0427。無ければ毎回作る)。同じデバイスで
        // 何度も作る所(試験の場面ごと)用。使い回すのはコンパイルの結果だけで、裏のメモリとバッファはこの GpuMultires が持つ。
        // 作る時に使うだけで覚えない
        gpu::PipelineCache* pipelineCache = nullptr;
    };

    class GpuMultiresImplicit;
    using GpuMultiresImplicitLimits = MultiresImplicitLimits;  // 陰解法の系の大きさの上限(VRAM に先に取る。T-0178)

    class GpuMultires {
    public:
        GpuMultires(GpuMultires&& other) noexcept;
        GpuMultires& operator=(GpuMultires&& other) noexcept;
        GpuMultires(const GpuMultires&) = delete;
        GpuMultires& operator=(const GpuMultires&) = delete;
        ~GpuMultires();

        [[nodiscard]] static std::expected<GpuMultires, std::string> Create(ID3D12Device5* device,
                                                                            const BakedReactionTable& table,
                                                                            const MultiresCapacity& capacity,
                                                                            const GpuMultiresOptions& options = {});

        // CPU の木(状態・索引・取り合いの印)を GPU へ写す。大きさは Create と同じでなければならない。世界の端(nest.edges)が前に写したものと
        // 違えば表の語(t2)を作り直す(前の表の語は次の RecordUpload まで持つ。写しの元を毎回書き換えるのと同じく、前のリストが GPU で
        // 終わってから呼ぶ約束)。nest.refineCells が物質の表を持てば(EnableRefineCellPlacement)、細かくする段は寄せるセルの中身を
        // 置かれ方で配る(CPU の ProcessRequests と同じ。T-1188。GPU は自分の表 t0 の相の印を読む)
        [[nodiscard]] bool RecordUpload(ID3D12GraphicsCommandList10* list, const MultiresNest& nest);

        // --- 世界の木(multires_nest.h の SubmitRequests・ProcessRequests と同じ結果)---
        // 要求の一覧を写す(一覧が空の時に。1 本のリストで REQUEST_UPLOAD_SLOTS 回まで)
        [[nodiscard]] bool RecordRequests(ID3D12GraphicsCommandList10* list,
                                          std::span<const multires::MrRequest> requests);
        // 要求の一覧を呼ぶ側の写しの元から写す(T-1557。1 本のリストに数刻みを積み、写しの元を枠ごとに分ける呼び手 = GpuWorld 用)。
        // upload の countOffset に要求の数(uint32)、requestsOffset から count 個の MrRequest を、呼ぶ側が書いておく
        void RecordRequestsFrom(ID3D12GraphicsCommandList10* list, ID3D12Resource* upload, uint64_t countOffset,
                                uint64_t requestsOffset, uint32_t count);
        // 静かで一様になった頁を枠の順に畳む(FoldQuietPages と同じ。RecordQuietRequests の前。tick はこれから処理する刻み。T-0103)
        void RecordFoldPages(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint64_t tick);
        // 許容差つき(FoldQuietPages の許容差つきと同じ。ちょうど静かになった端数の枠を帳簿へ移して返し、ほぼ同じ頁も平均で畳む。T-0112)
        void RecordFoldPages(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint64_t tick,
                             const multires::MrFoldTolerance& tolerance);
        // 静かな本物の葉を粗くする要求を一覧の後ろに足す(SubmitQuietCoarsenRequests と同じ。RecordRequests の後・
        // RecordProcessRequests の前。tick はこれから処理する刻み。T-0101)。粗くするのは子のセル 2×2×2 の組ごとの差が
        // 許容差の中の葉だけ(TreeQuietCheck。D-430・T-0113)。許容差を渡さない版は完全に同じ時だけ
        void RecordQuietRequests(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint64_t tick);
        void RecordQuietRequests(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint64_t tick,
                                 const multires::MrFoldTolerance& tolerance);
        void RecordProcessRequests(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);
        // 頁を配る段(TreeExpand)だけ(計測用。刻む段が印を付けていなければ何も配らない。T-0102)
        void RecordExpandPass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);

        // --- 観察の枠(multires_nest.h の同じ名前の関数と同じ結果)---
        void RecordRefineShadow(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                uint32_t parentSlot, uint32_t firstChildSlot, uint32_t levelCount,
                                const MultiresPoint& point);
        void RecordRemoveShadow(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                uint32_t firstSlot, uint32_t levelCount);
        // 全部を刻む(multires_nest.h の StepNest と同じ結果。options.conduction で熱の伝導も。T-0107。細かいレベルの小刻みも。T-0109)。
        // 反応は待ちの丸め(ADR-0018。T-0121・T-0125)
        void RecordStep(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint64_t worldSeed,
                        uint64_t tick, const MultiresStepOptions& options = {});
        // 活性のブロックだけ刻む(multires_nest.h の StepActive と同じ結果。観察の枠は全部刻む。T-0100)。
        // GpuMultiresOptions::activity で作っていなければ false。反応は待ちの丸め(T-0124。熱の伝導を入れる刻みも。T-0125)
        [[nodiscard]] bool RecordStepActive(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                            uint64_t worldSeed, uint64_t tick, const MultiresStepOptions& options = {});
        void RecordPullBack(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                            uint32_t firstShadowSlot, uint32_t levelCount);

        // --- 外のバッファとパイプライン(T-0096)---
        // u4・u5 に結ぶ外のバッファ。0 なら自分のセルのバッファを代わりに結ぶ(使わないシェーダーは読まない。ルートの引数は全部結ぶ約束)
        void SetExternalViews(D3D12_GPU_VIRTUAL_ADDRESS first, D3D12_GPU_VIRTUAL_ADDRESS second);
        // このルート署名で作った Compute のパイプラインを groupCount グループ起動する(外の定数は multires_bindings.hlsli の g_external*)
        void RecordExternalDispatch(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                    ID3D12PipelineState* pipeline, uint32_t groupCount,
                                    const std::array<uint32_t, 4>& external);
        // 同じパイプラインを u5 と外の定数だけ替えて続けて起動する(間にバリアを置かず、最後に 1 回。互いの書く所が重ならない段だけ。
        // 例: 状態の区画ごとの要約を原子的な足し算で書く段。T-1435)。u4 は SetExternalViews のまま
        struct ExternalDispatch {
            D3D12_GPU_VIRTUAL_ADDRESS second = 0;  // u5(0 なら自分のセルのバッファ)
            uint32_t groupCount = 0;
            std::array<uint32_t, 4> external{};
        };
        void RecordExternalDispatches(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                      ID3D12PipelineState* pipeline, std::span<const ExternalDispatch> dispatches);
        [[nodiscard]] ID3D12RootSignature* RootSignature() const { return m_rootSignature.Get(); }

        // --- 状態の区画の GPU の置き場(T-1435。T-0760 の一部。区画の名前は sim/multires_state.h の VisitNestState)---
        struct StateSpan {
            D3D12_GPU_VIRTUAL_ADDRESS address = 0;  // 置き場の始め(4 バイトの倍数)
            uint64_t bytes = 0;
        };
        // 区画 name の GPU の置き場(CPU の値の並びの順に 1〜2 個。セルは GPU と同じ並びの列 = DenseCellImage)。
        // GPU が CPU と同じ並びで持たない区画(種 = 活性の一覧・溢れ・登録した欄)は空。置き場は段の間 UAV のまま(読むだけの段が結ぶ)
        [[nodiscard]] std::vector<StateSpan> StateRegionSpans(std::string_view name) const;
        // 刻みの境界の状態を全部持つ置き場(RecordReadback が読むバッファと同じ: ブロック・セル・端数・数える欄・木の語・端数の空き・帳簿)。
        // GpuWorld の保存点が写す(T-1512)。活性の一覧(RecordStepActive)と外の置き場(層・欄 = HasExternalStore)は含まない(使う木は呼ぶ側が断る)
        [[nodiscard]] std::vector<StateSpan> SaveSpans() const;

        // --- 反応表の差し替え(T-0194。ADR-0047 の続き)---
        // 次に記録する段から table を使う(既定のヒープの新しい写しを作り、次の結び付けで写して結び先を替える。T-0410)。物質の一覧が変わる表なら、
        // セルの付け替えは呼ぶ側(実験室は GpuLabBox::RecordSpeciesRemap。T-0242)。返すのは前の表のバッファで、それを読んだリストが
        // GPU で終わるまで呼ぶ側が持つ。作れなければ今の表のまま空を返す
        [[nodiscard]] std::expected<std::vector<ComPtr<ID3D12Resource>>, std::string> ReplaceTable(
            const BakedReactionTable& table);
        [[nodiscard]] uint32_t BlockCapacity() const { return m_blockCapacity; }

        static constexpr uint32_t REQUEST_UPLOAD_SLOTS = 16;

        // --- 集めて書く段(T-1252 段 2 の 6 本目。ADR-0500 の 3・ADR-0532 の 8)---
        // 載せた欄 field(CPU の登録の番号。配り手の欄かこの刻みだけの欄)へ、書き手が刻みの中で作業 work(u5 に結ぶ。並びは
        // common/multires_field_pages.hlsli の「作業」= MfWorkWords(世界の枠の数, 作業のブロックの数, 値の数)。持ち主は書き手)に足した値を書く。
        // CPU の GatherNestField と同じ順: 作業のある一様な枠を頁に広げ(TreeExpand・一様の値で埋める)、欄の頁を枠の順に取り
        // (k 番目 = 空きの上から k 番目。頁の予算・容量が尽きた枠は書かずに作業に残す)、足して作業を 0 に、書いた枠をつつく(この刻みの種)。
        // 刻みの段の後・木の段の前に呼ぶ。報告は RecordReadback の後に ReadGatherReport(field)。
        // 載せていない欄・区画を持たない GPU・溢れを使う世界(一様の値の溢れを埋める段がまだ)は false
        [[nodiscard]] bool RecordGather(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                        uint32_t field, D3D12_GPU_VIRTUAL_ADDRESS work);
        // 最後の RecordGather の報告(RecordReadback の時の値。CPU の NestGatherReport と同じ数)
        [[nodiscard]] std::optional<NestGatherReport> ReadGatherReport(uint32_t field) const;

        // --- 読み戻し ---
        void RecordReadback(ID3D12GraphicsCommandList10* list);
        [[nodiscard]] bool Read(MultiresNest& nest) const;

        // 次の刻みの活性の種(RecordReadback の時の一覧。枠の順・重なりなし)と、一覧が一杯で落とした数
        struct ActivitySeeds {
            std::vector<uint32_t> slots;
            uint32_t dropped = 0;
        };
        [[nodiscard]] std::optional<ActivitySeeds> ReadSeeds() const;
        // 層の頁が尽きて断った細かくする要求・取れなかった影の段の数(RecordReadback の時の値。層を持たない世界は 0。T-1240)
        [[nodiscard]] std::optional<uint32_t> ReadLayerShortage() const;

        // 溢れの塊の置き場の使い方(RecordReadback の時。溢れを使う世界だけ。試験用。T-0347)。
        // 端数の枠は今の面の溢れに要る塊だけを持つ(fractionChunks == fractionNeeded)・塊は置き場から漏れない(空き + 頁 + 端数の枠 + 一様の値 = 全部)
        struct WideChunkUse {
            uint32_t capacity = 0;
            uint32_t freeChunks = 0;
            uint32_t pageChunks = 0;      // 頁の両面が持つ塊
            uint32_t fractionChunks = 0;  // 端数の枠の両面が持つ塊
            uint32_t uniformChunks = 0;   // 一様の値の溢れの両面が持つ塊(T-0312)
            uint32_t fractionNeeded = 0;  // 端数の枠の今の面の溢れに要る塊(MrWideChunksFor)の和
        };
        [[nodiscard]] std::optional<WideChunkUse> ReadWideChunkUse() const;

        // --- 計測: index 番目のタイムスタンプを打つ。RecordReadback が打った分を写し、ReadTimestamps で読む ---
        void RecordTimestamp(ID3D12GraphicsCommandList10* list, uint32_t index);
        [[nodiscard]] std::vector<uint64_t> ReadTimestamps(uint32_t count) const;

        // --- 段ごとの時間(T-0273。試験の計測だけ): 有効なら RecordStep が初めに 0 番、段(Dispatch とバリア)の後ごとに 1, 2, … 番の
        //     タイムスタンプを打つ(MAX_TIMESTAMPS まで。打った数は StageTimestampCount)。RecordProcessRequests は 0 番を打たず、
        //     段の後ごとに打つ(解決・確定・割り当て・隣の写し・溢れの塊・Work Graph の細かくする / 粗くする・解放・索引 × 2。T-1305)---
        void SetStageTimestamps(bool enabled) { m_stageTimestamps = enabled; }
        // RecordProcessRequests だけを測る時に、次の段の番号を 0 に戻す(RecordStep は自分で戻す。T-1305)
        void ResetStageTimestamps() { m_stageStamp = 0; }
        [[nodiscard]] uint32_t StageTimestampCount() const { return m_stageStamp; }

        [[nodiscard]] uint64_t GraphBackingMemoryBytes() const {
            return m_graphs[m_activeGraph].graph->BackingMemoryBytes();
        }

        // 計測(T-0248): 世界のバッファ(Work Graph の作業場を除く)の VRAM のバイト数と、そのうちの溢れの領域
        [[nodiscard]] uint64_t BufferBytes() const;
        [[nodiscard]] uint64_t OverflowBytes() const;
        // 層の置き場のバイト数(層の頁を持たなければ 0。T-1221)
        [[nodiscard]] uint64_t LayerBytes() const;
        [[nodiscard]] uint32_t LayerStoreWords() const;  // 層の置き場の語の数(一様の枠の層まで。T-1240)
        // u4 の外の置き場(層の置き場 + 欄の区画。T-1252)を持つか・欄の区画の始まりの語・置き場の語の数
        [[nodiscard]] bool HasExternalStore() const { return m_layerCapacity > 0 || m_fieldPages > 0; }
        [[nodiscard]] uint32_t FieldRegionStart() const;
        [[nodiscard]] uint32_t ExternalStoreWords() const;

        // 伝導の段を Work Graph で投げるか(計測で切り替える。conductionGraph で作っていなければ true にできず false を返す)
        [[nodiscard]] bool UseConductionGraph(bool use);

        // --- 細かいレベルの熱の陰解法(MultiresStepOptions::implicitConduction。T-0132)---
        // 陰解法の段(系を作る・多重格子・解く・変化を足す)を上限の大きさで作る。implicitConduction の刻みの前に 1 回
        [[nodiscard]] std::expected<void, std::string> EnableImplicitConduction(
            ID3D12Device5* device, const GpuMultiresImplicitLimits& limits);
        // 計測用: 陰解法の段の境にタイムスタンプを打つ(GpuMultiresImplicit::StampPhases)
        void StampImplicitPhases(bool stamp);
        // 試験用: 陰解法を前の刻みによらず一番安い積み方で積む(GpuMultiresImplicit::ForceCheapest。T-0179)
        void ForceImplicitCheapest(bool force);
        // 陰解法の段(無ければ nullptr。最後に読み戻せた刻みの数を読む用)
        [[nodiscard]] const GpuMultiresImplicit* ImplicitConduction() const { return m_implicit.get(); }

    private:
        // multires_bindings.hlsli の RootConstants と同じ並び
        struct RootConstants {
            uint32_t seedLow = 0;
            uint32_t seedHigh = 0;
            uint32_t tickLow = 0;
            uint32_t tickHigh = 0;
            std::array<uint32_t, 6> point{};  // x・y・z の下位と上位
            int32_t pointLevel = 0;
            uint32_t blockCount = 0;
            std::array<uint32_t, 4> external{};  // 外のパイプラインの定数(T-0096)

            // --- 木の管理(T-0018)---
            int32_t rootLevel = 0;
            uint32_t worldBlocks = 0;
            uint32_t indexEntries = 0;
            uint32_t ledgerColumns = 0;
            uint32_t graphInputLow = 0;
            uint32_t graphInputHigh = 0;
            uint32_t graphEntries =
                0;  // 下位 16bit = RefineNode、上位 16bit = CoarsenRequestNode(使っているプログラムの番号)

            // --- 刻み(T-0107)---
            uint32_t stepFlags = 0;  // STEP_FLAG_*(multires_bindings.hlsli の MR_STEP_*)

            // --- 頁を畳む(T-0112)---
            uint32_t foldTolerance = 0;  // MrPackFoldTolerance(0 = 完全に同じ)

            // --- 成分の二段(T-0176。溢れを使う変種だけが読む)---
            uint32_t overflowBase = 0;  // u6 の溢れの領域の始まり(語)
        };

        // バッファの並び(u0〜u3、u6〜u12。multires_bindings.hlsli)
        enum Buffer : uint8_t {
            BufferBlocks,
            BufferCells,
            BufferFractions,
            BufferCounters,
            BufferTreeWords,  // [世界の枠の空き][取り合いの印][索引][世界の頁の空き](T-0107 でまとめた)
            BufferFreeFractions,
            BufferLedger,
            BufferRequests,
            BufferStates,
            BufferConduction,  // 伝導の作業場(T-0107)
            BufferGraphInput,
            BufferCount
        };

        static constexpr uint32_t TABLE_COUNT = 4;  // 物質・規則・表の語(索引 + 相の表 + 世界の端。T-0766)・速度
        static constexpr uint32_t TABLE_WORDS = 2;  // t2
        static constexpr uint32_t ACTIVITY_LISTS = 2;
        static constexpr uint32_t TREE_PASS_COUNT = 12;
        static constexpr uint32_t CONDUCT_PASS_COUNT = 6;
        static constexpr uint32_t MAX_TIMESTAMPS = 16;

        GpuMultires() = default;

        [[nodiscard]] std::expected<void, std::string> CreatePipelines(ID3D12Device5* device,
                                                                       const GpuMultiresOptions& options);
        [[nodiscard]] std::expected<void, std::string> CreateBuffers(ID3D12Device5* device,
                                                                     const BakedReactionTable& table);
        // 表の語を edges で作り直す(違わなければ何もしない。作れなければ false)
        [[nodiscard]] bool UpdateTableWords(const MultiresWorldEdges& edges);
        void BindRoot(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) const;
        void SetGraphProgram(ID3D12GraphicsCommandList10* list);
        void SetActivityProgram(ID3D12GraphicsCommandList10* list);
        void DispatchGraph(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint32_t entry,
                           const void* record, uint32_t recordBytes);
        void RecordTreePass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint32_t pass,
                            uint32_t groupCount);
        [[nodiscard]] std::array<uint64_t, BufferCount> BufferSizes() const;
        [[nodiscard]] uint64_t PageCount() const;
        [[nodiscard]] uint64_t ConductRecordsOffset() const;
        [[nodiscard]] std::vector<std::byte> MakeGraphInputImage() const;
        void RecordExpandPages(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);
        // 待ちの丸め(T-0121): 起こす段(extraFlags に STEP_FLAG_WAKE_SEEDS なら種の一覧〔m_activityWrite〕に足す)・全部を刻む
        void RecordWake(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint32_t extraFlags);
        void RecordStepWait(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);
        void RecordConductPass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint32_t pass,
                               uint32_t groupCount);
        void RecordConduction(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                              const MultiresStepOptions& options, uint32_t wakeList);
        void RecordConductSubstep(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                  const MultiresStepOptions& options);
        void RecordSubstepEnd(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                              uint32_t wakeList);
        void RecordConductStage(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint32_t pass);
        void RecordImplicitConduction(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                      const MultiresStepOptions& options);
        [[nodiscard]] std::expected<void, std::string> CreateConductionGraph(ID3D12Device5* device,
                                                                             gpu::PipelineCache* cache);
        [[nodiscard]] std::vector<std::byte> MakeTreeWordsImage(const MultiresNest& nest) const;
        // 成分の二段(T-0176): u6 の溢れの領域の始まり(語)・CPU の溢れを写せるか・写す像・読み戻した像から CPU の溢れを作る
        [[nodiscard]] uint32_t OverflowBaseWord() const;
        [[nodiscard]] bool OverflowFits(const MultiresNest& nest) const;
        void AppendOverflowImage(const MultiresNest& nest, std::vector<uint32_t>& words) const;
        void ReadOverflow(std::span<const uint32_t> words, MultiresNest& nest) const;
        // 溢れの領域の並び(C++ の数え方: 頁 → 端数の枠 → 一様の値〔世界の枠〕。T-0312)の area 番目の見出しの先頭(u6 の語)
        [[nodiscard]] uint32_t OverflowAreaCount() const;
        [[nodiscard]] uint32_t OverflowHeaderWord(uint32_t base, uint32_t area) const;
        // 刻みの段の後: 塊が足りなかった頁に塊を配り、同じ刻みのうちに刻み直す(T-0236)
        void RecordWideRetry(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);
        // 要求の処理・畳むの後: 端数の枠が要らない塊を置き場へ返す(溢れを使う世界だけ。T-0347)
        void RecordWideTrim(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);
        void RecordWideDeferred(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);
        void RecordWideBig(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);
        void StampStage(ID3D12GraphicsCommandList10* list);
        // 層を合わせる段(T-1221。層の頁を持たなければ何もしない): u4 に層の置き場を結び、層の頁のセルの層を付け替える。
        // afterStep(刻みの段の後)で、層を使う世界で反応が粒を生む表なら、刻む前の写しと比べて生まれた粒を層に足す段(T-1323)
        void RecordLayerReconcile(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                  bool afterStep = false);
        // 刻む前のセルを写す(層を使う世界で反応が粒を生む表だけ。T-1323)
        void RecordGrainSnapshot(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);
        // 刻む前のセルの写し(u1 と同じ大きさ。溢れを使う世界は後ろに溢れの領域。T-1340)を、要る世界で初めて写す時に作る
        [[nodiscard]] bool EnsureGrainSnapshot();
        // 刻む前の写しの溢れの領域(溢れを使う世界だけ。T-1340): 語の数・写すグループの数・u5 と外の定数を結ぶ
        [[nodiscard]] uint32_t GrainTailWords() const;
        [[nodiscard]] uint32_t GrainTailGroups() const;
        void BindGrainSnapshot();

        // 層を使う世界の粒の印のある物質を、表の規則が生むか(生むなら生まれた粒を層に足す段を通す。T-1322・T-1323)
        [[nodiscard]] bool ProducesGrain(const MultiresNest& nest) const;

        // 外のバッファの口(u4・u5)と定数の結び先(T-1240: 木の段の間は u4 に層の置き場を結ぶ)
        struct ExternalBinding {
            std::array<D3D12_GPU_VIRTUAL_ADDRESS, 2> views{};
            std::array<uint32_t, 4> constants{};
        };
        [[nodiscard]] ExternalBinding BindLayers();
        void RestoreExternal(const ExternalBinding& saved);
        [[nodiscard]] uint64_t ActivityBytes() const;
        [[nodiscard]] std::vector<std::byte> MakeActivityList(uint32_t list, std::span<const uint32_t> slots) const;
        void SetTick(uint64_t worldSeed, uint64_t tick);

        // --- 大きさ ---
        MultiresCapacity m_capacity;
        uint32_t m_blockCapacity = 0;  // 世界の枠 + 観察の枠

        // --- パイプライン ---
        ComPtr<ID3D12RootSignature> m_rootSignature;
        // --- 待ちの丸め(T-0121)---
        ComPtr<ID3D12PipelineState> m_wakePipeline;              // 起こす段: 見出しを全部なめる
        ComPtr<ID3D12PipelineState> m_stepWaitPipeline;          // 全部の枠を刻む(1 グループ = 1 枠)
        ComPtr<ID3D12PipelineState> m_stepExpandedWaitPipeline;  // 頁に広げたブロックを埋めて刻む
        // --- 成分の二段(T-0176。GpuMultiresOptions::wideCells の時だけ作る)---
        bool m_wideCells = false;
        ComPtr<ID3D12PipelineState> m_stepWideWaitPipeline;
        ComPtr<ID3D12PipelineState> m_stepWideExpandedWaitPipeline;
        // 伝導の段の溢れを使う変種(T-0211)
        std::array<ComPtr<ID3D12PipelineState>, CONDUCT_PASS_COUNT> m_conductWidePipelines;
        // 塊が足りなかった頁に塊を配る・刻み直す(T-0236)
        ComPtr<ID3D12PipelineState> m_wideAllocatePipeline;
        ComPtr<ID3D12PipelineState> m_wideRetryPipeline;
        ComPtr<ID3D12PipelineState> m_wideDeferredPipeline;
        ComPtr<ID3D12PipelineState> m_wideBigPipeline;          // 速い形に入らないセルを作業場の形で刻む(T-0362)
        ComPtr<ID3D12PipelineState> m_treeWideReservePipeline;  // 細かくする子の頁に溢れの塊を付ける(T-0237)
        ComPtr<ID3D12PipelineState> m_treeWideTrimPipeline;     // 端数の枠が要らない塊を返す(T-0347)
        ComPtr<ID3D12PipelineState>
            m_treeRefineHaloPipeline;  // 置かれ方の世界の隣の写し(溢れを使わない世界だけ。T-1189)
        uint32_t m_wideChunks = 0;     // 溢れの塊の置き場の塊の数
        uint32_t m_spaceSpecies =
            0;  // 作業場の 1 セルの成分の上限(表の物質の数。速い形に収まる表なら 0 = 作業場なし。T-0362)
        uint32_t m_spaceGroups = 0;  // 作業場の段のグループの数(T-0380。作業場なしなら 0)
        std::array<ComPtr<ID3D12PipelineState>, TREE_PASS_COUNT> m_treePipelines;
        std::array<ComPtr<ID3D12PipelineState>, CONDUCT_PASS_COUNT> m_conductPipelines;  // 熱の伝導の段(T-0107)
        std::unique_ptr<gpu::WorkGraph> m_conductGraph;  // 伝導の段の Work Graph 版(無ければ Compute だけ)
        bool m_conductGraphInitialized = false;
        bool m_useConductGraph = false;
        std::array<uint32_t, 4> m_conductEntries = {UINT32_MAX, UINT32_MAX, UINT32_MAX,
                                                    UINT32_MAX};  // 埋める・流れ・足す・小刻みの終わり

        // --- 木を変える Work Graph(multires_graph.hlsl)。置かれ方の世界は別のプログラム(T-1188・ADR-0499)---
        struct GraphProgram {
            std::unique_ptr<gpu::WorkGraph> graph;  // 置かれ方の変種は溢れを使う世界では作らない(空)
            bool initialized = false;
            std::array<uint32_t, 4> entries{};  // 細かくする・粗くする要求・引き戻す・影を捨てる
        };

        enum GraphKind : uint8_t {
            GraphPlain,  // multires_graph か multires_graph_wide(セルの中身は SAME で写す)
            GraphPlace,  // multires_graph_place(寄せるセルの中身を置かれ方で配る)
            GraphKindCount,
        };

        std::array<GraphProgram, GraphKindCount> m_graphs;
        GraphKind m_activeGraph = GraphPlain;             // RecordUpload が世界の木で選ぶ
        std::unique_ptr<gpu::WorkGraph> m_activityGraph;  // 無ければ活性を使わない
        bool m_activityGraphInitialized = false;
        std::array<uint32_t, 3> m_activityEntries = {UINT32_MAX, UINT32_MAX,
                                                     UINT32_MAX};  // 活性の種・観察の枠を刻む・頁に広げて刻む
        RootConstants m_constants;

        // --- バッファ(既定のヒープ・アップロード・読み戻し。並びは Buffer の順)---
        std::array<ComPtr<ID3D12Resource>, BufferCount> m_buffers;
        std::array<ComPtr<ID3D12Resource>, BufferCount> m_uploads;
        std::array<ComPtr<ID3D12Resource>, BufferCount> m_readbacks;
        ComPtr<ID3D12Resource> m_requestUpload;  // REQUEST_UPLOAD_SLOTS × (要求の数 + 一覧)
        uint32_t m_requestUploadCursor = 0;
        // 反応の表(t0〜t3)。既定のヒープの写しで、作った・替えた後の最初の BindRoot が写す(T-0410。BindRoot は const なので mutable)
        std::array<gpu::ResidentBuffer, TABLE_COUNT> m_tables;
        mutable std::array<bool, TABLE_COUNT> m_tablesPending{};
        // 表の語(t2)の元: 反応の索引・相の表(表から)と世界の端(RecordUpload の nest.edges から)。今の語と、作り直して外した前の表の語
        std::vector<uint32_t> m_ruleIndex;
        std::vector<multires::CvSpeciesPhase> m_phases;
        MultiresWorldEdges m_edges;
        std::vector<uint32_t> m_tableWords;
        std::vector<ComPtr<ID3D12Resource>> m_retiredTables;
        std::array<D3D12_GPU_VIRTUAL_ADDRESS, 2> m_externalViews{};  // u4・u5(0 なら代わりにセル)

        // --- 活性の種の一覧(T-0100。MR_ACTIVITY_*)---
        std::array<ComPtr<ID3D12Resource>, ACTIVITY_LISTS> m_activity;
        ComPtr<ID3D12Resource> m_activityUpload;    // 最初の一覧 + 空の一覧 2 本
        ComPtr<ID3D12Resource> m_activityReadback;  // 次の刻みの種の一覧
        uint32_t m_activityCurrent = 0;             // この刻みの種の一覧
        uint32_t m_activityWrite = 0;               // u13 に結ぶ一覧

        // --- 細かいレベルの熱の陰解法(T-0132。EnableImplicitConduction で作る)---
        std::unique_ptr<GpuMultiresImplicit> m_implicit;

        // --- セルの成分ごとの層の量(T-1221。GpuMultiresOptions::layerPages。並びは common/multires_layers.hlsli)---
        uint32_t m_layerCapacity = 0;            // 層の頁の数(0 = 層を持たない)
        std::vector<uint8_t> m_producedSpecies;  // [物質] 表の規則の生成物なら 1(層を使う世界の断り。T-1322)
        uint32_t m_layerUsed = 0;                // 写した時に使った層の頁の数(0 なら層を合わせる段を投げない)
        ComPtr<ID3D12PipelineState> m_layerPipeline;
        // 層を使う世界で反応が粒を生む表(T-1323): 刻む前のセルの写し(u5)・写す段・生まれた粒を層に足す段
        bool m_grainBorn = false;
        ComPtr<ID3D12Resource> m_grainBefore;
        ComPtr<ID3D12PipelineState> m_grainSnapshotPipeline;
        ComPtr<ID3D12PipelineState> m_grainReconcilePipeline;

        // u4 の外の置き場(層の置き場 + 欄の区画。層か欄を持つ世界だけ)
        ComPtr<ID3D12Resource> m_layerBuffer;
        ComPtr<ID3D12Resource> m_layerUpload;
        ComPtr<ID3D12Resource> m_layerReadback;

        // --- 配り手の欄・この刻みだけの欄の区画(T-1252 段 2。GpuMultiresOptions::fieldPages)---
        uint32_t m_fieldPages = 0;              // 欄ごとの欄の頁の数(0 = 持たない)
        uint32_t m_fieldValues = 0;             // 載せる欄の値の数の和の上限
        uint32_t m_fieldCount = 0;              // 写した時に載せた欄の数(g_external3)
        std::vector<uint32_t> m_carriedFields;  // 区画の欄の順 → CPU の登録の番号(写した時)
        // 集めて書く段(区画を持ち、溢れを使わない世界だけ): 印・埋める・頁を取る・書く(multires_field_gather_tree.hlsl)
        std::array<ComPtr<ID3D12PipelineState>, 4> m_gatherPipelines;
        [[nodiscard]] std::optional<uint32_t> CarriedEntry(uint32_t field) const;
        void RecordGatherPass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint32_t pass,
                              uint32_t groupCount);

        // --- 計測 ---
        ComPtr<ID3D12QueryHeap> m_timestamps;
        ComPtr<ID3D12Resource> m_timestampReadback;
        uint32_t m_timestampCount = 0;
        bool m_stageTimestamps = false;
        uint32_t m_stageStamp = 0;
    };

}  // namespace bicameral::sim
