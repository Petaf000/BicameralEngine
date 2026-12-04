// gpu_multires.cpp — 多重解像度の木の GPU 版(gpu_multires.h)。
// 要求の処理は Compute の段(multires_tree.hlsl)と Work Graph(細かくする鎖の再帰・粗くする要求)、影を作る・引き戻すは Work Graph の再帰
// (1 レベル = 1 グループ)、刻むのは Compute(待ちの丸め。1 グループ = 1 枠)か、活性だけなら Work Graph(1 ブロック = 1 グループ。T-0100)。
// 一様なブロック(T-0102)は刻む段が頁に広げる印を付け、TreeExpand が枠の順に頁を配り、StepExpandedWaitPass / ExpandStepNode が埋めて刻む。
// 静かで一様になった頁は、要求の処理の前に TreeFoldCheck が調べ TreeFold が枠の順に畳む(T-0103)。
// 熱の伝導(T-0107)は Compute の段(multires_conduct.hlsl)を刻みの中で順に投げる(RecordConduction)。細かいレベルの小刻み(T-0109)は
// 小刻みごとに段を積み、小刻みの終わりに変わったブロックの隣を活性のグラフで起こす。
// 結び付けは shaders/sim/multires_bindings.hlsli と同じ順(u0 見出し・u1 セル・u2 端数・u3 数える欄・u4 u5 外のバッファ・
// u6〜u10 木の管理・u11 伝導の作業場・u12 GPU の入力・u13 書き足す活性の一覧、b0、デバッグのリング、t0〜t3 表。
// t2 は表の語 = 反応の索引 + セルの見立ての相の表 + 世界の端と外の柱〔common/multires_table_words.hlsli。T-0766・T-0773〕)。
// ルート署名は 64 / 64 語(UAV 14 × 2・定数 26・リング 2・表 4 × 2。T-0107 で uint32 の表を u6 にまとめて空けた。最後の 1 語は
// 成分の二段の溢れの始まり〔T-0176〕。溢れは新しい UAV を足さず u6 の後ろに置く)。
#include "sim/gpu_multires.h"

#include <limits>
#include <utility>

#include "common/multires_activity.hlsli"
#include "common/multires_field_pages.hlsli"
#include "common/multires_layers.hlsli"
#include "common/multires_table_words.hlsli"
#include "common/multires_wide.hlsli"

#include "core/log.h"
#include "gpu/creation_timer.h"
#include "gpu/resources.h"
#include "sim/cell_view.h"
#include "sim/gpu_multires_fields.h"
#include "sim/gpu_multires_implicit.h"
#include "sim/gpu_multires_layers.h"

using namespace bicameral::multires;
using namespace bicameral::reaction;

namespace bicameral::sim {

    namespace {

        constexpr uint32_t ROOT_CONSTANT_COUNT = 26;
        constexpr uint32_t EXTERNAL_VIEW_FIRST = 4;  // u4・u5
        constexpr uint32_t UAV_COUNT = 14;           // u0〜u13
        constexpr uint32_t ACTIVITY_VIEW = 13;       // u13
        constexpr gpu::RootSignatureLayout ROOT_LAYOUT{
            .uavCount = UAV_COUNT, .rootConstantCount = ROOT_CONSTANT_COUNT, .debugRing = true, .srvCount = 4};
        constexpr uint32_t TREE_THREADS = 64;  // multires_tree.hlsl の TREE_THREADS
        // 刻む前の写しの溢れの領域を写すグループ 1 つの語(multires_layers.hlsl の GRAIN_THREADS × GRAIN_TAIL_WORDS_PER_THREAD。T-1340)
        constexpr uint32_t GRAIN_TAIL_GROUP_WORDS = 64 * 16;
        static_assert(sizeof(RxCell) ==
                      112);  // multires_layers.hlsl の GRAIN_CELL_BYTES(写しを生のバッファで読む。T-1340)

        enum Entry : uint8_t {
            EntryRefine,
            EntryCoarsenRequest,
            EntryPullBack,
            EntryRemoveShadow,
        };

        // multires_activity_graph.hlsl の入口
        enum ActivityEntry : uint8_t { ActivityEntrySeed, ActivityEntryObserver, ActivityEntryExpand };

        // multires_tree.hlsl の段(呼ぶ順)
        enum TreePass : uint8_t {
            PassResolve,
            PassSettle,
            PassAllocate,
            PassRelease,
            PassClearIndex,
            PassFillIndex,
            PassQuiet,       // 静かな葉を粗くする要求(要求の処理の前。T-0101)
            PassExpand,      // 一様で反応が進むブロックに頁を配る(刻んだ後。T-0102)
            PassFoldCheck,   // 静かで一様になった頁を調べる(要求の処理の前。T-0103)
            PassFold,        // 調べた頁を枠の順に畳む(T-0103)
            PassFractions,   // 伝導の端数の枠を枠の順に配る(頁を配った後。T-0107)
            PassQuietCheck,  // 静かな葉を粗くできるか調べる(PassQuiet の前。T-0113)
        };
        constexpr std::array<const char*, 12> TREE_SHADERS = {
            "sim/multires_tree_resolve.cso", "sim/multires_tree_settle.cso",      "sim/multires_tree_allocate.cso",
            "sim/multires_tree_release.cso", "sim/multires_tree_clear_index.cso", "sim/multires_tree_fill_index.cso",
            "sim/multires_tree_quiet.cso",   "sim/multires_tree_expand.cso",      "sim/multires_tree_fold_check.cso",
            "sim/multires_tree_fold.cso",    "sim/multires_tree_fractions.cso",   "sim/multires_tree_quiet_check.cso"};

        // multires_conduct.hlsl の段(呼ぶ順。T-0107)
        enum ConductPass : uint8_t {
            ConductPassBegin,
            ConductPassMark,
            ConductPassPrepare,
            ConductPassFlows,
            ConductPassApply,
            ConductPassEnd,  // 小刻みの終わり(T-0109)
        };
        constexpr std::array<const char*, 6> CONDUCT_SHADERS = {
            "sim/multires_conduct_begin.cso", "sim/multires_conduct_mark.cso",  "sim/multires_conduct_prepare.cso",
            "sim/multires_conduct_flows.cso", "sim/multires_conduct_apply.cso", "sim/multires_conduct_end.cso"};
        // 溢れを使う世界の変種(MR_WIDE_CELLS。T-0211)
        constexpr std::array<const char*, 6> CONDUCT_WIDE_SHADERS = {
            "sim/multires_wide_conduct_begin.cso",   "sim/multires_wide_conduct_mark.cso",
            "sim/multires_wide_conduct_prepare.cso", "sim/multires_wide_conduct_flows.cso",
            "sim/multires_wide_conduct_apply.cso",   "sim/multires_wide_conduct_end.cso"};

        // ルート定数の stepFlags(multires_bindings.hlsli の MR_STEP_*)
        constexpr uint32_t STEP_FLAG_CONDUCTION = 1;
        constexpr uint32_t STEP_FLAG_LISTED = 2;
        constexpr uint32_t STEP_FLAG_SUBSTEP_WAKE = 4;   // 小刻みの終わりに起こす(T-0109)
        constexpr uint32_t STEP_FLAG_WAKE_SEEDS = 16;    // 起こす段が種の一覧に足す(活性の刻みの待ちの丸め。T-0124)
        constexpr uint32_t STEP_FLAG_IMPLICIT = 8;       // 細かいレベルの熱の陰解法(T-0132)
        constexpr uint32_t STEP_IMPLICIT_GAP_SHIFT = 5;  // implicitMaxGap − 1(3bit)
        constexpr uint32_t MAX_GPU_IMPLICIT_GAP = 8;
        constexpr uint32_t STEP_FLAG_BITS = 0xFF;
        constexpr uint32_t STEP_SUBSTEP_SHIFT = 8;
        constexpr uint32_t STEP_GAP_SHIFT = 14;
        constexpr uint32_t STEP_BASE_SHIFT = 16;

        // 起こす段(multires_step.hlsl の WakeDue)の 1 グループのスレッドの数
        constexpr uint32_t WAKE_THREADS = 64;

        // 陰解法の印(T-0132。multires_bindings.hlsli の MR_STEP_IMPLICIT)。陰解法の刻みは小刻みに分けない(CPU の StepConduction と同じ約束)。
        // implicitMaxGap は 3bit に詰めるので 1〜8 だけ(0 なら陰解法のセルが無いので印を付けない。9 以上は CPU と合わない)
        uint32_t ImplicitFlags(const MultiresStepOptions& options) {
            if (!options.implicitConduction || options.implicitMaxGap == 0)
                return 0;

            FX_ASSERT(options.maxSubcycleGap == 0);
            FX_ASSERT(options.implicitMaxGap <= MAX_GPU_IMPLICIT_GAP);
            const uint32_t gap = std::min(options.implicitMaxGap, MAX_GPU_IMPLICIT_GAP);

            return STEP_FLAG_IMPLICIT | ((gap - 1) << STEP_IMPLICIT_GAP_SHIFT);
        }

        // stepFlags に小刻みの番号・maxSubcycleGap・subcycleBaseLevel(符号付き 16bit)を詰める(T-0109。multires_bindings.hlsli の
        // MR_STEP_*_SHIFT。ルート署名の語が残り少ないので定数を足さない)
        uint32_t SubcycleFlags(uint32_t flags, const MultiresStepOptions& options, uint32_t substep) {
            FX_ASSERT(options.maxSubcycleGap <= MULTIRES_MAX_SUBCYCLE_GAP);
            FX_ASSERT(options.subcycleBaseLevel >= std::numeric_limits<int16_t>::min() &&
                      options.subcycleBaseLevel <= std::numeric_limits<int16_t>::max());
            const auto base = static_cast<uint16_t>(static_cast<int16_t>(options.subcycleBaseLevel));

            return (flags & STEP_FLAG_BITS) | ImplicitFlags(options) | (substep << STEP_SUBSTEP_SHIFT) |
                   (options.maxSubcycleGap << STEP_GAP_SHIFT) | (uint32_t{base} << STEP_BASE_SHIFT);
        }

        // 伝導の作業場(multires_bindings.hlsli の CONDUCT_MARK_WORDS・CONDUCT_DELTA_BYTES)
        constexpr uint64_t CONDUCT_MARK_BYTES = 16 * sizeof(uint32_t);
        constexpr uint64_t CONDUCT_DELTA_BYTES = 16;

        // Work Graph の GPU の入力(multires_bindings.hlsli の MR_GRAPH_INPUT_*)。見出しは D3D12_NODE_GPU_INPUT そのもの
        constexpr uint32_t GRAPH_INPUT_REFINE_HEADER = 0;
        constexpr uint32_t GRAPH_INPUT_COARSEN_HEADER = 32;
        constexpr uint32_t REFINE_RECORD_BYTES = 24;
        constexpr uint32_t GRAPH_INPUT_BYTES = 64 + ((REFINE_RECORD_BYTES + 4) * (MR_MAX_REQUESTS + 1));
        constexpr uint32_t GRAPH_INPUT_EXPAND_HEADER = (GRAPH_INPUT_BYTES + 15) & ~15u;  // 頁に広げて刻む一覧(T-0102)
        // 伝導の一覧の見出し 4 つ(埋める・流れ・足す・小刻みの終わり。同じレコード。T-0107・T-0109。ConductPassPrepare からの順)
        constexpr std::array<uint32_t, 4> GRAPH_INPUT_CONDUCT_HEADERS = {
            GRAPH_INPUT_EXPAND_HEADER + 32, GRAPH_INPUT_EXPAND_HEADER + 64, GRAPH_INPUT_EXPAND_HEADER + 96,
            GRAPH_INPUT_EXPAND_HEADER + 128};
        constexpr uint32_t GRAPH_INPUT_EXPAND_RECORDS = GRAPH_INPUT_EXPAND_HEADER + 160;
        static_assert(offsetof(D3D12_NODE_GPU_INPUT, EntrypointIndex) == 0);
        static_assert(offsetof(D3D12_NODE_GPU_INPUT, NumRecords) == 4);
        static_assert(offsetof(D3D12_NODE_GPU_INPUT, Records) == 8);
        static_assert(sizeof(D3D12_NODE_GPU_INPUT) <= GRAPH_INPUT_COARSEN_HEADER);

        // multires_graph.hlsl・multires_bindings.hlsli のレコード
        struct RefineRecord {
            uint32_t request;
            uint32_t parentSlot;
            uint32_t childSlot;
            uint32_t levelsLeft;
            uint32_t kind;
            uint32_t depth;
        };
        static_assert(sizeof(RefineRecord) == REFINE_RECORD_BYTES);
        static_assert(sizeof(MrRequest) == 40);

        // 活性の一覧の先頭(multires_activity.hlsli の MR_ACTIVITY_*)と、観察の枠を刻むノードのレコード
        struct ActivityHeader {
            D3D12_NODE_GPU_INPUT input;
            uint32_t reserved;
            uint32_t dropped;
        };
        static_assert(offsetof(ActivityHeader, input) + offsetof(D3D12_NODE_GPU_INPUT, NumRecords) ==
                      MR_ACTIVITY_NUM_RECORDS);
        static_assert(offsetof(ActivityHeader, reserved) == MR_ACTIVITY_RESERVED);
        static_assert(offsetof(ActivityHeader, dropped) == MR_ACTIVITY_DROPPED);
        static_assert(sizeof(ActivityHeader) == MR_ACTIVITY_RECORDS);

        // 活性の写しの並び: [空の一覧 0][空の一覧 1][最初の一覧](空の一覧 = 先頭 + 空のレコード)
        constexpr uint64_t ACTIVITY_EMPTY_BYTES = sizeof(ActivityHeader) + sizeof(uint32_t);
        constexpr uint64_t ACTIVITY_EMPTY_STRIDE = 64;
        constexpr uint64_t ACTIVITY_FIRST_OFFSET = 2 * ACTIVITY_EMPTY_STRIDE;
        static_assert(ACTIVITY_EMPTY_BYTES <= ACTIVITY_EMPTY_STRIDE);

        struct ObserverRecord {
            std::array<uint32_t, 3> grid;
            uint32_t firstSlot;
        };

        // 1 回の要求の写しの大きさ(要求の一覧 + 数)
        constexpr uint64_t REQUEST_UPLOAD_BYTES = (uint64_t{MR_MAX_REQUESTS} * sizeof(MrRequest)) + 256;

        uint32_t GroupsFor(uint32_t threads, uint32_t perGroup) {
            return std::max(1u, (threads + perGroup - 1) / perGroup);
        }

        struct ChainRecord {
            uint32_t slot;
            uint32_t levelsLeft;
        };

        // 反応の表(t0〜t3)を既定のヒープの写しにする(T-0410。写すのは次の BindRoot)。t2 は表の語(反応の索引 + 相の表 + 世界の端)
        constexpr size_t REACTION_TABLE_COUNT = 4;  // 物質・規則・表の語・速度(GpuMultires::TABLE_COUNT)

        std::array<gpu::ResidentBuffer, REACTION_TABLE_COUNT> CreateTables(ID3D12Device* device,
                                                                           const BakedReactionTable& table,
                                                                           std::span<const uint32_t> tableWords) {
            return {gpu::CreateResidentBuffer(device, std::as_bytes(std::span(table.species))),
                    gpu::CreateResidentBuffer(device, std::as_bytes(std::span(table.rules))),
                    gpu::CreateResidentBuffer(device, std::as_bytes(tableWords)),
                    gpu::CreateResidentBuffer(device, std::as_bytes(std::span(table.rates)))};
        }

        // 表の語(common/multires_table_words.hlsli の並び)。反応の索引の始まりは multires_bindings.hlsli の MR_TABLE_WORDS_RULE_INDEX
        static_assert(TW_HEADER_WORDS == 4);

        std::vector<uint32_t> MakeMultiresTableWords(std::span<const uint32_t> ruleIndex,
                                                     std::span<const CvSpeciesPhase> phases,
                                                     const MultiresWorldEdges& edges) {
            return MakeTableWords(ruleIndex, phases, edges.world, edges.columnBaseUp, edges.column);
        }

        bool WriteUpload(ID3D12Resource* upload, std::span<const std::byte> bytes) {
            void* mapped = nullptr;
            const D3D12_RANGE noRead{.Begin = 0, .End = 0};
            if (FAILED(upload->Map(0, &noRead, &mapped)))
                return false;

            std::memcpy(mapped, bytes.data(), bytes.size());
            upload->Unmap(0, nullptr);

            return true;
        }

        // .cso を読んで Compute のパイプラインを作る
        std::expected<ComPtr<ID3D12PipelineState>, std::string> CreateComputePipelineFromFile(
            ID3D12Device5* device, ID3D12RootSignature* rootSignature, const char* path) {
            const auto bytecode = gpu::LoadShader(path);
            if (!bytecode)
                return std::unexpected(bytecode.error());

            const gpu::CreationTimer timer;
            ComPtr<ID3D12PipelineState> pipeline = gpu::CreateComputePipeline(device, rootSignature, *bytecode);
            if (!pipeline)
                return std::unexpected(std::format("多重解像度のパイプラインを作れない({})", path));

            // 1 秒を超えたものだけ名前を出す(ドライバのキャッシュに当たらない時、どのシェーダーが重いか。T-0427)
            constexpr int64_t SLOW_CREATION_MS = 1000;
            if (const gpu::CreationCost cost = timer.Elapsed(); cost.wallMs >= SLOW_CREATION_MS) {
                Log(Channel::Gpu, Level::Info, "多重解像度: {} の作成 {} ms(プロセスの CPU {} ms)", path, cost.wallMs,
                    cost.processCpuMs);
            }

            return pipeline;
        }

        // Compute のパイプライン。cache があれば、同じルート署名と .cso の組を使い回す(T-0427)
        std::expected<ComPtr<ID3D12PipelineState>, std::string> LoadComputePipeline(ID3D12Device5* device,
                                                                                    ID3D12RootSignature* rootSignature,
                                                                                    gpu::PipelineCache* cache,
                                                                                    const char* path) {
            if (cache == nullptr)
                return CreateComputePipelineFromFile(device, rootSignature, path);

            return cache->ComputePipeline(rootSignature, path,
                                          [&] { return CreateComputePipelineFromFile(device, rootSignature, path); });
        }

        // DXIL ライブラリの .cso を読んで Work Graph を作る。cache があればプログラム(状態オブジェクト)を使い回し、
        // 裏のメモリだけグラフごとに取る(T-0427)
        std::expected<std::unique_ptr<gpu::WorkGraph>, std::string> LoadWorkGraph(ID3D12Device5* device,
                                                                                  ID3D12RootSignature* rootSignature,
                                                                                  gpu::PipelineCache* cache,
                                                                                  const char* libraryPath,
                                                                                  std::wstring_view programName) {
            const auto createProgram = [&]() -> std::expected<ComPtr<ID3D12StateObject>, std::string> {
                const auto library = gpu::LoadShader(libraryPath);
                if (!library)
                    return std::unexpected(library.error());

                return gpu::WorkGraph::CreateProgram(device, rootSignature, *library, programName);
            };
            auto program = cache != nullptr
                               ? cache->WorkGraphProgram(rootSignature, libraryPath, programName, createProgram)
                               : createProgram();
            if (!program)
                return std::unexpected(program.error());

            auto graph = gpu::WorkGraph::Create(device, std::move(*program), programName);
            if (!graph)
                return std::unexpected(graph.error());

            return std::make_unique<gpu::WorkGraph>(std::move(*graph));
        }

        void UavBarrier(ID3D12GraphicsCommandList10* list) {
            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

        // --- 一様の値の溢れ(T-0312)---

        // 一様の値の溢れを読む枠か(使っている一様のブロック。CPU の要約〔HashMultiresNest〕と同じ。ほかの枠の古い値は写さない・読まない)
        bool UsesUniformOverflow(const MrBlock& block) {
            return MrIsUniform(block) && block.kind != MR_BLOCK_UNUSED;
        }

        // 世界の枠 slot の一様の値の溢れを、GPU の領域の形(セル 0 の範囲。始まりの表のセル 1 から後ろは溢れの数)で
        MultiresOverflowArea UniformOverflowArea(const MultiresNest& nest, uint32_t slot) {
            MultiresOverflowArea area;
            if (!nest.wideCells || !UsesUniformOverflow(nest.blocks[slot]))
                return area;

            const MultiresUniformOverflow& tail = nest.uniformOverflow[slot];
            const auto count = static_cast<uint32_t>(tail.species.size());
            std::fill(area.offsets.begin() + 1, area.offsets.end(), count);
            area.species = tail.species;
            area.amounts = tail.amounts;

            return area;
        }

        // C++ の数え方(頁 → 端数の枠 → 一様の値)の area 番目の溢れ
        MultiresOverflowArea OverflowAreaOf(const MultiresNest& nest, uint32_t area, uint32_t pages,
                                            uint32_t fractions) {
            if (area < pages)
                return nest.cellOverflow[area];

            if (area < pages + fractions)
                return nest.fractionOverflow[area - pages];

            return UniformOverflowArea(nest, area - pages - fractions);
        }

    }  // namespace

    std::expected<GpuMultires, std::string> GpuMultires::Create(ID3D12Device5* device, const BakedReactionTable& table,
                                                                const MultiresCapacity& capacity,
                                                                const GpuMultiresOptions& options) {
        GpuMultires result;
        result.m_capacity = capacity;
        result.m_blockCapacity = capacity.worldBlocks + capacity.observerBlocks;
        result.m_constants.blockCount = result.m_blockCapacity;
        result.m_constants.rootLevel = capacity.rootLevel;
        result.m_constants.worldBlocks = capacity.worldBlocks;
        result.m_constants.indexEntries = capacity.indexEntries;
        result.m_constants.ledgerColumns = capacity.ledgerColumns;
        result.m_wideCells = options.wideCells;
        result.m_layerCapacity = options.layerPages;
        result.m_fieldPages = options.fieldPages;
        result.m_fieldValues = options.fieldValues > 0 ? options.fieldValues : state_field::SF_MAX_COMPONENTS;
        result.m_producedSpecies.assign(table.species.size(), 0);
        for (const RxRule& rule : table.rules) {
            for (uint32_t k = 0; k < rule.productCount; ++k)
                result.m_producedSpecies[rule.products[k]] = 1;
        }

        result.m_constants.overflowBase = result.OverflowBaseWord();
        if (options.wideCells) {
            const auto doubled = static_cast<uint32_t>(result.PageCount() * 2);
            // 既定は 1 頁の 2 面が 64 種のセルで埋まる分(T-0272 の上限。上限を 96 に上げても既定の VRAM は変えない。T-0327)
            constexpr uint32_t DEFAULT_SIDE_SPECIES = 64;
            const uint32_t sideChunks = MrWideChunksFor(MR_BLOCK_CELLS * (DEFAULT_SIDE_SPECIES - RX_MAX_CELL_SPECIES));
            result.m_wideChunks = options.wideChunks != 0 ? options.wideChunks : std::max(doubled, 2 * sideChunks);

            // 速い形に入らないセルを刻む作業場(T-0362)。表の物質が速い形に収まれば作らない(空気だけの世界の VRAM は変わらない)
            const auto tableSpecies = static_cast<uint32_t>(table.species.size());
            if (tableSpecies > RX_GPU_MID_SPECIES) {
                result.m_spaceSpecies = std::min(tableSpecies, RX_GPU_WIDE_SPECIES);
                result.m_spaceGroups = options.wideSpaceGroups != 0 ? options.wideSpaceGroups : MR_WIDE_SPACE_GROUPS;
            }
        }

        if (auto pipelines = result.CreatePipelines(device, options); !pipelines)
            return std::unexpected(pipelines.error());

        if (auto buffers = result.CreateBuffers(device, table); !buffers)
            return std::unexpected(buffers.error());

        return result;
    }

    GpuMultires::GpuMultires(GpuMultires&& other) noexcept = default;
    GpuMultires& GpuMultires::operator=(GpuMultires&& other) noexcept = default;
    GpuMultires::~GpuMultires() = default;

    std::expected<void, std::string> GpuMultires::EnableImplicitConduction(ID3D12Device5* device,
                                                                           const GpuMultiresImplicitLimits& limits) {
        auto implicit = GpuMultiresImplicit::Create(device, *this, m_capacity, limits);
        if (!implicit)
            return std::unexpected(implicit.error());

        m_implicit = std::make_unique<GpuMultiresImplicit>(std::move(*implicit));

        return {};
    }

    void GpuMultires::StampImplicitPhases(bool stamp) {
        if (m_implicit != nullptr)
            m_implicit->StampPhases(stamp);
    }

    void GpuMultires::ForceImplicitCheapest(bool force) {
        if (m_implicit != nullptr)
            m_implicit->ForceCheapest(force);
    }

    std::expected<void, std::string> GpuMultires::CreatePipelines(ID3D12Device5* device,
                                                                  const GpuMultiresOptions& options) {
        // --- ルート署名(パイプラインを使い回す時は、ルート署名も同じものにする。T-0427)---
        const auto createRoot = [&]() -> std::expected<ComPtr<ID3D12RootSignature>, std::string> {
            ComPtr<ID3D12RootSignature> root = gpu::CreateRootSignature(device, ROOT_LAYOUT);
            if (!root)
                return std::unexpected("多重解像度のルート署名を作れない");

            return root;
        };
        auto root = options.pipelineCache != nullptr ? options.pipelineCache->RootSignature("multires", createRoot)
                                                     : createRoot();
        if (!root)
            return std::unexpected(root.error());

        m_rootSignature = std::move(*root);

        // --- Compute(起こす段・刻む・頁に広げて刻む〔待ちの丸め。T-0121〕・木の管理の段・伝導の段)---
        const gpu::CreationTimer computeTimer;  // 作成の時間をログに出す(T-0427)
        auto wake = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                        "sim/multires_step_wake.cso");
        auto stepWait = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                            "sim/multires_step_wait.cso");
        auto expandedWait = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                "sim/multires_step_expanded_wait.cso");
        for (const auto* loaded : {&wake, &stepWait, &expandedWait}) {
            if (!*loaded)
                return std::unexpected(loaded->error());
        }

        m_wakePipeline = std::move(*wake);
        if (!options.wideCells) {
            // 置かれ方の世界の細かくする段が読む隣の写し(T-1189)
            auto refineHalo = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                  "sim/multires_refine_halo.cso");
            if (!refineHalo)
                return std::unexpected(refineHalo.error());

            m_treeRefineHaloPipeline = std::move(*refineHalo);
        }

        m_stepWaitPipeline = std::move(*stepWait);
        m_stepExpandedWaitPipeline = std::move(*expandedWait);
        if (options.wideCells) {
            auto wideWait = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                "sim/multires_step_wide_wait.cso");
            auto wideExpanded = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                    "sim/multires_step_wide_expanded_wait.cso");
            auto wideAllocate = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                    "sim/multires_step_wide_allocate.cso");
            auto wideRetry = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                 "sim/multires_step_wide_retry.cso");
            auto wideDeferred = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                    "sim/multires_step_wide_deferred.cso");
            auto wideBig = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                               "sim/multires_step_wide_big.cso");
            auto wideReserve = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                   "sim/multires_tree_wide_reserve.cso");
            auto wideTrim = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                "sim/multires_tree_wide_trim.cso");
            for (const auto* loaded : {&wideWait, &wideExpanded, &wideAllocate, &wideRetry, &wideDeferred, &wideBig,
                                       &wideReserve, &wideTrim}) {
                if (!*loaded)
                    return std::unexpected(loaded->error());
            }

            m_stepWideWaitPipeline = std::move(*wideWait);
            m_stepWideExpandedWaitPipeline = std::move(*wideExpanded);
            m_wideAllocatePipeline = std::move(*wideAllocate);
            m_wideRetryPipeline = std::move(*wideRetry);
            m_wideDeferredPipeline = std::move(*wideDeferred);
            m_wideBigPipeline = std::move(*wideBig);
            m_treeWideReservePipeline = std::move(*wideReserve);
            m_treeWideTrimPipeline = std::move(*wideTrim);
        }

        static_assert(TREE_SHADERS.size() == TREE_PASS_COUNT && CONDUCT_SHADERS.size() == CONDUCT_PASS_COUNT);
        for (uint32_t pass = 0; pass < TREE_PASS_COUNT + CONDUCT_PASS_COUNT; ++pass) {
            const bool tree = pass < TREE_PASS_COUNT;
            const char* path = tree ? TREE_SHADERS[pass] : CONDUCT_SHADERS[pass - TREE_PASS_COUNT];
            if (options.wideCells && pass == PassResolve)
                path = "sim/multires_tree_wide_resolve.cso";  // 粗くする要求を「入りきらない」で断らない(T-0329)

            if (options.wideCells && pass == PassFoldCheck)
                path = "sim/multires_tree_wide_fold_check.cso";  // 端数の溢れも帳簿へ返す(T-0347)

            if (options.wideCells && pass == PassExpand)
                path = "sim/multires_tree_wide_expand.cso";  // 一様の値の溢れを写す塊も配る(T-0384)

            if (options.wideCells && pass == PassSettle)
                path = "sim/multires_tree_wide_settle.cso";  // 一様の値の層を溢れの成分まで比べる(T-1240 の 7 の 5)
            auto pipeline = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache, path);
            if (!pipeline)
                return std::unexpected(pipeline.error());

            (tree ? m_treePipelines[pass] : m_conductPipelines[pass - TREE_PASS_COUNT]) = std::move(*pipeline);
        }

        static_assert(CONDUCT_WIDE_SHADERS.size() == CONDUCT_PASS_COUNT);
        for (uint32_t pass = 0; options.wideCells && pass < CONDUCT_PASS_COUNT; ++pass) {
            auto pipeline = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                CONDUCT_WIDE_SHADERS[pass]);
            if (!pipeline)
                return std::unexpected(pipeline.error());

            m_conductWidePipelines[pass] = std::move(*pipeline);
        }

        // 層を合わせる段(層の頁を持つ世界だけ。T-1221)
        if (options.layerPages > 0) {
            // 溢れを使う世界は溢れの成分の量で結ぶ変種(T-1240 の 7 の 5)
            auto layers = LoadComputePipeline(
                device, m_rootSignature.Get(), options.pipelineCache,
                options.wideCells ? "sim/multires_layers_wide.cso" : "sim/multires_layers.cso");
            if (!layers)
                return std::unexpected(layers.error());

            m_layerPipeline = std::move(*layers);

            // 層を使う世界で反応が粒を生む表の段(T-1323。溢れを使う世界は溢れの領域も写して溢れの成分まで比べる変種。T-1340)
            auto snapshot = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                options.wideCells ? "sim/multires_layers_grain_snapshot_wide.cso"
                                                                  : "sim/multires_layers_grain_snapshot.cso");
            auto grown = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                             options.wideCells ? "sim/multires_layers_grain_reconcile_wide.cso"
                                                               : "sim/multires_layers_grain_reconcile.cso");
            if (!snapshot)
                return std::unexpected(snapshot.error());

            if (!grown)
                return std::unexpected(grown.error());

            m_grainSnapshotPipeline = std::move(*snapshot);
            m_grainReconcilePipeline = std::move(*grown);
        }

        // 集めて書く段(欄の区画を持ち、溢れを使わない世界だけ。T-1252 段 2 の 6 本目)
        if (options.fieldPages > 0 && !options.wideCells) {
            constexpr std::array<const char*, 4> GATHER_SHADERS = {
                "sim/multires_field_gather_tree_mark.cso", "sim/multires_field_gather_tree_fill.cso",
                "sim/multires_field_gather_tree_assign.cso", "sim/multires_field_gather_tree_write.cso"};
            for (uint32_t pass = 0; pass < GATHER_SHADERS.size(); ++pass) {
                auto pipeline = LoadComputePipeline(device, m_rootSignature.Get(), options.pipelineCache,
                                                    GATHER_SHADERS[pass]);
                if (!pipeline)
                    return std::unexpected(pipeline.error());

                m_gatherPipelines[pass] = std::move(*pipeline);
            }
        }

        const gpu::CreationCost computeCost = computeTimer.Elapsed();
        Log(Channel::Gpu, Level::Info, "多重解像度: Compute のパイプラインの作成 {} ms(プロセスの CPU {} ms)",
            computeCost.wallMs, computeCost.processCpuMs);

        // --- 木を変える Work Graph: 溢れを使う世界は細かくする時に溢れを写す変種(T-0237)。溢れを使わない世界は、
        //     細かくする段で寄せるセルの中身を置かれ方で配る変種も作る(T-1188・ADR-0499。置かれ方の段を同じプログラムに入れると、
        //     使わない木でも RTX の HW の Work Graph が止まったので別のプログラム)---
        const auto loadGraph = [&](const char* path,
                                   std::wstring_view name) -> std::expected<GraphProgram, std::string> {
            auto graph = LoadWorkGraph(device, m_rootSignature.Get(), options.pipelineCache, path, name);
            if (!graph)
                return std::unexpected(graph.error());

            GraphProgram program{.graph = std::move(*graph)};
            program.entries = {
                program.graph->EntrypointIndex(L"RefineNode"), program.graph->EntrypointIndex(L"CoarsenRequestNode"),
                program.graph->EntrypointIndex(L"PullBackNode"), program.graph->EntrypointIndex(L"RemoveShadowNode")};
            if (std::ranges::contains(program.entries, UINT32_MAX))
                return std::unexpected(std::format("{} に入口のノードが足りない", path));

            return program;
        };

        auto plain = loadGraph(options.wideCells ? "sim/multires_graph_wide.cso" : "sim/multires_graph.cso",
                               L"Multires");
        if (!plain)
            return std::unexpected(plain.error());

        m_graphs[GraphPlain] = std::move(*plain);
        if (!options.wideCells) {
            auto place = loadGraph("sim/multires_graph_place.cso", L"MultiresPlace");
            if (!place)
                return std::unexpected(place.error());

            m_graphs[GraphPlace] = std::move(*place);
        }

        m_activeGraph = GraphPlain;
        const auto& entries = m_graphs[m_activeGraph].entries;
        m_constants.graphEntries = entries[EntryRefine] | (entries[EntryCoarsenRequest] << 16);
        if (options.conductionGraph) {
            if (auto created = CreateConductionGraph(device, options.pipelineCache); !created)
                return created;
        }

        if (!options.activity)
            return {};

        // --- 活性のグラフ(T-0100)---
        auto activityGraph = LoadWorkGraph(device, m_rootSignature.Get(), options.pipelineCache,
                                           "sim/multires_activity_graph.cso", L"MultiresActivity");
        if (!activityGraph)
            return std::unexpected(activityGraph.error());

        m_activityGraph = std::move(*activityGraph);
        m_activityEntries = {m_activityGraph->EntrypointIndex(L"ActivitySeedNode"),
                             m_activityGraph->EntrypointIndex(L"ObserverStepNode"),
                             m_activityGraph->EntrypointIndex(L"ExpandStepNode")};
        if (std::ranges::contains(m_activityEntries, UINT32_MAX))
            return std::unexpected("multires_activity_graph.cso に入口のノードが足りない");

        return {};
    }

    std::expected<void, std::string> GpuMultires::CreateConductionGraph(ID3D12Device5* device,
                                                                        gpu::PipelineCache* cache) {
        auto graph = LoadWorkGraph(device, m_rootSignature.Get(), cache, "sim/multires_conduct_graph.cso",
                                   L"MultiresConduct");
        if (!graph)
            return std::unexpected(graph.error());

        m_conductGraph = std::move(*graph);
        m_conductEntries = {m_conductGraph->EntrypointIndex(L"ConductPrepareNode"),
                            m_conductGraph->EntrypointIndex(L"ConductFlowsNode"),
                            m_conductGraph->EntrypointIndex(L"ConductApplyNode"),
                            m_conductGraph->EntrypointIndex(L"ConductEndNode")};
        if (std::ranges::contains(m_conductEntries, UINT32_MAX))
            return std::unexpected("multires_conduct_graph.cso に入口のノードが足りない");

        m_useConductGraph = true;

        return {};
    }

    std::expected<void, std::string> GpuMultires::CreateBuffers(ID3D12Device5* device,
                                                                const BakedReactionTable& table) {
        // 0 の大きさのバッファは作れないので、最低 16 バイト
        const std::array<uint64_t, BufferCount> sizes = BufferSizes();
        for (uint32_t i = 0; i < BufferCount; ++i) {
            const uint64_t bytes = std::max<uint64_t>(sizes[i], 16);
            m_buffers[i] = gpu::CreateBuffer(device, bytes, gpu::BufferKind::UnorderedAccess);
            m_uploads[i] = gpu::CreateBuffer(device, bytes, gpu::BufferKind::Upload);
            m_readbacks[i] = gpu::CreateBuffer(device, bytes, gpu::BufferKind::Readback);
            if (!m_buffers[i] || !m_uploads[i] || !m_readbacks[i])
                return std::unexpected("多重解像度のバッファを作れない");
        }

        m_requestUpload = gpu::CreateBuffer(device, REQUEST_UPLOAD_BYTES * REQUEST_UPLOAD_SLOTS,
                                            gpu::BufferKind::Upload);
        if (!m_requestUpload)
            return std::unexpected("要求の写しのバッファを作れない");

        // --- 活性の一覧 2 本 ---
        for (ComPtr<ID3D12Resource>& buffer : m_activity) {
            buffer = gpu::CreateBuffer(device, ActivityBytes(), gpu::BufferKind::UnorderedAccess);
            if (!buffer)
                return std::unexpected("活性の一覧のバッファを作れない");
        }

        m_activityUpload = gpu::CreateBuffer(device, ACTIVITY_FIRST_OFFSET + ActivityBytes(), gpu::BufferKind::Upload);
        m_activityReadback = gpu::CreateBuffer(device, ActivityBytes(), gpu::BufferKind::Readback);
        if (!m_activityUpload || !m_activityReadback)
            return std::unexpected("活性の一覧の写しを作れない");

        // --- u4 の外の置き場(層の頁を持つ世界は層の置き場・欄を持つ世界は欄の区画。T-1221・T-1252)---
        if (HasExternalStore()) {
            const uint64_t layerBytes = uint64_t{ExternalStoreWords()} * sizeof(uint32_t);
            m_layerBuffer = gpu::CreateBuffer(device, layerBytes, gpu::BufferKind::UnorderedAccess);
            m_layerUpload = gpu::CreateBuffer(device, layerBytes, gpu::BufferKind::Upload);
            m_layerReadback = gpu::CreateBuffer(device, layerBytes, gpu::BufferKind::Readback);
            if (!m_layerBuffer || !m_layerUpload || !m_layerReadback)
                return std::unexpected("層・欄の置き場のバッファを作れない");
        }

        const D3D12_GPU_VIRTUAL_ADDRESS graphInput = m_buffers[BufferGraphInput]->GetGPUVirtualAddress();
        m_constants.graphInputLow = static_cast<uint32_t>(graphInput);
        m_constants.graphInputHigh = static_cast<uint32_t>(graphInput >> 32);

        static_assert(TABLE_COUNT == REACTION_TABLE_COUNT);
        m_ruleIndex = table.ruleIndex;
        m_phases = MakeSpeciesPhases(table);
        m_tableWords = MakeMultiresTableWords(m_ruleIndex, m_phases,
                                              {});  // 世界の端は RecordUpload で(既定は全部 wall)
        m_tables = CreateTables(device, table, m_tableWords);
        m_tablesPending.fill(true);
        if (!std::ranges::all_of(m_tables, &gpu::ResidentBuffer::Valid))
            return std::unexpected("反応の表のバッファを作れない");

        const D3D12_QUERY_HEAP_DESC queryDesc{
            .Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = MAX_TIMESTAMPS, .NodeMask = 0};
        if (FAILED(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&m_timestamps))))
            return std::unexpected("タイムスタンプのヒープを作れない");

        m_timestampReadback = gpu::CreateBuffer(device, uint64_t{MAX_TIMESTAMPS} * sizeof(uint64_t),
                                                gpu::BufferKind::Readback);
        if (!m_timestampReadback)
            return std::unexpected("タイムスタンプの読み戻しを作れない");

        return {};
    }

    std::array<uint64_t, GpuMultires::BufferCount> GpuMultires::BufferSizes() const {
        std::array<uint64_t, BufferCount> sizes{};
        sizes[BufferBlocks] = uint64_t{m_blockCapacity} * sizeof(MrBlock);
        sizes[BufferCells] = (m_blockCapacity + (PageCount() * MR_BLOCK_CELLS)) * sizeof(RxCell);
        sizes[BufferFractions] = uint64_t{m_capacity.fractions} * MR_BLOCK_CELLS * sizeof(MrFraction);
        sizes[BufferCounters] = uint64_t{MR_COUNTER_COUNT} * sizeof(uint32_t);
        sizes[BufferTreeWords] = (uint64_t{OverflowBaseWord()} * sizeof(uint32_t)) + OverflowBytes();
        sizes[BufferFreeFractions] = uint64_t{m_capacity.fractions} * sizeof(uint32_t);
        sizes[BufferLedger] = uint64_t{WlLedgerWords(m_capacity.ledgerColumns)} * sizeof(uint64_t);
        sizes[BufferRequests] = uint64_t{MR_MAX_REQUESTS} * sizeof(MrRequest);
        sizes[BufferStates] = uint64_t{MR_MAX_REQUESTS} * sizeof(MrRequestState);
        sizes[BufferConduction] = (uint64_t{m_blockCapacity} * CONDUCT_MARK_BYTES) +
                                  (PageCount() * MR_BLOCK_CELLS * CONDUCT_DELTA_BYTES);
        sizes[BufferGraphInput] = ConductRecordsOffset() + ((uint64_t{m_blockCapacity} + 1) * sizeof(uint32_t));

        return sizes;
    }

    // 状態の区画の GPU の置き場(T-1435)。u6 は [世界の枠の空き][取り合いの印][索引][世界の頁の空き][溢れ](MakeTreeWordsImage)
    std::vector<GpuMultires::StateSpan> GpuMultires::StateRegionSpans(std::string_view name) const {
        const std::array<uint64_t, BufferCount> sizes = BufferSizes();
        const auto whole = [&](Buffer buffer) {
            return std::vector<StateSpan>{
                {.address = m_buffers[buffer]->GetGPUVirtualAddress(), .bytes = sizes[buffer]}};
        };
        const auto treeWords = [&](uint64_t firstWord, uint64_t words) {
            return StateSpan{.address = m_buffers[BufferTreeWords]->GetGPUVirtualAddress() + (firstWord * 4),
                             .bytes = words * 4};
        };

        const uint64_t worldBlocks = m_capacity.worldBlocks;
        const uint64_t indexFirst = worldBlocks * 2;
        if (name == "blocks")
            return whole(BufferBlocks);

        if (name == "cells")
            return whole(BufferCells);

        if (name == "fractions")
            return whole(BufferFractions);

        if (name == "free_fractions")
            return whole(BufferFreeFractions);

        if (name == "ledger")
            return whole(BufferLedger);

        if (name == "counters")
            return whole(BufferCounters);

        if (name == "free_blocks")
            return {treeWords(0, worldBlocks), treeWords(indexFirst + m_capacity.indexEntries, m_capacity.pages)};

        if (name == "index")
            return {treeWords(indexFirst, m_capacity.indexEntries)};

        return {};
    }

    std::vector<GpuMultires::StateSpan> GpuMultires::SaveSpans() const {
        const std::array<uint64_t, BufferCount> sizes = BufferSizes();
        std::vector<StateSpan> spans;
        for (uint32_t i = 0; i <= BufferLedger; ++i)
            spans.push_back({.address = m_buffers[i]->GetGPUVirtualAddress(), .bytes = sizes[i]});

        return spans;
    }

    uint64_t GpuMultires::BufferBytes() const {
        uint64_t total = 0;
        for (const uint64_t size : BufferSizes())
            total += size;

        return total;
    }

    uint64_t GpuMultires::OverflowBytes() const {
        // 溢れを使わない世界は同じ所に、細かくする段の置かれ方が読む隣の写し(段ごとの位置 = 世界の枠の空きのスタックの位置。T-1189)
        if (!m_wideCells)
            return uint64_t{m_capacity.worldBlocks} * MR_HALO_CELLS * sizeof(uint32_t);

        return (MrWideAreaWords(static_cast<uint32_t>(PageCount()), m_wideChunks, m_capacity.worldBlocks,
                                m_capacity.fractions) +
                MrWideSpaceWords(m_spaceSpecies, m_spaceGroups)) *
               sizeof(uint32_t);
    }

    uint64_t GpuMultires::LayerBytes() const {
        return uint64_t{LayerStoreWords()} * sizeof(uint32_t);
    }

    uint32_t GpuMultires::LayerStoreWords() const {
        const uint32_t slotCount = m_capacity.worldBlocks + m_capacity.observerBlocks;

        return MrLayerStoreWords(static_cast<uint32_t>(PageCount()), m_layerCapacity, slotCount);
    }

    uint32_t GpuMultires::FieldRegionStart() const {
        return m_layerCapacity > 0 ? LayerStoreWords() : 0u;
    }

    uint32_t GpuMultires::ExternalStoreWords() const {
        if (m_fieldPages == 0)
            return FieldRegionStart();

        return FieldRegionStart() +
               MfRegionWordsBound(static_cast<uint32_t>(PageCount()), m_fieldPages, m_blockCapacity, m_fieldValues);
    }

    uint64_t GpuMultires::PageCount() const {
        return uint64_t{m_capacity.observerBlocks} + m_capacity.pages;
    }

    // 伝導の一覧のレコードの位置(multires_bindings.hlsli の ConductRecordsOffset)
    uint64_t GpuMultires::ConductRecordsOffset() const {
        return GRAPH_INPUT_EXPAND_RECORDS + ((uint64_t{m_capacity.worldBlocks} + 1) * sizeof(uint32_t));
    }

    // GPU の入力の最初の中身: 頁に広げて刻む一覧と伝導の一覧の見出し(入口の番号と番地は変わらない。数は GPU が書く)とレコード 0 だけ。
    // ほかは 0(要求の処理が毎回書いてから読む)
    std::vector<std::byte> GpuMultires::MakeGraphInputImage() const {
        std::vector<std::byte> image(BufferSizes()[BufferGraphInput]);
        const D3D12_GPU_VIRTUAL_ADDRESS base = m_buffers[BufferGraphInput]->GetGPUVirtualAddress();
        const auto writeList = [&](uint32_t headerOffset, uint64_t recordsOffset, uint32_t entry) {
            const D3D12_NODE_GPU_INPUT header{
                .EntrypointIndex = entry,
                .NumRecords = 1,
                .Records = {.StartAddress = base + recordsOffset, .StrideInBytes = sizeof(uint32_t)}};
            std::memcpy(image.data() + headerOffset, &header, sizeof(header));
            const uint32_t emptyRecord = MR_NO_BLOCK;
            std::memcpy(image.data() + recordsOffset, &emptyRecord, sizeof(emptyRecord));
        };

        writeList(GRAPH_INPUT_EXPAND_HEADER, GRAPH_INPUT_EXPAND_RECORDS,
                  m_activityGraph ? m_activityEntries[ActivityEntryExpand] : 0);
        for (uint32_t i = 0; i < GRAPH_INPUT_CONDUCT_HEADERS.size(); ++i)
            writeList(GRAPH_INPUT_CONDUCT_HEADERS[i], ConductRecordsOffset(), m_conductGraph ? m_conductEntries[i] : 0);

        return image;
    }

    // u6 の中身: [世界の枠の空き][取り合いの印][索引][世界の頁の空き](CPU の木では別々の配列)
    std::vector<std::byte> GpuMultires::MakeTreeWordsImage(const MultiresNest& nest) const {
        const std::span<const uint32_t> freeBlocks = std::span(nest.freeBlocks).first(m_capacity.worldBlocks);
        const std::span<const uint32_t> freePages = std::span(nest.freeBlocks).subspan(m_capacity.worldBlocks);
        std::vector<uint32_t> words;
        words.reserve(BufferSizes()[BufferTreeWords] / sizeof(uint32_t));
        words.insert(words.end(), freeBlocks.begin(), freeBlocks.end());
        words.insert(words.end(), nest.claims.begin(), nest.claims.end());
        words.insert(words.end(), nest.index.begin(), nest.index.end());
        words.insert(words.end(), freePages.begin(), freePages.end());
        AppendOverflowImage(nest, words);

        std::vector<std::byte> image(words.size() * sizeof(uint32_t));
        std::memcpy(image.data(), words.data(), image.size());

        return image;
    }

    // --- 成分の二段(T-0176。shaders/common/multires_wide.hlsli の並び)---

    // u6 の溢れの領域の始まり: [世界の枠の空き][取り合いの印][索引][世界の頁の空き] の後ろ
    uint32_t GpuMultires::OverflowBaseWord() const {
        return (m_capacity.worldBlocks * 2) + m_capacity.indexEntries + m_capacity.pages;
    }

    // CPU の溢れを GPU に写せるか(塊の置き場・1 セルの成分の数に入る。頁と端数の枠〔T-0311〕の両方)
    bool GpuMultires::OverflowFits(const MultiresNest& nest) const {
        if (!nest.wideCells)
            return true;

        if (!m_wideCells || nest.cellOverflow.size() != PageCount() ||
            nest.fractionOverflow.size() != m_capacity.fractions)
            return false;

        // 要求の語の塊の数は 8 ビット(MrWideMakeRequest)
        static_assert(MR_WIDE_SIDE_CHUNKS <= 0xffu);
        constexpr uint32_t MOST_TAIL = RX_GPU_WIDE_SPECIES - RX_MAX_CELL_SPECIES;
        uint64_t chunks = 0;
        bool fits = true;
        const auto count = [&](const MultiresOverflowArea& area) {
            chunks += MrWideChunksFor(area.offsets[MR_BLOCK_CELLS]);
            for (uint32_t index = 0; index < MR_BLOCK_CELLS; ++index)
                fits = fits && area.offsets[index + 1] - area.offsets[index] <= MOST_TAIL;
        };
        std::ranges::for_each(nest.cellOverflow, count);
        std::ranges::for_each(nest.fractionOverflow, count);
        for (uint32_t slot = 0; slot < m_capacity.worldBlocks; ++slot)
            count(UniformOverflowArea(nest, slot));

        return fits && chunks <= m_wideChunks;
    }

    // 溢れの領域の数(頁 → 端数の枠 → 一様の値。C++ の数え方。T-0312)
    uint32_t GpuMultires::OverflowAreaCount() const {
        return static_cast<uint32_t>(PageCount()) + m_capacity.fractions + m_capacity.worldBlocks;
    }

    // C++ の数え方の area 番目の見出しの先頭(base = 溢れの領域の始まり。HLSL の WideAreaHeader と同じ並び)
    uint32_t GpuMultires::OverflowHeaderWord(uint32_t base, uint32_t area) const {
        const auto pages = static_cast<uint32_t>(PageCount());
        const uint32_t pool = MrWidePoolWord(base, pages);
        if (area < pages)
            return MrWideHeaderWord(base, area);

        if (area < pages + m_capacity.fractions)
            return MrWideFractionHeaderWord(pool, m_wideChunks, m_capacity.worldBlocks, area - pages);

        return MrWideUniformHeaderWord(pool, m_wideChunks, area - pages - m_capacity.fractions);
    }

    // 溢れの領域の像: 頁と端数の枠(T-0311)と一様の値(T-0312)の今の面 0 = CPU の溢れ(塊は頁の番号の順、続けて端数の枠・
    // 世界の枠の番号の順に 0 から配る)、面 1 は塊なし。空きのスタックは上から若い番号
    void GpuMultires::AppendOverflowImage(const MultiresNest& nest, std::vector<uint32_t>& words) const {
        if (!m_wideCells) {
            // 隣の写し(T-1189。要求の処理が書いてから読む)
            words.resize(words.size() + (size_t{m_capacity.worldBlocks} * MR_HALO_CELLS), (uint32_t)MR_HALO_ABSENT);
            return;
        }

        const auto pages = static_cast<uint32_t>(PageCount());
        const size_t first = words.size();
        // 作業場(T-0362)は刻む段が書いてから読むので 0 のまま
        words.resize(first + MrWideAreaWords(pages, m_wideChunks, m_capacity.worldBlocks, m_capacity.fractions) +
                         MrWideSpaceWords(m_spaceSpecies, m_spaceGroups),
                     0);
        const uint32_t pool = MrWidePoolWord(0, pages);
        uint32_t used = 0;
        const uint32_t areas = nest.wideCells ? OverflowAreaCount() : 0;
        for (uint32_t page = 0; page < areas; ++page) {
            const MultiresOverflowArea area = OverflowAreaOf(nest, page, pages, m_capacity.fractions);
            const uint32_t count = area.offsets[MR_BLOCK_CELLS];
            const uint32_t chunks = MrWideChunksFor(count);
            const uint32_t header = OverflowHeaderWord(0, page);
            const size_t table = first + MrWideTableAt(header, 0);
            const size_t firstChunk = first + MrWideChunkWord(pool, used);
            words[table] = chunks;
            if (chunks == 0)
                continue;

            words[table + 1] = used;
            for (uint32_t chunk = 1; chunk < chunks; ++chunk)
                words[firstChunk + MrWideTableEntryInChunk(chunk)] = used + chunk;

            // --- 面の論理の語を塊へ(塊は続いた番号なので、置き場の中でも続いている。最初の塊の先頭は塊の表の続き)---
            const size_t side = firstChunk + MrWideSideOffset(0);
            std::ranges::copy(area.offsets, words.begin() + static_cast<ptrdiff_t>(side));
            for (uint32_t entry = 0; entry < count; ++entry) {
                const size_t word = side + MrWideEntryWord(entry);
                words[word] = area.species[entry];
                words[word + 1] = static_cast<uint32_t>(area.amounts[entry]);
                words[word + 2] = static_cast<uint32_t>(area.amounts[entry] >> 32);
            }

            used += chunks;
        }

        // --- 置き場の見出しと空きのスタック ---
        FX_ASSERT(used <= m_wideChunks);
        words[first + pool + MR_WIDE_POOL_CAPACITY] = m_wideChunks;
        words[first + pool + MR_WIDE_POOL_FREE] = m_wideChunks - used;
        const size_t stack = first + MrWideStackWord(pool, m_wideChunks);
        for (uint32_t i = 0; i < m_wideChunks - used; ++i)
            words[stack + i] = m_wideChunks - 1 - i;
    }

    // 読み戻した u6 の溢れ(今の面。塊の表を引く)を CPU の溢れにする(並びは同じ: セルの番号の順に詰める)
    void GpuMultires::ReadOverflow(std::span<const uint32_t> words, MultiresNest& nest) const {
        nest.wideCells = false;
        if (!m_wideCells)
            return;

        EnableWideCells(nest);
        const uint32_t base = OverflowBaseWord();
        const auto pages = static_cast<uint32_t>(PageCount());
        const uint32_t pool = MrWidePoolWord(base, pages);
        for (uint32_t page = 0; page < OverflowAreaCount(); ++page) {
            const bool fraction = page >= pages;
            const uint32_t header = OverflowHeaderWord(base, page);
            const uint32_t current = words[header + MR_WIDE_HEADER_SIDE];
            const uint32_t table = MrWideTableAt(header, current);
            const auto logical = [&](uint32_t word) {
                const uint32_t offset = MrWideSideOffset(word);
                const uint32_t index = offset / MR_WIDE_CHUNK_WORDS;
                const uint32_t firstChunk = words[table + 1];
                const uint32_t chunk = index == 0
                                           ? firstChunk
                                           : words[MrWideChunkWord(pool, firstChunk) + MrWideTableEntryInChunk(index)];
                return words[MrWideChunkWord(pool, chunk) + (offset % MR_WIDE_CHUNK_WORDS)];
            };

            MultiresOverflowArea uniform;
            const bool uniformArea = page >= pages + m_capacity.fractions;
            MultiresOverflowArea& area = uniformArea ? uniform
                                         : fraction  ? nest.fractionOverflow[page - pages]
                                                     : nest.cellOverflow[page];
            const bool empty = words[table] == 0;
            for (uint32_t index = 0; index <= MR_BLOCK_CELLS; ++index)
                area.offsets[index] = empty ? 0 : logical(index);

            const uint32_t count = area.offsets[MR_BLOCK_CELLS];
            area.species.resize(count);
            area.amounts.resize(count);
            area.layers.clear();  // GPU は溢れの成分の層を知らない(読んだ列で並びが変わる。層の付け替えは T-1221)
            for (uint32_t entry = 0; entry < count; ++entry) {
                const uint32_t word = MrWideEntryWord(entry);
                area.species[entry] = logical(word);
                area.amounts[entry] = (uint64_t{logical(word + 2)} << 32) | logical(word + 1);
            }

            // --- 一様の値の溢れ(セル 0 の範囲。T-0312。使っている一様のブロックだけ: ほかの枠の古い値は読まない)---
            const uint32_t slot = page - pages - m_capacity.fractions;
            if (!uniformArea || !UsesUniformOverflow(nest.blocks[slot]))
                continue;

            MultiresUniformOverflow& tail = nest.uniformOverflow[slot];
            tail.species.assign(area.species.begin() + area.offsets[0], area.species.begin() + area.offsets[1]);
            tail.amounts.assign(area.amounts.begin() + area.offsets[0], area.amounts.begin() + area.offsets[1]);
        }
    }

    std::optional<GpuMultires::WideChunkUse> GpuMultires::ReadWideChunkUse() const {
        if (!m_wideCells)
            return std::nullopt;

        std::vector<uint32_t> words(BufferSizes()[BufferTreeWords] / sizeof(uint32_t));
        if (!gpu::ReadBuffer(m_readbacks[BufferTreeWords].Get(), std::as_writable_bytes(std::span(words))))
            return std::nullopt;

        const uint32_t base = OverflowBaseWord();
        const auto pages = static_cast<uint32_t>(PageCount());
        const uint32_t pool = MrWidePoolWord(base, pages);
        WideChunkUse use{.capacity = words[pool + MR_WIDE_POOL_CAPACITY],
                         .freeChunks = words[pool + MR_WIDE_POOL_FREE]};
        for (uint32_t area = 0; area < OverflowAreaCount(); ++area) {
            const bool uniform = area >= pages + m_capacity.fractions;
            const bool fraction = area >= pages && !uniform;
            const uint32_t header = OverflowHeaderWord(base, area);
            const uint32_t held = words[MrWideTableAt(header, 0)] + words[MrWideTableAt(header, 1)];
            (uniform ? use.uniformChunks : fraction ? use.fractionChunks : use.pageChunks) += held;
            if (!fraction)
                continue;

            // --- 今の面の溢れの数(始まりの表の終わり。塊を持たない面は 0)---
            const uint32_t table = MrWideTableAt(header, words[header + MR_WIDE_HEADER_SIDE]);
            // 面の論理の語は最初の塊の先頭の塊の表の続きの後ろから(MrWideSideOffset)。塊の表の j 番目: 0 番目は見出し、
            // 1 番目からは最初の塊の先頭(T-0327・ReadOverflow と同じ引き方)
            const uint32_t offset = MrWideSideOffset(MR_BLOCK_CELLS);
            const uint32_t entry = offset / MR_WIDE_CHUNK_WORDS;
            const uint32_t firstChunk = words[table + 1];
            const auto chunkAt = [&] {
                return entry == 0 ? firstChunk
                                  : words[MrWideChunkWord(pool, firstChunk) + MrWideTableEntryInChunk(entry)];
            };
            const uint32_t count = words[table] == 0
                                       ? 0
                                       : words[MrWideChunkWord(pool, chunkAt()) + (offset % MR_WIDE_CHUNK_WORDS)];
            use.fractionNeeded += MrWideChunksFor(count);
        }

        return use;
    }

    uint64_t GpuMultires::ActivityBytes() const {
        return MR_ACTIVITY_RECORDS + (uint64_t{MrActivityCapacity(m_capacity.worldBlocks)} * sizeof(uint32_t));
    }

    // 一覧 list の中身: 先頭 + 空のレコード + slots(写す大きさは先頭とレコードの分だけ)
    std::vector<std::byte> GpuMultires::MakeActivityList(uint32_t list, std::span<const uint32_t> slots) const {
        const auto count = static_cast<uint32_t>(slots.size());
        const ActivityHeader header{
            .input = {.EntrypointIndex = m_activityEntries[ActivityEntrySeed],
                      .NumRecords = 1 + count,
                      .Records = {.StartAddress = m_activity[list]->GetGPUVirtualAddress() + MR_ACTIVITY_RECORDS,
                                  .StrideInBytes = sizeof(uint32_t)}},
            .reserved = 1 + count,
            .dropped = 0};
        std::vector<uint32_t> records = {MR_NO_BLOCK};
        records.insert(records.end(), slots.begin(), slots.end());

        std::vector<std::byte> bytes(sizeof(header) + (records.size() * sizeof(uint32_t)));
        std::memcpy(bytes.data(), &header, sizeof(header));
        std::memcpy(bytes.data() + sizeof(header), records.data(), records.size() * sizeof(uint32_t));

        return bytes;
    }

    bool GpuMultires::ProducesGrain(const MultiresNest& nest) const {
        const std::vector<uint8_t>& grain = nest.cellLayers.grain;
        for (size_t species = 0; species < grain.size() && species < m_producedSpecies.size(); ++species) {
            if (grain[species] != 0 && m_producedSpecies[species] != 0)
                return true;
        }

        return false;
    }

    bool GpuMultires::RecordUpload(ID3D12GraphicsCommandList10* list, const MultiresNest& nest) {
        if (nest.blocks.size() != m_blockCapacity || nest.seeds.size() != m_capacity.worldBlocks ||
            DenseCellCount(nest) * sizeof(RxCell) != BufferSizes()[BufferCells] ||
            nest.freeBlocks.size() != size_t{m_capacity.worldBlocks} + m_capacity.pages ||
            nest.claims.size() != m_capacity.worldBlocks ||
            nest.fractions.size() != size_t{m_capacity.fractions} * MR_BLOCK_CELLS ||
            nest.index.size() != m_capacity.indexEntries || nest.ledger.size() != BufferSizes()[BufferLedger] / 8)
            return false;

        if (!OverflowFits(nest)) {
            Log(Channel::Gpu, Level::Error,
                "成分の溢れを GPU に写せない(溢れを使う世界か、溢れの塊の置き場・1 "
                "セルの成分の数を超える。T-0176・T-0236)");
            return false;
        }

        // 層を使う世界(EnableCellLayers。粒の残りは舞う粒)は、層の頁を持たない GPU に写さない。GPU が粒の印を知らないまま
        // 畳む・置かれ方で配ると結果が CPU と変わる(D-428。T-1240 の司令塔の一旦の決定)
        if (m_layerCapacity == 0 && nest.cellLayers.enabled) {
            Log(Channel::Gpu, Level::Error,
                "層を使う世界は層の頁を持たない GPU に写せない(GpuMultiresOptions::layerPages。T-1240)");
            return false;
        }

        // 層を使う世界で反応が粒を生む表: CPU は生まれた粒を層に足す(T-1322。ADR-0489 の 3 (B))ので、GPU も刻む前のセルを写し、
        // 刻みの後に比べて足す(T-1323)。写しは u1 と同じ大きさ + 溢れを使う世界は溢れの領域(T-1340。要る世界だけ作る)
        m_grainBorn = m_layerCapacity > 0 && nest.cellLayers.enabled && ProducesGrain(nest);
        if (m_grainBorn && !EnsureGrainSnapshot()) {
            Log(Channel::Gpu, Level::Error, "刻む前のセルの写し(層を使う世界で粒を生む表。T-1323)のバッファを作れない");
            return false;
        }

        // --- 層の置き場の像(層の頁を持つ世界だけ。写せなければ何も写さない。T-1221)---
        std::vector<uint32_t> layerWords;
        if (m_layerCapacity > 0) {
            auto image = MakeGpuLayerImage(nest, m_layerCapacity);
            if (!image) {
                Log(Channel::Gpu, Level::Error, "層を GPU に写せない: {}", image.error());
                return false;
            }

            m_layerUsed = image->used + image->uniformSlots;  // 一様の枠の層も広げると層の頁になる(T-1240)
            layerWords = std::move(image->words);
        }

        // --- 欄の区画(配り手の欄・この刻みだけの欄。T-1252 段 2)。持たない GPU には載せる欄のある世界を写さない(D-428)---
        const uint32_t carriedFields = GpuCarriedFieldCount(nest);
        if (carriedFields > 0 && m_fieldPages == 0) {
            Log(Channel::Gpu, Level::Error,
                "配り手の欄・この刻みだけの欄を持つ世界は欄の区画を持たない GPU "
                "に写せない(GpuMultiresOptions::fieldPages。T-1252)");
            return false;
        }

        std::vector<uint32_t> fieldWords;
        if (m_fieldPages > 0) {
            if (GpuCarriedFieldValues(nest) > m_fieldValues) {
                Log(Channel::Gpu, Level::Error,
                    "載せる欄の値の数 {} が上限 {} を超える(GpuMultiresOptions::fieldValues)",
                    GpuCarriedFieldValues(nest), m_fieldValues);
                return false;
            }

            auto region = MakeGpuFieldRegion(nest, m_fieldPages, m_blockCapacity, static_cast<uint32_t>(PageCount()));
            if (!region) {
                Log(Channel::Gpu, Level::Error, "欄を GPU に写せない: {}", region.error());
                return false;
            }

            fieldWords = std::move(*region);
        }

        m_fieldCount = carriedFields;
        m_carriedFields.clear();
        for (uint32_t field = 0; field < nest.fields.size(); ++field) {
            if (GpuCarriesField(nest.fields[field]))
                m_carriedFields.push_back(field);
        }

        // --- 細かくする段の置かれ方(T-1188): CPU の木が物質の表を持つ世界(EnableRefineCellPlacement)だけ。溢れを使う世界は SAME ---
        //     置かれ方の段は別のプログラム(multires_graph_place)にある。使わない世界は軽いプログラムを通す(ADR-0499)。
        //     GPU の入力の見出しの入口の番号も、使うプログラムの番号(g_graphEntries)
        const bool place = !nest.refineCells.species.empty() && !nest.wideCells && m_graphs[GraphPlace].graph;
        m_activeGraph = place ? GraphPlace : GraphPlain;
        const auto& entries = m_graphs[m_activeGraph].entries;
        m_constants.graphEntries = entries[EntryRefine] | (entries[EntryCoarsenRequest] << 16);

        // --- 世界の端(表の語。前のリストは GPU で終わっている約束なので、前に外した表の語はもう読まれない)---
        m_retiredTables.clear();
        if (!UpdateTableWords(nest.edges))
            return false;

        // 要求の途中の値・伝導の作業場(印と変化は 0 から)・GPU の入力は写さない(毎回の処理が書いてから読む)
        const std::vector<std::byte> zeros(std::max(BufferSizes()[BufferStates], BufferSizes()[BufferConduction]));
        const std::vector<std::byte> graphInput = MakeGraphInputImage();
        const std::vector<std::byte> treeWords = MakeTreeWordsImage(nest);
        const std::vector<RxCell> cells = DenseCellImage(
            nest);  // GPU は RxCell の密な並びのまま(T-0931。GPU の疎は T-0966)
        const std::array<std::span<const std::byte>, BufferCount> sources = {
            std::as_bytes(std::span(nest.blocks)),
            std::as_bytes(std::span(cells)),
            std::as_bytes(std::span(nest.fractions)),
            std::as_bytes(std::span(nest.counters)),
            std::span(treeWords),
            std::as_bytes(std::span(nest.freeFractions)),
            std::as_bytes(std::span(nest.ledger)),
            std::as_bytes(std::span(nest.requests)),
            std::span(zeros).first(BufferSizes()[BufferStates]),
            std::span(zeros).first(BufferSizes()[BufferConduction]),
            std::span(graphInput)};
        std::array<D3D12_RESOURCE_BARRIER, BufferCount> barriers{};
        for (uint32_t i = 0; i < BufferCount; ++i) {
            if (!WriteUpload(m_uploads[i].Get(), sources[i]))
                return false;

            // COMMON から暗黙に COPY_DEST へ昇格する。写した後は UAV へ
            list->CopyResource(m_buffers[i].Get(), m_uploads[i].Get());
            barriers[i] = gpu::Transition(m_buffers[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }

        list->ResourceBarrier(BufferCount, barriers.data());
        if (HasExternalStore()) {
            // 層の置き場の後ろに欄の区画(T-1252)
            FX_ASSERT(layerWords.size() == FieldRegionStart());
            layerWords.insert(layerWords.end(), fieldWords.begin(), fieldWords.end());
            if (!WriteUpload(m_layerUpload.Get(), std::as_bytes(std::span(layerWords))))
                return false;

            list->CopyResource(m_layerBuffer.Get(), m_layerUpload.Get());
            const D3D12_RESOURCE_BARRIER layerToUav = gpu::Transition(
                m_layerBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &layerToUav);
        }

        // --- 活性の一覧: この刻みの種 = CPU の種、もう 1 本は空 ---
        const std::vector<uint32_t> seeds = SeedSlots(nest);
        if (seeds.size() + 1 > MrActivityCapacity(m_capacity.worldBlocks))
            return false;

        m_activityCurrent = 0;
        m_activityWrite = 0;
        const std::vector<std::byte> first = MakeActivityList(0, seeds);
        std::vector<std::byte> staging(ACTIVITY_FIRST_OFFSET);
        for (uint32_t i = 0; i < ACTIVITY_LISTS; ++i) {
            const std::vector<std::byte> empty = MakeActivityList(i, {});
            std::ranges::copy(empty, staging.begin() + static_cast<ptrdiff_t>(i * ACTIVITY_EMPTY_STRIDE));
        }

        staging.insert(staging.end(), first.begin(), first.end());
        if (!WriteUpload(m_activityUpload.Get(), staging))
            return false;

        list->CopyBufferRegion(m_activity[0].Get(), 0, m_activityUpload.Get(), ACTIVITY_FIRST_OFFSET, first.size());
        list->CopyBufferRegion(m_activity[1].Get(), 0, m_activityUpload.Get(), ACTIVITY_EMPTY_STRIDE,
                               ACTIVITY_EMPTY_BYTES);
        const std::array<D3D12_RESOURCE_BARRIER, ACTIVITY_LISTS> toUav = {
            gpu::Transition(m_activity[0].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            gpu::Transition(m_activity[1].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        list->ResourceBarrier(ACTIVITY_LISTS, toUav.data());

        return true;
    }

    // --- 結び付けと起動 ---

    void GpuMultires::BindRoot(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) const {
        static_assert(sizeof(RootConstants) == ROOT_CONSTANT_COUNT * sizeof(uint32_t));
        static_assert(BufferCount + 3 == UAV_COUNT);  // u4・u5 は外のバッファ、u13 は活性の一覧
        static_assert((UAV_COUNT * 2) + ROOT_CONSTANT_COUNT + 2 + (TABLE_COUNT * 2) <= 64);  // ルート署名の語
        for (uint32_t i = 0; i < BufferCount; ++i) {
            const uint32_t parameter = i < EXTERNAL_VIEW_FIRST ? i : i + 2;
            list->SetComputeRootUnorderedAccessView(parameter, m_buffers[i]->GetGPUVirtualAddress());
        }

        const D3D12_GPU_VIRTUAL_ADDRESS standIn = m_buffers[BufferCells]->GetGPUVirtualAddress();
        for (uint32_t i = 0; i < m_externalViews.size(); ++i) {
            const D3D12_GPU_VIRTUAL_ADDRESS view = m_externalViews[i] != 0 ? m_externalViews[i] : standIn;
            list->SetComputeRootUnorderedAccessView(EXTERNAL_VIEW_FIRST + i, view);
        }

        list->SetComputeRootUnorderedAccessView(ACTIVITY_VIEW, m_activity[m_activityWrite]->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstants(ROOT_LAYOUT.RootConstantIndex(), ROOT_CONSTANT_COUNT, &m_constants, 0);
        list->SetComputeRootUnorderedAccessView(ROOT_LAYOUT.DebugRingIndex(), debugRing);

        // --- 反応の表: 作った・替えた後の最初の結び付けで既定のヒープへ写す(T-0410。それより前に記録した段は前の表を読む)---
        for (uint32_t i = 0; i < TABLE_COUNT; ++i) {
            if (!m_tablesPending[i])
                continue;

            gpu::RecordResidentUploads(list, std::span(&m_tables[i], 1));
            m_tablesPending[i] = false;
        }

        for (uint32_t i = 0; i < TABLE_COUNT; ++i)
            list->SetComputeRootShaderResourceView(ROOT_LAYOUT.SrvIndex(i), m_tables[i].buffer->GetGPUVirtualAddress());
    }

    void GpuMultires::SetGraphProgram(ID3D12GraphicsCommandList10* list) {
        list->SetComputeRootSignature(m_rootSignature.Get());
        GraphProgram& program = m_graphs[m_activeGraph];
        program.graph->SetProgram(list, !program.initialized);
        program.initialized = true;
    }

    void GpuMultires::SetActivityProgram(ID3D12GraphicsCommandList10* list) {
        list->SetComputeRootSignature(m_rootSignature.Get());
        m_activityGraph->SetProgram(list, !m_activityGraphInitialized);
        m_activityGraphInitialized = true;
    }

    void GpuMultires::DispatchGraph(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                    uint32_t entry, const void* record, uint32_t recordBytes) {
        SetGraphProgram(list);
        BindRoot(list, debugRing);
        gpu::WorkGraph::DispatchFromCpu(list, m_graphs[m_activeGraph].entries[entry], record, 1, recordBytes);
        UavBarrier(list);
    }

    void GpuMultires::RecordTreePass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                     uint32_t pass, uint32_t groupCount) {
        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_treePipelines[pass].Get());
        BindRoot(list, debugRing);
        list->Dispatch(groupCount, 1, 1);
        UavBarrier(list);
        StampStage(list);
    }

    // --- 世界の木 ---

    bool GpuMultires::RecordRequests(ID3D12GraphicsCommandList10* list, std::span<const MrRequest> requests) {
        if (requests.size() > MR_MAX_REQUESTS)
            return false;

        // --- 写しの枠に [数][要求の一覧] を書く ---
        const uint64_t offset = REQUEST_UPLOAD_BYTES * (m_requestUploadCursor++ % REQUEST_UPLOAD_SLOTS);
        const auto count = static_cast<uint32_t>(requests.size());
        void* mapped = nullptr;
        const D3D12_RANGE noRead{.Begin = 0, .End = 0};
        if (FAILED(m_requestUpload->Map(0, &noRead, &mapped)))
            return false;

        auto* bytes = static_cast<std::byte*>(mapped) + offset;
        std::memcpy(bytes, &count, sizeof(count));
        std::memcpy(bytes + 256, requests.data(), requests.size_bytes());
        m_requestUpload->Unmap(0, nullptr);

        RecordRequestsFrom(list, m_requestUpload.Get(), offset, offset + 256, count);

        return true;
    }

    void GpuMultires::RecordRequestsFrom(ID3D12GraphicsCommandList10* list, ID3D12Resource* upload,
                                         uint64_t countOffset, uint64_t requestsOffset, uint32_t count) {
        // --- 一覧と数える欄の「要求の数」へ写す ---
        ID3D12Resource* requestBuffer = m_buffers[BufferRequests].Get();
        ID3D12Resource* counters = m_buffers[BufferCounters].Get();
        const std::array<D3D12_RESOURCE_BARRIER, 2> toCopy = {
            gpu::Transition(requestBuffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST),
            gpu::Transition(counters, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST)};
        list->ResourceBarrier(static_cast<UINT>(toCopy.size()), toCopy.data());
        if (count > 0)
            list->CopyBufferRegion(requestBuffer, 0, upload, requestsOffset, uint64_t{count} * sizeof(MrRequest));

        list->CopyBufferRegion(counters, uint64_t{MR_COUNTER_REQUESTS} * sizeof(uint32_t), upload, countOffset,
                               sizeof(uint32_t));
        const std::array<D3D12_RESOURCE_BARRIER, 2> toUav = {
            gpu::Transition(requestBuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            gpu::Transition(counters, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        list->ResourceBarrier(static_cast<UINT>(toUav.size()), toUav.data());
    }

    void GpuMultires::RecordFoldPages(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                      uint64_t tick) {
        RecordFoldPages(list, debugRing, tick, MrExactFoldTolerance());
    }

    void GpuMultires::RecordFoldPages(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                      uint64_t tick, const MrFoldTolerance& tolerance) {
        m_constants.foldTolerance = MrPackFoldTolerance(tolerance);
        m_constants.tickLow = static_cast<uint32_t>(tick);
        m_constants.tickHigh = static_cast<uint32_t>(tick >> 32);
        const ExternalBinding saved = BindLayers();  // 層の頁を持つ頁はまだ畳まない(T-1240)
        RecordTreePass(list, debugRing, PassFoldCheck, std::max(1u, m_capacity.worldBlocks));
        RecordTreePass(list, debugRing, PassFold, 1);
        RecordWideTrim(list, debugRing);
        RestoreExternal(saved);
    }

    void GpuMultires::RecordWideTrim(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        if (!m_wideCells)
            return;

        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_treeWideTrimPipeline.Get());
        BindRoot(list, debugRing);
        list->Dispatch(1, 1, 1);
        UavBarrier(list);
    }

    void GpuMultires::RecordQuietRequests(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                          uint64_t tick) {
        RecordQuietRequests(list, debugRing, tick, MrExactFoldTolerance());
    }

    void GpuMultires::RecordQuietRequests(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                          uint64_t tick, const MrFoldTolerance& tolerance) {
        m_constants.foldTolerance = MrPackFoldTolerance(tolerance);
        m_constants.tickLow = static_cast<uint32_t>(tick);
        m_constants.tickHigh = static_cast<uint32_t>(tick >> 32);
        RecordTreePass(list, debugRing, PassQuietCheck, std::max(1u, m_capacity.worldBlocks));
        RecordTreePass(list, debugRing, PassQuiet, 1);
    }

    void GpuMultires::RecordProcessRequests(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        m_activityWrite = m_activityCurrent;         // 木を変えたブロックはこの刻みの種へ
        const ExternalBinding saved = BindLayers();  // 頁を返す段が層の頁も返す(T-1240)
        const uint32_t requestGroups = GroupsFor(MR_MAX_REQUESTS, TREE_THREADS);
        RecordTreePass(list, debugRing, PassResolve, requestGroups);
        RecordTreePass(list, debugRing, PassSettle, requestGroups);
        RecordTreePass(list, debugRing, PassAllocate, 1);
        if (m_activeGraph == GraphPlace) {
            // 細かくする段の置かれ方が読む隣のブロックの写し(刻みの前の木から。1 グループ = 要求 1 つ。T-1189)
            list->SetPipelineState(m_treeRefineHaloPipeline.Get());
            BindRoot(list, debugRing);
            list->Dispatch(MR_MAX_REQUESTS, 1, 1);
            UavBarrier(list);
            StampStage(list);
        }

        if (m_wideCells) {
            // 細かくする子の頁に溢れの塊を付ける(T-0237)
            list->SetPipelineState(m_treeWideReservePipeline.Get());
            BindRoot(list, debugRing);
            list->Dispatch(1, 1, 1);
            UavBarrier(list);
            StampStage(list);
        }

        // --- 適用(Work Graph。GPU の入力は SRV の状態で読む)---
        ID3D12Resource* graphInput = m_buffers[BufferGraphInput].Get();
        const D3D12_RESOURCE_BARRIER toInput = gpu::Transition(graphInput, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &toInput);
        SetGraphProgram(list);
        BindRoot(list, debugRing);
        gpu::WorkGraph::DispatchFromGpu(list, graphInput->GetGPUVirtualAddress() + GRAPH_INPUT_REFINE_HEADER);
        UavBarrier(list);
        StampStage(list);
        gpu::WorkGraph::DispatchFromGpu(list, graphInput->GetGPUVirtualAddress() + GRAPH_INPUT_COARSEN_HEADER);
        UavBarrier(list);
        StampStage(list);
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(graphInput, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);

        // --- 解放と索引の作り直し(印がある時だけ働く)---
        RecordTreePass(list, debugRing, PassRelease, 1);
        RecordWideTrim(list, debugRing);  // 返した端数の枠・粗くした親の余りの塊(T-0347。段の時間は解放に含める)
        RecordTreePass(list, debugRing, PassClearIndex, GroupsFor(m_capacity.indexEntries, TREE_THREADS));
        RecordTreePass(list, debugRing, PassFillIndex, GroupsFor(m_capacity.worldBlocks, TREE_THREADS));
        RestoreExternal(saved);
    }

    // --- 観察の枠 ---

    void GpuMultires::RecordRefineShadow(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                         uint32_t parentSlot, uint32_t firstChildSlot, uint32_t levelCount,
                                         const MultiresPoint& point) {
        const std::array<int64_t, 3> coordinates = {point.x, point.y, point.z};
        for (size_t axis = 0; axis < coordinates.size(); ++axis) {
            const auto value = static_cast<uint64_t>(coordinates[axis]);
            m_constants.point[axis * 2] = static_cast<uint32_t>(value);
            m_constants.point[(axis * 2) + 1] = static_cast<uint32_t>(value >> 32);
        }

        m_constants.pointLevel = point.level;
        const RefineRecord record{.request = MR_NO_BLOCK,
                                  .parentSlot = parentSlot,
                                  .childSlot = firstChildSlot,
                                  .levelsLeft = levelCount,
                                  .kind = MR_BLOCK_SHADOW,
                                  .depth = 0};
        const ExternalBinding saved = BindLayers();  // 影の子の頁へ層・載せた欄を写す(T-1240・T-1252)
        DispatchGraph(list, debugRing, EntryRefine, &record, sizeof(record));
        RestoreExternal(saved);
    }

    void GpuMultires::RecordRemoveShadow(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                         uint32_t firstSlot, uint32_t levelCount) {
        const ChainRecord record{.slot = firstSlot, .levelsLeft = levelCount};
        DispatchGraph(list, debugRing, EntryRemoveShadow, &record, sizeof(record));
    }

    void GpuMultires::RecordPullBack(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                     uint32_t firstShadowSlot, uint32_t levelCount) {
        const ChainRecord record{.slot = firstShadowSlot, .levelsLeft = levelCount};
        const ExternalBinding saved = BindLayers();  // 載せた欄を引き戻す(T-1252)
        DispatchGraph(list, debugRing, EntryPullBack, &record, sizeof(record));
        RestoreExternal(saved);
        RecordLayerReconcile(list, debugRing);  // 影のセルを書き直した後(CPU の StoreCellAt の付け替え。T-1240)
    }

    void GpuMultires::SetTick(uint64_t worldSeed, uint64_t tick) {
        m_constants.seedLow = static_cast<uint32_t>(worldSeed);
        m_constants.seedHigh = static_cast<uint32_t>(worldSeed >> 32);
        m_constants.tickLow = static_cast<uint32_t>(tick);
        m_constants.tickHigh = static_cast<uint32_t>(tick >> 32);
    }

    bool GpuMultires::RecordStepActive(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                       uint64_t worldSeed, uint64_t tick, const MultiresStepOptions& options) {
        if (!m_activityGraph || m_wideCells)
            return false;  // 活性のグラフはまだ溢れを読まない(T-0212)

        SetTick(worldSeed, tick);
        RecordGrainSnapshot(list, debugRing);  // 刻む前のセル(層を使う世界で粒を生む表だけ。T-1323)
        m_constants.stepFlags = options.conduction ? STEP_FLAG_CONDUCTION | STEP_FLAG_LISTED : 0;

        // --- 起こす段がつつかれたブロックの印を直し、起こす刻みが来たブロックをこの刻みの種の一覧へ足す(CPU の StepActive の種。
        //     次の刻みの種は書かない: 刻んだブロックは見出しの wakeTick で起こす。T-0124)---
        m_activityWrite = m_activityCurrent;
        RecordWake(list, debugRing, STEP_FLAG_WAKE_SEEDS);

        const uint32_t next = m_activityCurrent ^ 1u;
        ID3D12Resource* input = m_activity[m_activityCurrent].Get();
        ID3D12Resource* output = m_activity[next].Get();

        // --- 次の刻みの一覧を空にし、この刻みの一覧を GPU の入力の状態へ ---
        const std::array<D3D12_RESOURCE_BARRIER, 2> before = {
            gpu::Transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST),
            gpu::Transition(input, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
        list->ResourceBarrier(static_cast<UINT>(before.size()), before.data());
        list->CopyBufferRegion(output, 0, m_activityUpload.Get(), uint64_t{next} * ACTIVITY_EMPTY_STRIDE,
                               ACTIVITY_EMPTY_BYTES);
        const D3D12_RESOURCE_BARRIER outputToUav = gpu::Transition(output, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &outputToUav);

        // --- 種 → 面の隣 → 刻む(Work Graph)。観察の枠は全部刻む。伝導を入れるなら、グラフは伝導の一覧に足すだけで、刻むのは伝導の段
        //     (使い終わったこの刻みの種の一覧は、小刻みの終わりに起こす一覧に使い回す。T-0109)---
        m_activityWrite = next;
        if (options.conduction)
            RecordConductPass(list, debugRing, ConductPassBegin, 1);

        SetActivityProgram(list);
        BindRoot(list, debugRing);
        gpu::WorkGraph::DispatchFromGpu(list, input->GetGPUVirtualAddress());
        UavBarrier(list);
        const D3D12_RESOURCE_BARRIER inputToUav = gpu::Transition(input, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &inputToUav);
        if (options.conduction) {
            RecordConduction(list, debugRing, options, m_activityCurrent);
        } else {
            if (m_capacity.observerBlocks > 0) {
                const ObserverRecord record{.grid = {m_capacity.observerBlocks, 1, 1},
                                            .firstSlot = m_capacity.worldBlocks};
                gpu::WorkGraph::DispatchFromCpu(list, m_activityEntries[ActivityEntryObserver], &record, 1,
                                                sizeof(record));
                UavBarrier(list);
            }

            RecordExpandPages(list, debugRing);  // 一様で反応が進むブロック(T-0102)
        }

        m_activityCurrent = next;
        RecordLayerReconcile(list, debugRing, true);  // 刻みの段がセルを書いた後(T-1221・T-1323)

        return true;
    }

    void GpuMultires::RecordStep(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                 uint64_t worldSeed, uint64_t tick, const MultiresStepOptions& options) {
        SetTick(worldSeed, tick);
        m_stageStamp = 0;
        StampStage(list);
        RecordGrainSnapshot(list, debugRing);  // 刻む前のセル(層を使う世界で粒を生む表だけ。T-1323)
        m_constants.stepFlags = options.conduction ? STEP_FLAG_CONDUCTION : 0;
        FX_ASSERT(!m_wideCells || !options.implicitConduction);  // 陰解法の段はまだ溢れを読まない(T-0211 の残り)
        if (options.conduction) {
            RecordWake(list, debugRing, 0);                              // つつかれたブロックの印を直す
            RecordConduction(list, debugRing, options, ACTIVITY_LISTS);  // 全部を刻むので起こさない
        } else {
            RecordStepWait(list, debugRing);
        }

        RecordLayerReconcile(list, debugRing, true);  // 刻みの段がセルを書いた後(T-1221・T-1323)
    }

    // u4 に層の置き場を結ぶ(外のバッファの口。T-0096)。g_external0 = 層の頁の数(0 = 層を持たない世界: 段は層を読まない)・
    // g_external1 = セルの頁の数(sim/multires_layer_access.hlsli)・g_external2 = 欄の区画の始まりの語・g_external3 = 載せた欄の数
    // (0 = 区画を読まない。T-1252。common/multires_field_pages.hlsli)。木の段は u4 をほかに使わない(T-1240)。前の結び先を返す
    GpuMultires::ExternalBinding GpuMultires::BindLayers() {
        const ExternalBinding saved{.views = m_externalViews, .constants = m_constants.external};
        m_externalViews[0] = HasExternalStore() ? m_layerBuffer->GetGPUVirtualAddress() : 0;
        m_constants.external = {m_layerCapacity, static_cast<uint32_t>(PageCount()), FieldRegionStart(), m_fieldCount};

        return saved;
    }

    void GpuMultires::RestoreExternal(const ExternalBinding& saved) {
        m_externalViews = saved.views;
        m_constants.external = saved.constants;
    }

    // 層を合わせる段(T-1221): CPU は刻みの段(反応)の中で 1 セルを 1 回書き、書くたびに層を付け替える(T-1220 の洗い出し)。GPU の刻みも
    // 1 セル 1 回の書き込みなので、刻みの段の後に 1 回合わせればビット一致する。層の頁は木の段が取る・返すので、層の頁の全部に投げ、
    // 空いている層の頁は段が飛ばす(T-1240)。写した時に層が 1 つも無かった世界は投げない(GPU だけで層が生まれる道は、層を使う世界で
    // 反応が粒を生む表だけ = 刻みの段の後は枠ごとに刻む前の写しと比べる段が、粒の増えないセルも同じ min で合わせる。T-1323)
    void GpuMultires::RecordLayerReconcile(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                           bool afterStep) {
        const bool grown = afterStep && m_grainBorn;
        if (m_layerCapacity == 0 || (m_layerUsed == 0 && !m_grainBorn))
            return;

        const ExternalBinding saved = BindLayers();
        if (grown)
            BindGrainSnapshot();

        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(grown ? m_grainReconcilePipeline.Get() : m_layerPipeline.Get());
        BindRoot(list, debugRing);
        list->Dispatch(grown ? std::max(1u, m_blockCapacity) : m_layerCapacity * MR_LAYER_GROUPS_PER_PAGE, 1, 1);
        UavBarrier(list);
        RestoreExternal(saved);
    }

    // 刻む前のセル(T-1323): 枠ごとに一様の値か頁のセルを u5 の写しへ(刻みの段が書く前。後の段 ReconcileGrownLayers が比べる)
    void GpuMultires::RecordGrainSnapshot(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        if (!m_grainBorn)
            return;

        const ExternalBinding saved = BindLayers();
        BindGrainSnapshot();
        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_grainSnapshotPipeline.Get());
        BindRoot(list, debugRing);
        list->Dispatch(std::max(1u, m_blockCapacity) + GrainTailGroups(), 1, 1);  // 枠の後ろのグループは溢れの領域
        UavBarrier(list);
        RestoreExternal(saved);
    }

    // 刻む前の写しの溢れの領域の語の数(溢れを使う世界だけ。u6 の g_overflowBase から。T-1340)
    uint32_t GpuMultires::GrainTailWords() const {
        if (!m_wideCells)
            return 0;

        return static_cast<uint32_t>(MrWideAreaWords(static_cast<uint32_t>(PageCount()), m_wideChunks,
                                                     m_capacity.worldBlocks, m_capacity.fractions));
    }

    uint32_t GpuMultires::GrainTailGroups() const {
        return (GrainTailWords() + GRAIN_TAIL_GROUP_WORDS - 1) / GRAIN_TAIL_GROUP_WORDS;
    }

    // u5 に刻む前の写しを結ぶ。溢れを使う世界は g_external2 = 写しの溢れの領域の始まり(バイト。セルの後ろ)・
    // g_external3 = その語の数(sim/multires_layers.hlsl。層の段は欄の区画を読まない)
    void GpuMultires::BindGrainSnapshot() {
        m_externalViews[1] = m_grainBefore->GetGPUVirtualAddress();
        if (m_wideCells) {
            m_constants.external[2] = static_cast<uint32_t>(BufferSizes()[BufferCells]);
            m_constants.external[3] = GrainTailWords();
        }
    }

    bool GpuMultires::EnsureGrainSnapshot() {
        if (m_grainBefore)
            return true;

        ComPtr<ID3D12Device> device;
        if (FAILED(m_buffers[BufferCells]->GetDevice(IID_PPV_ARGS(&device))))
            return false;

        const uint64_t bytes = BufferSizes()[BufferCells] + (uint64_t{GrainTailWords()} * sizeof(uint32_t));
        m_grainBefore = gpu::CreateBuffer(device.Get(), bytes, gpu::BufferKind::UnorderedAccess);

        return m_grainBefore != nullptr;
    }

    void GpuMultires::RecordWake(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                 uint32_t extraFlags) {
        const uint32_t flags = std::exchange(m_constants.stepFlags, m_constants.stepFlags | extraFlags);
        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_wakePipeline.Get());
        BindRoot(list, debugRing);
        list->Dispatch(GroupsFor(m_blockCapacity, WAKE_THREADS), 1, 1);
        UavBarrier(list);
        StampStage(list);
        m_constants.stepFlags = flags;
    }

    void GpuMultires::RecordStepWait(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        // --- 起こす段(つつかれたブロックの印を直す)→ 全部の枠を刻む ---
        RecordWake(list, debugRing, 0);
        list->SetPipelineState(m_wideCells ? m_stepWideWaitPipeline.Get() : m_stepWaitPipeline.Get());
        BindRoot(list, debugRing);
        list->Dispatch(std::max(1u, m_blockCapacity), 1, 1);
        UavBarrier(list);
        StampStage(list);

        // --- 溢れを使う世界: 速い形に入らないセルのあるブロック〔T-0326〕・塊が足りなかったブロック〔T-0236〕を同じ刻みのうちに刻む ---
        RecordWideDeferred(list, debugRing);
        RecordWideRetry(list, debugRing);

        // --- 一様で反応が進むブロックを頁に広げて刻む(数は GPU が決めるので、世界の枠の数だけグループを投げる)---
        RecordExpandPass(list, debugRing);
        list->SetPipelineState(m_wideCells ? m_stepWideExpandedWaitPipeline.Get() : m_stepExpandedWaitPipeline.Get());
        list->Dispatch(std::max(1u, m_capacity.worldBlocks), 1, 1);
        UavBarrier(list);
        StampStage(list);
        RecordWideDeferred(list, debugRing);
        RecordWideRetry(list, debugRing);
    }

    // 溢れを使う世界の刻みの段の後(T-0236): 書く面の塊が足りなかった頁に塊を枠の順に配り(1 グループ)、そのブロックの溢れるセルだけ
    // 同じ刻みのうちに刻み直す(1 グループ = 1 枠)。足りない頁が無ければどちらもすぐ抜ける
    void GpuMultires::RecordWideRetry(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        if (!m_wideCells)
            return;

        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_wideAllocatePipeline.Get());
        BindRoot(list, debugRing);
        list->Dispatch(1, 1, 1);
        UavBarrier(list);
        StampStage(list);
        list->SetPipelineState(m_wideRetryPipeline.Get());
        list->Dispatch(std::max(1u, m_blockCapacity), 1, 1);
        UavBarrier(list);
        StampStage(list);
        RecordWideBig(list, debugRing);
    }

    // 溢れを使う世界の刻みの段の後(T-0272・T-0326): 伝導の足す段(512 スレッド)が反応を回した溢れるセルと、全部を刻む段・頁に広げて刻む段が
    // 速い形(32 種)に入らなかったブロックの溢れるセルを、1 グループ 64 スレッド = 1 枠の段が速い形・大きい形で刻む(512 スレッドの段に
    // 上限の無い形のセルを持たせない〔T-0290〕・全部を刻む段に大きい形を持たせない〔T-0326〕)。回したセルが無い枠はすぐ抜ける
    void GpuMultires::RecordWideDeferred(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        if (!m_wideCells)
            return;

        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_wideDeferredPipeline.Get());
        BindRoot(list, debugRing);
        list->Dispatch(std::max(1u, m_blockCapacity), 1, 1);
        UavBarrier(list);
        StampStage(list);
        RecordWideBig(list, debugRing);
    }

    // WideDeferred・WideRetry の後(T-0362): 速い形(32 種)に入らないセルのあったブロックを、作業場の形で刻む(作業場の分の
    // m_spaceGroups グループが枠を順に受け持つ)。表の物質が速い形に収まる世界(作業場なし)は流さない。外の定数に
    // 作業場の始まりと 1 セルの上限を渡す(このパイプラインは外のバッファを使わない)
    void GpuMultires::RecordWideBig(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        if (!m_wideCells || m_spaceSpecies == 0)
            return;

        const auto areaWords = MrWideAreaWords(static_cast<uint32_t>(PageCount()), m_wideChunks, m_capacity.worldBlocks,
                                               m_capacity.fractions);
        const std::array<uint32_t, 4> saved = m_constants.external;
        m_constants.external = {OverflowBaseWord() + static_cast<uint32_t>(areaWords), m_spaceSpecies, m_spaceGroups,
                                0};
        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_wideBigPipeline.Get());
        BindRoot(list, debugRing);
        list->Dispatch(m_spaceGroups, 1, 1);
        UavBarrier(list);
        StampStage(list);
        m_constants.external = saved;
    }

    void GpuMultires::StampStage(ID3D12GraphicsCommandList10* list) {
        if (!m_stageTimestamps)
            return;

        RecordTimestamp(list, m_stageStamp);
        m_stageStamp = std::min(m_stageStamp + 1, MAX_TIMESTAMPS);
    }

    void GpuMultires::RecordConductPass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                        uint32_t pass, uint32_t groupCount) {
        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_wideCells ? m_conductWidePipelines[pass].Get() : m_conductPipelines[pass].Get());
        BindRoot(list, debugRing);
        list->Dispatch(groupCount, 1, 1);
        UavBarrier(list);
        StampStage(list);
    }

    // 熱の伝導を入れた刻みの段(CPU の StepBlocks・StepConduction と同じ順。multires_conduct.hlsli の先頭)。活性(stepFlags の LISTED)なら
    // 伝導の一覧のブロックだけ(数は GPU が決めるので、全部の枠の数だけグループを投げる。一覧は活性のグラフが作り終えている)。
    // 細かいレベルの刻み(T-0109): 小刻みを最大回数 4^maxSubcycleGap ぶん積む(Work Graphs に全体の同期が無いので小刻みごとに段を分ける。
    // その小刻みに始まるレベルが無ければ段は空で抜ける)。wakeList = 小刻みの終わりに起こす一覧に使う活性の一覧(全部を刻むなら ACTIVITY_LISTS)
    void GpuMultires::RecordConduction(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                       const MultiresStepOptions& options, uint32_t wakeList) {
        FX_ASSERT(options.maxSubcycleGap <= MULTIRES_MAX_SUBCYCLE_GAP);
        const uint32_t flags = m_constants.stepFlags;
        const uint32_t substeps = 1u << (2 * options.maxSubcycleGap);
        for (uint32_t substep = 0; substep < substeps; ++substep) {
            m_constants.stepFlags = SubcycleFlags(flags, options, substep);
            RecordConductSubstep(list, debugRing, options);
            if (substep + 1 < substeps)
                RecordSubstepEnd(list, debugRing, wakeList);
        }

        // --- 細かいレベルの熱の陰解法(T-0132。最後の小刻みの流れの後。CPU の StepConduction の AddImplicitConduction)---
        if (options.implicitConduction)
            RecordImplicitConduction(list, debugRing, options);

        // --- 最後の小刻みの変化を足して反応(溢れを持つセルの反応は 64 スレッドの段が刻み〔T-0272〕、溢れの塊が足りなかったブロックは
        //     同じ刻みのうちに刻み直す〔T-0236〕)---
        RecordConductStage(list, debugRing, ConductPassApply);
        RecordWideDeferred(list, debugRing);
        RecordWideRetry(list, debugRing);
        m_constants.stepFlags = flags;
    }

    // 陰解法の段(sim/gpu_multires_implicit)。刻みの印と stepFlags(最後の小刻み)はこの刻みのまま
    void GpuMultires::RecordImplicitConduction(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                               const MultiresStepOptions& options) {
        FX_ASSERT(m_implicit != nullptr);
        if (m_implicit == nullptr) {
            Log(Channel::Gpu, Level::Error, "陰解法の段が無い(EnableImplicitConduction を呼んでいない)");
            return;
        }

        m_implicit->Record(list, debugRing, *this, options);
    }

    // 小刻み 1 回: 印 → 頁 → 端数の枠 → 埋める →(陰解法の刻みなら系に入れるブロックを選ぶ。T-0178)→ 流れ(その小刻みに始まるレベルのブロックだけ)
    void GpuMultires::RecordConductSubstep(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                           const MultiresStepOptions& options) {
        RecordConductPass(list, debugRing, ConductPassMark, std::max(1u, m_blockCapacity));
        RecordExpandPass(list, debugRing);
        RecordTreePass(list, debugRing, PassFractions, 1);
        RecordConductStage(list, debugRing, ConductPassPrepare);
        if ((m_constants.stepFlags & STEP_FLAG_IMPLICIT) != 0 && m_implicit != nullptr)
            m_implicit->RecordAdmit(list, debugRing, *this, options);

        RecordConductStage(list, debugRing, ConductPassFlows);
    }

    // 小刻みの終わり(T-0109。CPU の ApplyEndingDeltas・WakeChangedBlocks): 終わるレベルに変化を足す(ConductEnd)。活性なら、変わった
    // ブロックの面の隣を活性のグラフ(ActivitySeedNode → WakeFaceNode → ActivityStepNode)で起こし、初めて印を付けたブロックを伝導の一覧に足す。
    // 起こす一覧はこの刻みの種の一覧(使い終わっている)を空にして u13 に結び、ConductEnd に書かせる
    void GpuMultires::RecordSubstepEnd(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                       uint32_t wakeList) {
        if (wakeList >= ACTIVITY_LISTS) {
            RecordConductStage(list, debugRing, ConductPassEnd);
            return;
        }

        // --- 起こす一覧を空にして u13 に結び、変化を足す ---
        ID3D12Resource* wake = m_activity[wakeList].Get();
        const D3D12_RESOURCE_BARRIER toCopy = gpu::Transition(wake, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                              D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &toCopy);
        list->CopyBufferRegion(wake, 0, m_activityUpload.Get(), uint64_t{wakeList} * ACTIVITY_EMPTY_STRIDE,
                               ACTIVITY_EMPTY_BYTES);
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(wake, D3D12_RESOURCE_STATE_COPY_DEST,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);
        const uint32_t write = std::exchange(m_activityWrite, wakeList);
        RecordConductStage(list, debugRing, ConductPassEnd);
        m_activityWrite = write;

        // --- 面の隣を起こす(GPU の入力 = 起こす一覧)---
        const D3D12_RESOURCE_BARRIER toInput = gpu::Transition(wake, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &toInput);
        const uint32_t flags = std::exchange(m_constants.stepFlags, m_constants.stepFlags | STEP_FLAG_SUBSTEP_WAKE);
        SetActivityProgram(list);
        BindRoot(list, debugRing);
        gpu::WorkGraph::DispatchFromGpu(list, wake->GetGPUVirtualAddress());
        UavBarrier(list);
        m_constants.stepFlags = flags;
        const D3D12_RESOURCE_BARRIER back = gpu::Transition(wake, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &back);
    }

    // 伝導の段 1 つ(埋める・流れ・足す・小刻みの終わり)。活性で Work Graph 版を使うなら GPU の入力 = 伝導の一覧(段ごとに見出しが別)、
    // ほかは Compute
    void GpuMultires::RecordConductStage(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                         uint32_t pass) {
        // 陰解法の段(T-0132)は流れの後に伝導の一覧を足すが、Work Graph の見出しの数は TreeFractions が写した後なので、足す段は Compute で
        const bool listed = (m_constants.stepFlags & STEP_FLAG_LISTED) != 0;
        const bool implicitApply = pass == ConductPassApply && (m_constants.stepFlags & STEP_FLAG_IMPLICIT) != 0;
        if (!m_useConductGraph || !listed || implicitApply) {
            RecordConductPass(list, debugRing, pass, std::max(1u, m_blockCapacity));
            return;
        }

        ID3D12Resource* graphInput = m_buffers[BufferGraphInput].Get();
        const D3D12_RESOURCE_BARRIER toInput = gpu::Transition(graphInput, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &toInput);
        list->SetComputeRootSignature(m_rootSignature.Get());
        m_conductGraph->SetProgram(list, !m_conductGraphInitialized);
        m_conductGraphInitialized = true;
        BindRoot(list, debugRing);
        const uint32_t header = GRAPH_INPUT_CONDUCT_HEADERS[pass - ConductPassPrepare];
        gpu::WorkGraph::DispatchFromGpu(list, graphInput->GetGPUVirtualAddress() + header);
        UavBarrier(list);
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(graphInput, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);
    }

    bool GpuMultires::UseConductionGraph(bool use) {
        if (use && !m_conductGraph)
            return false;

        m_useConductGraph = use;

        return true;
    }

    void GpuMultires::RecordExpandPass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        const ExternalBinding saved = BindLayers();  // 広げた頁へ一様の枠の層を写す(T-1240)
        RecordTreePass(list, debugRing, PassExpand, 1);
        RestoreExternal(saved);
        if (m_layerCapacity > 0)
            BindRoot(list, debugRing);  // 続く段(パイプラインだけ替えて投げる所がある)へ元の結び先を
    }

    // --- 集めて書く段(T-1252 段 2 の 6 本目。ADR-0532 の 8。段は shaders/sim/multires_field_gather_tree.hlsl)---

    std::optional<uint32_t> GpuMultires::CarriedEntry(uint32_t field) const {
        const auto found = std::ranges::find(m_carriedFields, field);
        if (found == m_carriedFields.end())
            return std::nullopt;

        return static_cast<uint32_t>(found - m_carriedFields.begin());
    }

    void GpuMultires::RecordGatherPass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                       uint32_t pass, uint32_t groupCount) {
        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_gatherPipelines[pass].Get());
        BindRoot(list, debugRing);
        list->Dispatch(groupCount, 1, 1);
        UavBarrier(list);
        StampStage(list);
    }

    bool GpuMultires::RecordGather(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                   uint32_t field, D3D12_GPU_VIRTUAL_ADDRESS work) {
        enum GatherPass : uint32_t { GatherMark, GatherFill, GatherAssign, GatherWrite };
        const std::optional<uint32_t> entry = CarriedEntry(field);
        if (!entry || work == 0 || m_wideCells || !m_gatherPipelines[GatherMark])
            return false;

        // --- u4 = 区画・u5 = 作業。g_external0 = 区画の欄の番号・g_external1 = 一様な枠に WANTED を付けるか ---
        m_activityWrite = m_activityCurrent;  // 書いた枠はこの刻みの種へ(CPU の PokeBlock)
        const ExternalBinding saved = BindLayers();
        const std::array<uint32_t, 4> layers = m_constants.external;
        const auto gatherConstants = [&](uint32_t wantUniform) {
            m_constants.external = {*entry, wantUniform, FieldRegionStart(), m_fieldCount};
        };
        m_externalViews[1] = work;
        const uint32_t groups = std::max(1u, m_capacity.worldBlocks);

        // --- 一様な枠を頁に広げる(CPU の ExpandGatheredBlocks → ExpandWantedPages)→ 印を付け直す → 取る → 書く ---
        gatherConstants(1);
        RecordGatherPass(list, debugRing, GatherMark, groups);
        m_constants.external = layers;
        RecordTreePass(list, debugRing, PassExpand, 1);
        gatherConstants(0);
        RecordGatherPass(list, debugRing, GatherFill, groups);
        RecordGatherPass(list, debugRing, GatherMark, groups);
        RecordGatherPass(list, debugRing, GatherAssign, 1);
        RecordGatherPass(list, debugRing, GatherWrite, groups);
        RestoreExternal(saved);
        BindRoot(list, debugRing);  // 続く段(パイプラインだけ替えて投げる所がある)へ元の結び先を

        return true;
    }

    std::optional<NestGatherReport> GpuMultires::ReadGatherReport(uint32_t field) const {
        const std::optional<uint32_t> entry = CarriedEntry(field);
        if (!entry)
            return std::nullopt;

        std::vector<uint32_t> storeWords(ExternalStoreWords());
        if (!gpu::ReadBuffer(m_layerReadback.Get(), std::as_writable_bytes(std::span(storeWords))))
            return std::nullopt;

        const auto region = std::span<const uint32_t>(storeWords).subspan(FieldRegionStart());
        const uint32_t store = region[MfRegionTableAddress(*entry, MF_TABLE_STORE)];

        return GpuTreeGatherReport(region.subspan(store, MF_HEADER_WORDS));
    }

    void GpuMultires::RecordExpandPages(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        // --- 頁を配る(枠の順)→ 埋めて刻む(Work Graph の GPU の入力)---
        RecordExpandPass(list, debugRing);
        ID3D12Resource* graphInput = m_buffers[BufferGraphInput].Get();
        const D3D12_RESOURCE_BARRIER toInput = gpu::Transition(graphInput, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &toInput);
        SetActivityProgram(list);
        BindRoot(list, debugRing);
        gpu::WorkGraph::DispatchFromGpu(list, graphInput->GetGPUVirtualAddress() + GRAPH_INPUT_EXPAND_HEADER);
        UavBarrier(list);
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(graphInput, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);
    }

    // 表の語を世界の端 edges で作り直す(T-0773)。写すのは次の BindRoot(T-0410 と同じ)
    bool GpuMultires::UpdateTableWords(const MultiresWorldEdges& edges) {
        std::vector<uint32_t> words = MakeMultiresTableWords(m_ruleIndex, m_phases, edges);
        if (words == m_tableWords)
            return true;

        ComPtr<ID3D12Device> device;
        if (!m_tables[TABLE_WORDS].buffer || FAILED(m_tables[TABLE_WORDS].buffer->GetDevice(IID_PPV_ARGS(&device))))
            return false;

        gpu::ResidentBuffer resident = gpu::CreateResidentBuffer(device.Get(), std::as_bytes(std::span(words)));
        if (!resident.Valid()) {
            Log(Channel::Gpu, Level::Error, "世界の端の表の語のバッファを作れない");
            return false;
        }

        m_retiredTables.push_back(m_tables[TABLE_WORDS].buffer);
        m_retiredTables.push_back(m_tables[TABLE_WORDS].upload);
        m_tables[TABLE_WORDS] = std::move(resident);
        m_tablesPending[TABLE_WORDS] = true;
        m_edges = edges;
        m_tableWords = std::move(words);

        return true;
    }

    // --- 外のバッファとパイプライン ---

    // 反応表の差し替え(T-0194): BindRoot が記録のたびに結ぶので、持ち替えるだけで次の結び付けから効く(写しもその時。T-0410)
    std::expected<std::vector<ComPtr<ID3D12Resource>>, std::string> GpuMultires::ReplaceTable(
        const BakedReactionTable& table) {
        ComPtr<ID3D12Device> device;
        if (!m_tables[0].buffer || FAILED(m_tables[0].buffer->GetDevice(IID_PPV_ARGS(&device))))
            return std::unexpected("反応の表のバッファが無い");

        // 表の語は新しい表の索引と相の表 + 今の世界の端
        std::vector<uint32_t> ruleIndex = table.ruleIndex;
        std::vector<CvSpeciesPhase> phases = MakeSpeciesPhases(table);
        std::vector<uint32_t> words = MakeMultiresTableWords(ruleIndex, phases, m_edges);
        std::array<gpu::ResidentBuffer, TABLE_COUNT> tables = CreateTables(device.Get(), table, words);
        if (!std::ranges::all_of(tables, &gpu::ResidentBuffer::Valid))
            return std::unexpected("差し替える反応の表のバッファを作れない");

        // 前の表と、その写しの元(まだ写していないかもしれないリストが読む)を返す
        std::vector<ComPtr<ID3D12Resource>> retired;
        for (const gpu::ResidentBuffer& resident : m_tables) {
            retired.push_back(resident.buffer);
            retired.push_back(resident.upload);
        }

        m_tables = std::move(tables);
        m_tablesPending.fill(true);
        m_ruleIndex = std::move(ruleIndex);
        m_phases = std::move(phases);
        m_tableWords = std::move(words);

        return retired;
    }

    void GpuMultires::SetExternalViews(D3D12_GPU_VIRTUAL_ADDRESS first, D3D12_GPU_VIRTUAL_ADDRESS second) {
        m_externalViews = {first, second};
    }

    void GpuMultires::RecordExternalDispatch(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                             ID3D12PipelineState* pipeline, uint32_t groupCount,
                                             const std::array<uint32_t, 4>& external) {
        m_constants.external = external;

        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(pipeline);
        BindRoot(list, debugRing);
        list->Dispatch(groupCount, 1, 1);
        UavBarrier(list);
    }

    void GpuMultires::RecordExternalDispatches(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                               ID3D12PipelineState* pipeline,
                                               std::span<const ExternalDispatch> dispatches) {
        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(pipeline);
        for (const ExternalDispatch& dispatch : dispatches) {
            m_constants.external = dispatch.external;
            m_externalViews[1] = dispatch.second;
            BindRoot(list, debugRing);
            list->Dispatch(dispatch.groupCount, 1, 1);
        }

        UavBarrier(list);
    }

    // --- 読み戻しと計測 ---

    void GpuMultires::RecordReadback(ID3D12GraphicsCommandList10* list) {
        // 状態と索引(要求・途中の値・伝導の作業場・GPU の入力は読まない)
        for (uint32_t i = 0; i <= BufferLedger; ++i)
            gpu::RecordCopyToReadback(list, m_buffers[i].Get(), m_readbacks[i].Get());

        gpu::RecordCopyToReadback(list, m_activity[m_activityCurrent].Get(), m_activityReadback.Get());
        if (HasExternalStore())
            gpu::RecordCopyToReadback(list, m_layerBuffer.Get(), m_layerReadback.Get());

        if (m_timestampCount > 0) {
            list->ResolveQueryData(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, m_timestampCount,
                                   m_timestampReadback.Get(), 0);
        }
    }

    bool GpuMultires::Read(MultiresNest& nest) const {
        if (nest.blocks.size() != m_blockCapacity || nest.index.size() != m_capacity.indexEntries)
            nest = MakeMultiresNest(m_capacity);

        std::vector<uint32_t> treeWords(BufferSizes()[BufferTreeWords] / sizeof(uint32_t));
        std::vector<RxCell> cells(DenseCellCount(nest));
        const std::array<std::span<std::byte>, BufferLedger + 1> destinations = {
            std::as_writable_bytes(std::span(nest.blocks)),    std::as_writable_bytes(std::span(cells)),
            std::as_writable_bytes(std::span(nest.fractions)), std::as_writable_bytes(std::span(nest.counters)),
            std::as_writable_bytes(std::span(treeWords)),      std::as_writable_bytes(std::span(nest.freeFractions)),
            std::as_writable_bytes(std::span(nest.ledger))};
        for (uint32_t i = 0; i < destinations.size(); ++i) {
            if (!gpu::ReadBuffer(m_readbacks[i].Get(), destinations[i]))
                return false;
        }

        StoreDenseCellImage(nest, cells);

        // --- u6 を CPU の配列に分ける(取り合いの印は読まない: 要求の処理の外では全部 MR_NO_CLAIM)---
        const uint32_t worldBlocks = m_capacity.worldBlocks;
        const auto words = std::span(treeWords);
        const auto index = words.subspan(size_t{worldBlocks} * 2, m_capacity.indexEntries);
        const auto freePages = words.subspan((size_t{worldBlocks} * 2) + m_capacity.indexEntries, m_capacity.pages);
        std::ranges::copy(words.first(worldBlocks), nest.freeBlocks.begin());
        std::ranges::copy(freePages, nest.freeBlocks.begin() + worldBlocks);
        std::ranges::copy(index, nest.index.begin());
        ReadOverflow(words, nest);

        // --- 層(層の頁を持つ世界は GPU の層が真実。T-1221)と欄の区画(載せた欄は GPU が真実。T-1252)---
        if (!HasExternalStore())
            return true;

        std::vector<uint32_t> storeWords(ExternalStoreWords());
        if (!gpu::ReadBuffer(m_layerReadback.Get(), std::as_writable_bytes(std::span(storeWords))))
            return false;

        if (m_layerCapacity > 0)
            ApplyGpuLayerImage(nest, std::span(storeWords).first(LayerStoreWords()), m_layerCapacity);

        const auto region = std::span<const uint32_t>(storeWords).subspan(FieldRegionStart());
        if (m_fieldPages > 0 && region[0] > 0 && GpuCarriedFieldCount(nest) == region[0])
            ApplyGpuFieldRegion(nest, region);

        return true;
    }

    std::optional<GpuMultires::ActivitySeeds> GpuMultires::ReadSeeds() const {
        std::vector<std::byte> bytes(ActivityBytes());
        if (!gpu::ReadBuffer(m_activityReadback.Get(), bytes))
            return std::nullopt;

        ActivityHeader header{};
        std::memcpy(&header, bytes.data(), sizeof(header));
        const uint32_t capacity = MrActivityCapacity(m_capacity.worldBlocks);
        if (header.input.NumRecords == 0 || header.input.NumRecords > capacity)
            return std::nullopt;

        ActivitySeeds seeds{.slots = std::vector<uint32_t>(header.input.NumRecords - 1), .dropped = header.dropped};
        std::memcpy(seeds.slots.data(), bytes.data() + sizeof(header) + sizeof(uint32_t),
                    seeds.slots.size() * sizeof(uint32_t));
        std::ranges::sort(seeds.slots);
        const auto duplicates = std::ranges::unique(seeds.slots);
        seeds.slots.erase(duplicates.begin(), duplicates.end());

        return seeds;
    }

    void GpuMultires::RecordTimestamp(ID3D12GraphicsCommandList10* list, uint32_t index) {
        if (index >= MAX_TIMESTAMPS)
            return;

        list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
        m_timestampCount = std::max(m_timestampCount, index + 1);
    }

    std::optional<uint32_t> GpuMultires::ReadLayerShortage() const {
        if (m_layerCapacity == 0)
            return 0u;

        std::vector<uint32_t> layerWords(LayerStoreWords());
        if (!gpu::ReadBuffer(m_layerReadback.Get(), std::as_writable_bytes(std::span(layerWords))))
            return std::nullopt;

        return layerWords[MrLayerShortageAddress(static_cast<uint32_t>(PageCount()), m_layerCapacity)];
    }

    std::vector<uint64_t> GpuMultires::ReadTimestamps(uint32_t count) const {
        std::vector<uint64_t> ticks(std::min(count, m_timestampCount));
        if (!gpu::ReadBuffer(m_timestampReadback.Get(), std::as_writable_bytes(std::span(ticks))))
            ticks.clear();

        return ticks;
    }

}  // namespace bicameral::sim
