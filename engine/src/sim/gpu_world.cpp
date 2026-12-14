// gpu_world.cpp — 新しい世界の骨組み GpuWorld(gpu_world.h。R-6・T-1434・T-1436・ADR-0557・ADR-0561)。段は shaders/sim/gpu_world.hlsl。
#include "sim/gpu_world.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <iterator>
#include <ranges>
#include <tuple>
#include <type_traits>
#include <utility>

#include "common/view_volume.hlsli"
#include "core/log.h"
#include "gpu/resources.h"
#include "sim/cell_edit.h"
#include "sim/multires_nest_internal.h"
#include "sim/multires_state.h"
#include "sim/species_remap.h"
#include "sim/world_command.h"
#include "sim/world_layout.h"
#include "sim/world_query.h"

namespace bicameral::sim {

    namespace {

        constexpr uint64_t SUMMARY_BYTES = uint64_t{gpuworld::GW_SUMMARY_WORDS} * 4;
        constexpr uint64_t FRAME_SUMMARY_BYTES = SUMMARY_BYTES * GpuWorld::MAX_TICKS_PER_FRAME;
        constexpr uint64_t FRAME_COMMAND_BYTES = uint64_t{GpuWorld::COMMAND_CAPACITY} * COMMAND_BYTES;
        // 始め・単位ごとの終わり・リストの終わり・刻みごとの要約の段の始め(SUMMARY_STAMP_BASE から)・
        // 刻みごとの器の段の終わり(CELL_PAGE_STAMP_BASE から。器を持つ世界だけ。T-1566)
        constexpr uint32_t SUMMARY_STAMP_BASE = GpuWorld::MAX_UNITS_PER_FRAME + 2;
        constexpr uint32_t CELL_PAGE_STAMP_BASE = SUMMARY_STAMP_BASE + GpuWorld::MAX_TICKS_PER_FRAME;
        constexpr uint32_t TIMESTAMPS_PER_SLOT = CELL_PAGE_STAMP_BASE + GpuWorld::MAX_TICKS_PER_FRAME;
        constexpr uint64_t EVENT_LIST_BYTES = uint64_t{gpuworld::GW_EVENT_LIST_WORDS} * 4;
        constexpr uint64_t EVENT_HEADER_BYTES = uint64_t{gpuworld::GW_EVENT_HEADER_WORDS} * 4;
        constexpr uint64_t LEDGER_MASK_BYTES = uint64_t{gpuworld::GW_LEDGER_MASK_WORDS} * 4;
        // 細かくする要求の写しの元(T-1557): 枠ごとに 256 KiB。1 組 = [数(先頭の 256 バイト)][要求の一覧] を 256 バイトに揃えて前から詰める
        // (箱 32³ の全部を 2 段細かくしても 1 刻みの組は 64 + 512 個の要求 + 見出し 16 個 ≒ 27 KiB)
        constexpr uint64_t REFINE_UPLOAD_BYTES = uint64_t{256} * 1024;
        constexpr uint64_t REFINE_HEADER_BYTES = 256;

        // 見る体積は描画の抽出の並び(common/view_volume.hlsli の ViewVolume*。T-1500・T-1564・T-1572): 1 辺 N の区画の先頭が同じ = 窓の描画がそのまま読む。
        // 並び(セル 4 語・4³ のブロックの印・物の欄)の語の数(1 辺 64。覗きの欄は D-724 で消した。R-13a-3・T-1587)
        static_assert(ViewVolumeWords(64) == (64 * 64 * 64 * 4) + (16 * 16 * 16) + (16 + (64 * 16)));
        constexpr uint32_t REGION_ITEMS_PER_GROUP = gpuworld::GW_GROUP_THREADS * gpuworld::GW_REGION_ITEMS_PER_THREAD;
        constexpr uint32_t MAX_REGION_ITEMS = 65535 * REGION_ITEMS_PER_GROUP;  // 1 回の起動のグループの数の上限
        constexpr uint32_t MAX_LOGGED_DEBUG_MESSAGES = 32;
        constexpr uint64_t RING_BYTES = uint64_t{gpuworld::GW_RING_WORDS} * 4;
        constexpr uint64_t RING_HEADER_BYTES = uint64_t{gpuworld::GW_RING_HEADER_WORDS} * 4;
        static_assert(gpuworld::GW_COMMAND_WORDS * 4 == COMMAND_BYTES);
        static_assert(RING_HEADER_BYTES <= FRAME_SUMMARY_BYTES);  // 見出しを 0 にする元は要約の 0 の写しを使う
        static_assert(EVENT_HEADER_BYTES <= FRAME_SUMMARY_BYTES);

        // 刻みの中の位置(T-1513。1 刻み = GpuWorld::UNITS_PER_TICK 単位)
        struct UnitPosition {
            uint64_t tick = 0;
            uint32_t unit = 0;
        };

        // (tick, unit) から count 単位進めた所
        [[nodiscard]] constexpr UnitPosition AdvanceUnits(uint64_t tick, uint32_t unit, uint32_t count) {
            const uint64_t position = uint64_t{unit} + count;
            return {.tick = tick + (position / GpuWorld::UNITS_PER_TICK),
                    .unit = static_cast<uint32_t>(position % GpuWorld::UNITS_PER_TICK)};
        }

        // 刻みの中の単位 firstUnit から count 単位のうち、刻む単位(= 終える刻み・要約)の数
        [[nodiscard]] constexpr uint32_t TickUnitCount(uint32_t firstUnit, uint32_t count) {
            return ((firstUnit + count) / GpuWorld::UNITS_PER_TICK) - (firstUnit / GpuWorld::UNITS_PER_TICK);
        }

        // 要約 summaryIndex を書いた単位の、フレームの中の番号
        [[nodiscard]] constexpr uint32_t SummaryUnitIndex(uint32_t firstUnit, uint32_t summaryIndex) {
            return GpuWorld::TICK_UNIT - firstUnit + (summaryIndex * GpuWorld::UNITS_PER_TICK);
        }

        static_assert(GpuWorld::TICK_UNIT == GpuWorld::UNITS_PER_TICK - 1);  // 刻む単位は刻みの最後(要約は S(tick + 1))
        static_assert(TickUnitCount(0, 2) == 1 && TickUnitCount(1, 1) == 1 && TickUnitCount(0, 1) == 0 &&
                      TickUnitCount(1, 4) == 2 && SummaryUnitIndex(0, 0) == 1 && SummaryUnitIndex(1, 1) == 2);

        [[nodiscard]] constexpr uint32_t DivideUp(uint32_t value, uint32_t divisor) {
            return (value + divisor - 1) / divisor;
        }

        [[nodiscard]] uint64_t JoinWords(uint32_t low, uint32_t high) {
            return uint64_t{low} | (uint64_t{high} << 32);
        }

        // 要約の帳簿の量: 整数部の 2 語と余りの 2 語(GwJoinLevelAmount。T-1582・ADR-0619)
        [[nodiscard]] uint64_t JoinLevelWords(std::span<const uint32_t> summary, uint32_t wholeLow,
                                              uint32_t remainderLow) {
            return gpuworld::GwJoinLevelAmount(JoinWords(summary[wholeLow], summary[wholeLow + 1]),
                                               JoinWords(summary[remainderLow], summary[remainderLow + 1]));
        }

        void GlobalUavBarrier(ID3D12GraphicsCommandList10* list) {
            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

        // 写した後のバッファを UAV へ
        void CopiedToUav(ID3D12GraphicsCommandList10* list, ID3D12Resource* buffer) {
            const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &toUav);
        }

    }  // namespace

    // --- 刻みの要約の状態の部分と帳簿の量(T-1435。GPU の段と CPU の参照が同じ関数 = common/gpu_world.hlsli)---

    namespace {

        // GPU が語の並びのまま持つ区画(値の並びが連続で、ただの値の写しでよい型)。セルの区画は別(密な並び)
        template <typename Values>
        concept WordRegion = std::ranges::contiguous_range<Values> &&
                             std::is_trivially_copyable_v<std::ranges::range_value_t<Values>>;

        template <typename Values>
        std::vector<uint32_t> RegionWords(const Values& values) {
            const std::span<const std::byte> bytes = std::as_bytes(std::span(values));
            std::vector<uint32_t> words(bytes.size() / 4);
            std::memcpy(words.data(), bytes.data(), words.size() * 4);

            return words;
        }

        // 区画の CPU の大きさ(バイト)。GPU が同じ並びで持たない型は無し
        template <typename Values>
        std::optional<uint64_t> RegionBytes(const MultiresNest& nest, const Values& values) {
            if constexpr (std::is_same_v<Values, MultiresCellStore>)
                return uint64_t{DenseCellCount(nest)} * sizeof(reaction::RxCell);
            else if constexpr (WordRegion<Values>)
                return std::as_bytes(std::span(values)).size();
            else
                return std::nullopt;
        }

        // 区画ごとの値を一覧の順に混ぜる(状態のハッシュ)
        uint64_t CombineRegionHashes(std::span<const uint64_t> hashes) {
            uint64_t hash = 0;
            for (const uint64_t value : hashes)
                hash = fx::FxHashCombine(hash, value);

            return hash;
        }

        // 帳簿の物質の印(GW_LEDGER_MASK_WORDS 語。物質 s は印の語 s / 32 のビット s % 32): 液体 = 表の相が液体の物質・
        // 押す物質 = 表の押す物質の印(パッケージの pushed。D-701。T-1596)。物質の数は呼ぶ側が GW_LIQUID_MASK_WORDS × 32 以下に揃える
        std::vector<uint32_t> MakeLedgerMask(const BakedReactionTable& table) {
            std::vector<uint32_t> words(gpuworld::GW_LEDGER_MASK_WORDS);
            const size_t limit = std::min(table.species.size(), size_t{gpuworld::GW_LIQUID_MASK_WORDS} * 32);
            const size_t liquidCount = std::min(limit, table.speciesPhase.size());
            for (size_t species = 0; species < liquidCount; ++species) {
                if (table.speciesPhase[species] == SpeciesPhase::Liquid)
                    words[species / 32] |= 1u << (species % 32);
            }

            const size_t pushedCount = std::min(limit, table.speciesPushed.size());
            for (size_t species = 0; species < pushedCount; ++species) {
                if (table.speciesPushed[species] != 0)
                    words[gpuworld::GW_PUSHED_MASK_BASE + (species / 32)] |= 1u << (species % 32);
            }

            return words;
        }

        // 見る物質 species(表 from の ID)の、表 to の ID(名前で追う。0・消えた物質は 0 = 無し。T-1542)
        uint32_t FollowSpecies(const BakedReactionTable& from, const BakedReactionTable& to, uint32_t species) {
            if (species == 0 || species >= from.speciesNames.size())
                return 0;

            return to.SpeciesId(from.speciesNames[species]);
        }

        // GwMarkedAmount の印の約束(CPU)。words = 帳簿の印の 1 つ(GW_LIQUID_MASK_WORDS 語)
        struct LedgerMaskView {
            std::span<const uint32_t> words;

            [[nodiscard]] bool Marked(uint32_t species) const {
                return species / 32 < words.size() && ((words[species / 32] >> (species % 32)) & 1u) != 0;
            }
        };

        uint64_t HashCells(std::span<const reaction::RxCell> cells) {
            std::array<uint32_t, 2> lanes{};
            for (uint32_t position = 0; position < cells.size(); ++position) {
                for (uint32_t lane = 0; lane < lanes.size(); ++lane)
                    lanes[lane] += gpuworld::GwRegionCellHash(lane, position, cells[position]);
            }

            return JoinWords(lanes[0], lanes[1]);
        }

        uint64_t HashWords(std::span<const uint32_t> words) {
            std::array<uint32_t, 2> lanes{};
            for (uint32_t position = 0; position < words.size(); ++position) {
                for (uint32_t lane = 0; lane < lanes.size(); ++lane)
                    lanes[lane] += gpuworld::GwRegionWordHash(lane, position, words[position]);
            }

            return JoinWords(lanes[0], lanes[1]);
        }

    }  // namespace

    std::expected<GpuWorldNestSummary, std::string> SummarizeGpuWorldNest(const MultiresNest& nest,
                                                                          const BakedReactionTable& table,
                                                                          std::span<const uint64_t> bodyEnergies) {
        GpuWorldNestSummary summary;
        std::string missing;
        VisitNestState(nest, [&](const NestStateRegion& region, const auto& values) {
            using Values = std::remove_cvref_t<decltype(values)>;
            if (!region.hashed)
                return;

            if constexpr (std::is_same_v<Values, MultiresCellStore>) {
                summary.regionNames.push_back(region.name);
                summary.regionHashes.push_back(HashCells(DenseCellImage(nest)));
            } else if constexpr (WordRegion<Values>) {
                summary.regionNames.push_back(region.name);
                summary.regionHashes.push_back(HashWords(RegionWords(values)));
            } else {
                missing = region.name;
            }
        });

        if (!missing.empty())
            return std::unexpected(std::format("区画 {} は GPU に同じ並びで無い", missing));

        summary.stateHash = CombineRegionHashes(summary.regionHashes);

        // --- 帳簿の量(本物のブロックのセル。一様なブロックは 512 セルに広げて数える = GPU の LoadBlockCell と同じ)。
        //     GPU の段と同じくスレッド GW_GROUP_THREADS 個ぶんの塊ごとにレベル 0 の単位の整数部と余りに分けて足す
        //     (GwSplitLevelAmount。細かいレベルを 8^レベル 倍に数えない。T-1582・ADR-0619)。押す物質は液体と同じ(T-1596)---
        const std::vector<uint32_t> mask = MakeLedgerMask(table);
        const std::span<const uint32_t> maskWords(mask);
        const LedgerMaskView liquidView{.words = maskWords.first(gpuworld::GW_LIQUID_MASK_WORDS)};
        const LedgerMaskView pushedView{
            .words = maskWords.subspan(gpuworld::GW_PUSHED_MASK_BASE, gpuworld::GW_LIQUID_MASK_WORDS)};
        gpuworld::GwLevelAmount energy{.whole = 0, .remainder = 0};
        gpuworld::GwLevelAmount liquid{.whole = 0, .remainder = 0};
        gpuworld::GwLevelAmount pushed{.whole = 0, .remainder = 0};
        for (uint32_t slot = 0; slot < nest.blocks.size(); ++slot) {
            if (nest.blocks[slot].kind != multires::MR_BLOCK_REAL)
                continue;

            ++summary.realBlocks;
            const auto level = static_cast<uint32_t>(nest.blocks[slot].level);
            for (uint32_t thread = 0; thread < gpuworld::GW_GROUP_THREADS; ++thread) {
                uint64_t threadEnergy = 0;
                uint64_t threadLiquid = 0;
                uint64_t threadPushed = 0;
                for (uint32_t index = thread; index < multires::MR_BLOCK_CELLS; index += gpuworld::GW_GROUP_THREADS) {
                    const reaction::RxCell cell = LoadNestCell(nest, slot, index);
                    threadEnergy += static_cast<uint64_t>(cell.energy);
                    threadLiquid += gpuworld::GwMarkedAmount(liquidView, cell);
                    threadPushed += gpuworld::GwMarkedAmount(pushedView, cell);
                }

                const gpuworld::GwLevelAmount energyParts = gpuworld::GwSplitLevelEnergy(
                    static_cast<int64_t>(threadEnergy), level);
                const gpuworld::GwLevelAmount liquidParts = gpuworld::GwSplitLevelAmount(threadLiquid, level);
                const gpuworld::GwLevelAmount pushedParts = gpuworld::GwSplitLevelAmount(threadPushed, level);
                energy.whole += energyParts.whole;
                energy.remainder += energyParts.remainder;
                liquid.whole += liquidParts.whole;
                liquid.remainder += liquidParts.remainder;
                pushed.whole += pushedParts.whole;
                pushed.remainder += pushedParts.remainder;
            }
        }

        summary.energy = gpuworld::GwJoinLevelAmount(energy.whole, energy.remainder);
        summary.liquidAmount = gpuworld::GwJoinLevelAmount(liquid.whole, liquid.remainder);
        summary.pushedAmount = gpuworld::GwJoinLevelAmount(pushed.whole, pushed.remainder);

        // --- 体のエネルギー(口だけ。T-1596・ADR-0622): 体ごとの帳簿の合計の和(mJ の和の mod 2^64。丸めなし)---
        for (const uint64_t body : bodyEnergies)
            summary.bodyEnergy += body;

        return summary;
    }

    // --- 初めの世界 ---

    namespace {

        // 組み立ての格子から箱の根を置く(根のセル 1 つ = 格子のセル 1 つ。sim::PlaceLayoutRootBlock と同じ LayoutCellAt の読み方)。
        // コマンドは頁のセルにだけ当たるので、どの根も頁を持たせる: 1 つだけ違うセルで置いてすぐ戻す(MakeLabBoxNest と同じ)
        MultiresNest MakeLayoutBoxNest(const BakedReactionTable& table, const GpuWorldOptions& options) {
            const lab::LabBoxShape shape = options.shape;
            const std::array<uint32_t, 3>& box = options.boxOriginCells;
            MultiresNest nest = MakeMultiresNest(LabBoxCapacity(table, shape));
            std::vector<reaction::RxCell> cells(multires::MR_BLOCK_CELLS);
            for (uint32_t rootZ = 0; rootZ < shape.rootsZ; ++rootZ) {
                for (uint32_t rootY = 0; rootY < shape.rootsY; ++rootY) {
                    for (uint32_t rootX = 0; rootX < shape.rootsX; ++rootX) {
                        const uint32_t originX = rootX * LAB_BOX_EDGE;
                        const uint32_t originY = rootY * LAB_BOX_EDGE;
                        const uint32_t originZ = rootZ * LAB_BOX_EDGE;
                        for (uint32_t index = 0; index < multires::MR_BLOCK_CELLS; ++index) {
                            cells[index] = LayoutCellAt(table.worldLayout, box[0] + originX + multires::MrCellX(index),
                                                        box[1] + originY + multires::MrCellY(index),
                                                        box[2] + originZ + multires::MrCellZ(index))
                                               .cell;
                        }

                        const reaction::RxCell first = cells[0];
                        const reaction::RxCell empty = reaction::RxMakeEmptyCell(0);
                        cells[0] = multires::MrSameCell(first, empty) ? reaction::RxMakeEmptyCell(1) : empty;
                        const uint32_t slot = PlaceRootBlock(nest, originX, originY, originZ, cells);
                        FX_ASSERT(slot == lab::LabRootSlot(shape, rootX, rootY, rootZ) &&
                                  !multires::MrIsUniform(nest.blocks[slot]));
                        nest_detail::StoreCellAt(nest, slot, 0, first);
                    }
                }
            }

            EnableRefineCellPlacement(nest, table);  // MakeLabBoxNest と同じ(細かくする時の寄せ方。T-1188)

            return nest;
        }

    }  // namespace

    MultiresNest MakeGpuWorldNest(const BakedReactionTable& table, const GpuWorldOptions& options) {
        if (options.start == GpuWorldStart::Layout)
            return MakeLayoutBoxNest(table, options);

        return MakeLabBoxNest(table, options.shape);
    }

    // --- 作る ---

    GpuWorld::GpuWorld(BakedReactionTable table, GpuLabBox box, gpu::DebugRing ring, MultiresNest initial,
                       const GpuWorldOptions& options)
        : m_table(std::move(table)),
          m_box(std::move(box)),
          m_viewSpecies(options.viewSpecies),
          m_ring(std::move(ring)),
          m_options(options),
          m_initial(std::move(initial)) {}

    std::expected<std::unique_ptr<GpuWorld>, std::string> GpuWorld::Create(ID3D12Device5* device,
                                                                           const BakedReactionTable& table,
                                                                           const GpuWorldOptions& options) {
        const lab::LabBoxShape shape = options.shape;
        // 根は x・y・z に違う数だけ並べてよい(T-1558)。細かくする枠を持てば細かくする印を当てる(T-1557)
        if (!lab::LabShapeValid(shape))
            return std::unexpected("GpuWorld の箱は根を 1〜4 個ずつ並べた形だけ");

        // 見る体積(T-1500): 箱が入る・活性の印のブロックで割り切れる・段の定数の 8 bit に収まる
        const uint32_t view = options.viewCellsPerSide;
        const std::array<uint32_t, 3> boxCells = GpuWorldBoxCells(shape);
        bool boxInView = true;
        for (size_t axis = 0; axis < boxCells.size(); ++axis)
            boxInView = boxInView && options.boxOriginCells.at(axis) + boxCells.at(axis) <= view;

        if (view != 0 && (view > gpuworld::GW_VIEW_MAX_SIDE || view % VIEW_VOLUME_BLOCK_EDGE != 0 || !boxInView)) {
            return std::unexpected(std::format("GpuWorld の見る体積 {}³ に箱(角 {}・{}・{}・{}×{}×{})が入らない", view,
                                               options.boxOriginCells[0], options.boxOriginCells[1],
                                               options.boxOriginCells[2], boxCells[0], boxCells[1], boxCells[2]));
        }

        auto box = GpuLabBox::Create(device, table, shape);
        if (!box)
            return std::unexpected(box.error());

        auto ring = gpu::DebugRing::Create(device, FRAME_SLOT_COUNT);
        if (!ring)
            return std::unexpected(ring.error());

        if (table.species.size() > size_t{gpuworld::GW_LIQUID_MASK_WORDS} * 32)
            return std::unexpected(
                "GpuWorld の要約の帳簿の印(液体・押す物質)に表の物質が入らない(GW_LIQUID_MASK_WORDS)");

        // --- ページの道(T-1652): 初めの世界の木からページの像を作り、プールと一様の値の数を決める ---
        GpuWorldOptions effective = options;
        MultiresNest initial = MakeGpuWorldNest(table, options);
        std::optional<GpuWorldPagesImage> pages;
        if (options.truth == GpuWorldTruth::Pages) {
            auto built = BuildGpuWorldPages(initial, table, shape, CELL_SIZE_MM, options.cellPages,
                                            options.uniformSlots);
            if (!built)
                return std::unexpected(built.error());

            effective.cellPages.poolPages = built->poolPages;
            effective.uniformSlots = built->uniformSlots;
            pages = std::move(*built);
        }

        std::unique_ptr<GpuWorld> world(
            new GpuWorld(table, std::move(*box), std::move(*ring), std::move(initial), effective));
        world->m_pagesInitial = std::move(pages);
        const bool pagesTruth = options.truth == GpuWorldTruth::Pages;
        if (!pagesTruth && !world->MakeStateRegions())
            return std::unexpected("GpuWorld の状態の区画を GPU の置き場に合わせられない(ログ)");

        if (!world->CreateResources(device))
            return std::unexpected("GpuWorld のバッファ・段を作れない");

        // Pages の道の区画はページの置き場(作った後に GPU の番地が決まる。T-1653)
        if (pagesTruth)
            world->MakePageStateRegions();

        // 物(T-1685。物の場面がある時だけ。gpu_world_objects.cpp)
        if (auto objects = world->CreateObjects(device); !objects)
            return std::unexpected(objects.error());

        return world;
    }

    bool GpuWorld::CreateResources(ID3D12Device5* device) {
        const auto enqueue = gpu::LoadShader("sim/gpu_world_enqueue.cso");
        const auto apply = gpu::LoadShader("sim/gpu_world_apply.cso");
        const auto summarize = gpu::LoadShader("sim/gpu_world_summarize.cso");
        const auto summarizeRegion = gpu::LoadShader("sim/gpu_world_summarize_region.cso");
        const auto extract = gpu::LoadShader("sim/gpu_world_extract.cso");
        if (!enqueue || !apply || !summarize || !summarizeRegion || !extract)
            return false;

        ID3D12RootSignature* root = m_box.Nest().RootSignature();
        m_enqueuePipeline = gpu::CreateComputePipeline(device, root, *enqueue);
        m_applyPipeline = gpu::CreateComputePipeline(device, root, *apply);
        m_summarizePipeline = gpu::CreateComputePipeline(device, root, *summarize);
        m_summarizeRegionPipeline = gpu::CreateComputePipeline(device, root, *summarizeRegion);
        m_extractPipeline = gpu::CreateComputePipeline(device, root, *extract);
        if (!m_enqueuePipeline || !m_applyPipeline || !m_summarizePipeline || !m_summarizeRegionPipeline ||
            !m_extractPipeline || !CreateAdoptPipeline(device))
            return false;

        // 固い物の印の段はエディタの時だけ(ゲームの実行では作らない。T-1441・D-733)
        if (m_options.viewSolidMark) {
            const auto extractSolid = gpu::LoadShader("sim/gpu_world_extract_solid.cso");
            if (!extractSolid)
                return false;

            m_extractSolidPipeline = gpu::CreateComputePipeline(device, root, *extractSolid);
            if (!m_extractSolidPipeline)
                return false;
        }

        m_commandRing = gpu::CreateBuffer(device, RING_BYTES, gpu::BufferKind::UnorderedAccess);
        if (!m_commandRing)
            return false;

        // --- 枠 ---
        for (FrameSlot& frame : m_slots) {
            if (FAILED(device->CreateCommandAllocator(m_options.listType, IID_PPV_ARGS(&frame.allocator))) ||
                FAILED(device->CreateCommandList1(0, m_options.listType, D3D12_COMMAND_LIST_FLAG_NONE,
                                                  IID_PPV_ARGS(&frame.list)))) {
                return false;
            }

            frame.commandUpload = gpu::CreateBuffer(device, FRAME_COMMAND_BYTES, gpu::BufferKind::Upload);
            frame.commands = gpu::CreateBuffer(device, FRAME_COMMAND_BYTES, gpu::BufferKind::UnorderedAccess);
            frame.summaries = gpu::CreateBuffer(device, FRAME_SUMMARY_BYTES, gpu::BufferKind::UnorderedAccess);
            frame.summaryReadback = gpu::CreateBuffer(device, FRAME_SUMMARY_BYTES, gpu::BufferKind::Readback);
            frame.timestampReadback = gpu::CreateBuffer(device, uint64_t{TIMESTAMPS_PER_SLOT} * 8,
                                                        gpu::BufferKind::Readback);
            frame.events = gpu::CreateBuffer(device, EVENT_LIST_BYTES, gpu::BufferKind::UnorderedAccess);
            frame.eventReadback = gpu::CreateBuffer(device, EVENT_LIST_BYTES, gpu::BufferKind::Readback);
            if (!frame.commandUpload || !frame.commands || !frame.summaries || !frame.summaryReadback ||
                !frame.timestampReadback || !frame.events || !frame.eventReadback) {
                return false;
            }

            if (m_options.shape.refineBlocks > 0) {
                frame.refineUpload = gpu::CreateBuffer(device, REFINE_UPLOAD_BYTES, gpu::BufferKind::Upload);
                if (!frame.refineUpload)
                    return false;
            }
        }

        // --- 見る体積の書き先・要約を 0 にする元・タイムスタンプ ---
        const uint32_t side = ViewCellsPerSide();
        const uint32_t solidMarkWords = m_options.viewSolidMark ? ViewVolumeSolidMarkWords(side) : 0;
        const uint64_t viewBytes = uint64_t{ViewVolumeWords(side) + solidMarkWords} * 4;
        for (ComPtr<ID3D12Resource>& view : m_views) {
            view = gpu::CreateBuffer(device, viewBytes, gpu::BufferKind::UnorderedAccess);
            if (!view)
                return false;
        }

        const std::vector<std::byte> zeros(FRAME_SUMMARY_BYTES);
        m_summaryZeros = gpu::CreateFilledUpload(device, zeros);

        // --- 帳簿の物質の印(液体・押す物質。最初のフレームで既定のヒープへ写す。毎刻み読むのでアップロードのヒープから直接読まない)---
        m_ledgerMaskWords = MakeLedgerMask(m_table);
        std::vector<std::byte> mask(LEDGER_MASK_BYTES);
        std::memcpy(mask.data(), m_ledgerMaskWords.data(), m_ledgerMaskWords.size() * 4);
        m_ledgerMaskUpload = gpu::CreateFilledUpload(device, mask);
        m_ledgerMask = gpu::CreateBuffer(device, LEDGER_MASK_BYTES, gpu::BufferKind::UnorderedAccess);
        if (!m_ledgerMaskUpload || !m_ledgerMask)
            return false;

        if (!CreatePageTruth(device) || !CreateCellPageStore(device) || !CreatePageSteps(device))
            return false;

        m_pagesInitial.reset();  // 写す元(アップロードのヒープ)に置いたので像は要らない

        const D3D12_QUERY_HEAP_DESC queryDesc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP,
                                              .Count = FRAME_SLOT_COUNT * TIMESTAMPS_PER_SLOT};
        if (!m_summaryZeros || FAILED(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&m_timestamps))))
            return false;

        return true;
    }

    // --- 保存点・表・見る体積 ---

    std::expected<void, std::string> GpuWorld::CheckTableChange(const BakedReactionTable& from,
                                                                const BakedReactionTable& to) {
        if (to.species.size() > size_t{gpuworld::GW_LIQUID_MASK_WORDS} * 32 || to.species.size() > 0xFFFFu)
            return std::unexpected(
                std::format("GpuWorld の要約の帳簿の印・見る物質の欄に表の物質 {} 個が入らない", to.species.size()));

        // 物質の一覧が変わる表は、差し替えのティックに世界のセルを名前で付け替える(T-1542)
        if (to.speciesNames != from.speciesNames) {
            if (auto remap = BuildSpeciesRemap(from, to); !remap)
                return std::unexpected("物質を名前で付け替えられない: " + remap.error());
        }

        return {};
    }

    // 区画の一覧(VisitNestState)のうちハッシュに入る区画を、GPU の置き場(GpuMultires::StateRegionSpans)と大きさで突き合わせる
    bool GpuWorld::MakeStateRegions() {
        const GpuMultires& nest = m_box.Nest();
        bool matched = true;
        m_regions.clear();
        VisitNestState(std::as_const(m_initial), [&](const NestStateRegion& region, const auto& values) {
            using Values = std::remove_cvref_t<decltype(values)>;
            if (!region.hashed || !matched)
                return;

            const std::optional<uint64_t> bytes = RegionBytes(m_initial, values);
            StateRegion mapped{.name = region.name,
                               .readAs = std::is_same_v<Values, MultiresCellStore> ? gpuworld::GW_REGION_CELLS
                                                                                   : gpuworld::GW_REGION_WORDS,
                               .spans = nest.StateRegionSpans(region.name)};
            uint64_t gpuBytes = 0;
            for (const GpuMultires::StateSpan& span : mapped.spans)
                gpuBytes += span.bytes;

            const uint64_t itemBytes = mapped.readAs == gpuworld::GW_REGION_CELLS ? sizeof(reaction::RxCell) : 4;
            const bool fits = bytes && *bytes == gpuBytes && gpuBytes % itemBytes == 0 &&
                              std::ranges::all_of(mapped.spans,
                                                  [&](const GpuMultires::StateSpan& span) {
                                                      return span.bytes / itemBytes <= MAX_REGION_ITEMS;
                                                  }) &&
                              (mapped.readAs == gpuworld::GW_REGION_WORDS || mapped.spans.size() == 1);
            if (!fits || m_regions.size() == gpuworld::GW_SUMMARY_MAX_REGIONS) {
                Log(Channel::Sim, Level::Error,
                    "GpuWorld の区画 {} が GPU の置き場と合わない(CPU {} バイト・GPU {} バイト)", region.name,
                    bytes.value_or(0), gpuBytes);
                matched = false;
                return;
            }

            Log(Channel::Sim, Level::Debug, "GpuWorld の要約の区画 {}: {} バイト・置き場 {} 個", region.name, gpuBytes,
                mapped.spans.size());
            m_regions.push_back(std::move(mapped));
        });

        return matched;
    }

    std::vector<std::string> GpuWorld::SummarizedRegions() const {
        std::vector<std::string> names;
        for (const StateRegion& region : m_regions)
            names.push_back(region.name);

        return names;
    }

    std::array<uint32_t, 3> GpuWorldBoxCells(lab::LabBoxShape shape) {
        return {LAB_BOX_EDGE * shape.rootsX, LAB_BOX_EDGE * shape.rootsY, LAB_BOX_EDGE * shape.rootsZ};
    }

    uint32_t GpuWorld::ViewCellsPerSide() const {
        // 箱を囲む立方体(箱の外の所は空 = 活性の印 0。見る体積の口は 1 辺の N³ のまま。T-1558)
        return m_options.viewCellsPerSide != 0 ? m_options.viewCellsPerSide
                                               : std::ranges::max(GpuWorldBoxCells(m_options.shape));
    }

    std::array<uint32_t, 3> GpuWorld::BoxOffsetInView() const {
        return m_options.viewCellsPerSide != 0 ? m_options.boxOriginCells : std::array<uint32_t, 3>{};
    }

    WorldViewVolume GpuWorld::ViewVolume() const {
        // 見る体積が箱と同じなら原点は箱の角、別に決めたなら世界の原点
        const std::array<uint32_t, 3>& box = m_options.boxOriginCells;
        const bool atBox = m_options.viewCellsPerSide == 0;
        const auto mm = [&](uint32_t cell) {
            return atBox ? int64_t{cell} * CELL_SIZE_MM : 0;
        };
        return {.originMm = {.x = mm(box[0]), .y = mm(box[1]), .z = mm(box[2])},
                .cellSizeMm = CELL_SIZE_MM,
                .cellsPerSide = ViewCellsPerSide(),
                .targetCount = VIEW_TARGET_COUNT,
                .solidMark = m_options.viewSolidMark};
    }

    // --- フレームを記録する ---

    // 前のティックの境界 (E − 1, 0) が単位の中にあり、書き先が別か(T-1593。E = 単位の後ろのカーソルの刻み)
    bool GpuWorld::PreviousExtractionFits(const WorldFrameInput& input) const {
        const uint64_t endTick = AdvanceUnits(input.firstTick, input.firstUnit, input.unitCount).tick;
        const bool startsBefore = endTick >= 1 && (input.firstTick < endTick - 1 ||
                                                   (input.firstTick == endTick - 1 && input.firstUnit == 0));

        return input.extract && startsBefore && input.previousExtractionTarget < VIEW_TARGET_COUNT &&
               input.previousExtractionTarget != input.extractionTarget;
    }

    bool GpuWorld::ValidateInput(uint32_t slot, const WorldFrameInput& input) const {
        const bool inRange = slot < FRAME_SLOT_COUNT && input.firstUnit < UNITS_PER_TICK &&
                             input.unitCount <= MAX_UNITS_PER_FRAME && input.extractionTarget < VIEW_TARGET_COUNT &&
                             input.commands.size() <= FreeCommandSlots();
        if (!inRange) {
            Log(Channel::Sim, Level::Error,
                "GpuWorld のフレームの入力が範囲外: slot {} 単位 {}+{} コマンド {} 書き先 {}", slot, input.firstUnit,
                input.unitCount, input.commands.size(), input.extractionTarget);
            return false;
        }

        if (input.extractPrevious && !PreviousExtractionFits(input)) {
            Log(Channel::Sim, Level::Error, "GpuWorld の前のティックの抽出が範囲外: 単位 ({}, {})+{} 書き先 {} / {}",
                input.firstTick, input.firstUnit, input.unitCount, input.previousExtractionTarget,
                input.extractionTarget);
            return false;
        }

        if (input.adoptFrom != nullptr) {
            if (auto source = CheckAdoptSource(input); !source) {
                Log(Channel::Sim, Level::Error, "GpuWorld のスナップショットの早送り: {}", source.error());
                return false;
            }
        }

        if (!ValidateSaveInput(input))
            return false;

        // 問い合わせはティックの境界で終わるフレームだけ・読み戻しの置き場は 1 つ(T-1529)
        const UnitPosition queryEnd = AdvanceUnits(input.firstTick, input.firstUnit, input.unitCount);
        const bool queryFree = m_querySlot == WORLD_NO_SAVE_POINT || m_querySlot == slot;
        if (!input.queries.empty() && (queryEnd.unit != 0 || !queryFree)) {
            Log(Channel::Sim, Level::Error,
                "GpuWorld の問い合わせ: ティックの途中(単位 {})か、前の問い合わせ(枠 {})をまだ読んでいない",
                queryEnd.unit, m_querySlot);
            return false;
        }

        // 差し替えはこのフレームに当てる単位がある刻みのものだけ(その刻みの当てる単位の前に当てる)
        // (続く差し替えは 1 つ前の表から替えられるか。当てる順 = ティックの順・同じティックは並びの順)
        const uint64_t firstApplyTick = NextApplyTick(input.firstTick, input.firstUnit);
        const UnitPosition end = AdvanceUnits(input.firstTick, input.firstUnit, input.unitCount);
        std::vector<const WorldTableSwap*> swaps;
        for (const WorldTableSwap& swap : input.tableSwaps) {
            if (swap.table != nullptr)
                swaps.push_back(&swap);
        }

        std::ranges::stable_sort(swaps, {}, &WorldTableSwap::tick);
        const BakedReactionTable* before = &m_table;
        for (const WorldTableSwap* swap : swaps) {
            const bool inFrame = swap->tick >= firstApplyTick && swap->tick < NextApplyTick(end.tick, end.unit);
            auto changeable = CheckTableChange(*before, *swap->table);
            if (!inFrame || !changeable) {
                Log(Channel::Sim, Level::Error, "GpuWorld の表の差し替え(刻み {})を当てられない: {}", swap->tick,
                    changeable ? std::string("フレームの外") : changeable.error());
                return false;
            }

            before = swap->table;
        }

        return true;
    }

    bool GpuWorld::TakeFrameCommands(FrameSlot& frame, const WorldFrameInput& input) {
        // --- 刻みを過ぎたコマンド(CPU の約束違反)はリングへ足さず、出来事に ---
        frame.cpuEvents.clear();
        frame.newCommands.clear();
        const uint64_t nextApplyTick = NextApplyTick(input.firstTick, input.firstUnit);
        std::optional<Command> previous = m_lastEnqueued;
        std::vector<Command> refines;
        for (const Command& command : input.commands) {
            if (command.targetTick < nextApplyTick) {
                frame.cpuEvents.push_back({.tick = input.firstTick,
                                           .type = WorldEventType::CommandLate,
                                           .rawType = command.type,
                                           .detail = command.type});
                continue;
            }

            // --- 世界の長さのコマンドは箱のセルの形へ(箱の外・押すは当てない = リングへ足さない。T-1500)---
            // Pages の道の置くは量を表のモル体積で直すので、コマンドの刻みに効いている表で(このフレームの差し替えを含む。T-1653)
            const BakedReactionTable* tableAtTick = &m_table;
            for (const WorldTableSwap& swap : input.tableSwaps) {
                if (swap.table != nullptr && swap.tick <= command.targetTick)
                    tableAtTick = swap.table;
            }

            // 押すは物を持つ世界だけ、世界の長さのままリングへ(物の座標は世界と同じ。当てるのは物の押す段 = T-1686)
            const bool push = command.type == WORLD_COMMAND_TYPE_PUSH && m_physics;
            const std::optional<Command> boxCommand = push ? std::optional<Command>{command}
                                                           : ToGpuWorldBoxCommand(command, m_options, *tableAtTick);
            if (!boxCommand)
                continue;

            // --- リングは (targetTick, sequence) の昇順(GPU は先頭から順に当て、刻みを超えたら止まる)---
            if (previous && !CommandPrecedes(*previous, command)) {
                Log(Channel::Sim, Level::Error,
                    "GpuWorld のコマンドの並びが不正: 刻み {} 番号 {}(前のコマンド {} / {})", command.targetTick,
                    command.sequence, previous->targetTick, previous->sequence);
                frame.cpuEvents.clear();
                frame.newCommands.clear();
                return false;
            }

            previous = command;

            // --- 細かくする印はリングへ入れず CPU に控える(T-1557。細かくする枠の無い箱では当てる所が無い = 捨てる)---
            if (boxCommand->type == lab::LAB_COMMAND_TYPE_REFINE) {
                if (m_options.shape.refineBlocks > 0)
                    refines.push_back(*boxCommand);

                continue;
            }

            frame.newCommands.push_back(*boxCommand);
        }

        m_refines.insert(m_refines.end(), refines.begin(), refines.end());

        return true;
    }

    std::optional<Command> ToGpuWorldBoxCommand(const Command& command, const GpuWorldOptions& options) {
        // 世界の点 → 箱のセル(箱の外は無し)
        constexpr uint32_t CELL_SIZE_MM = GpuWorld::CELL_SIZE_MM;
        const std::array<uint32_t, 3> boxCells = GpuWorldBoxCells(options.shape);
        const auto boxCellOf = [&](const WorldPointMm& point) -> std::optional<std::array<uint32_t, 3>> {
            const std::array<int64_t, 3> mm = {point.x, point.y, point.z};
            std::array<uint32_t, 3> cell{};
            for (size_t axis = 0; axis < 3; ++axis) {
                const int64_t relative = mm[axis] - (int64_t{options.boxOriginCells[axis]} * CELL_SIZE_MM);
                if (relative < 0 || relative / CELL_SIZE_MM >= int64_t{boxCells[axis]})
                    return std::nullopt;

                cell[axis] = static_cast<uint32_t>(relative / CELL_SIZE_MM);
            }

            return cell;
        };

        // --- つつく: 箱のセル ---
        if (const std::optional<WorldPointMm> point = DecodeWorldPoke(command)) {
            const auto cell = boxCellOf(*point);
            if (!cell)
                return std::nullopt;

            Command poke{.targetTick = command.targetTick,
                         .sequence = command.sequence,
                         .type = static_cast<uint16_t>(gpuworld::GW_COMMAND_TYPE_POKE_CELL),
                         .size = 12};
            std::ranges::copy(*cell, poke.payload.begin());
            return poke;
        }

        // --- 置く: 仮の世界と同じ形(長さ → セルは近い方へ丸める・量は 1 セルあたり。sim/probe_world の ToProbePlaceCommand)---
        if (const std::optional<WorldPlaceDecoded> decoded = DecodeWorldPlace(command)) {
            const WorldPlace& place = decoded->place;
            const auto cell = boxCellOf(place.center);
            if (!cell)
                return std::nullopt;

            const auto cells = [](uint32_t lengthMm) {
                return (lengthMm + (CELL_SIZE_MM / 2)) / CELL_SIZE_MM;
            };
            const bool cylinder = place.kind == WorldPlaceKind::Cylinder;
            const CellEditPlaceShape shape{.x = (*cell)[0],
                                           .y = (*cell)[1],
                                           .z = (*cell)[2],
                                           .radius = cells(place.size1Mm),
                                           .replace = place.replace,
                                           .temperatureMilliKelvin = place.temperatureMilliKelvin,
                                           .kind = static_cast<uint32_t>(place.kind),
                                           .size2 = cells(place.size2Mm),
                                           .size3 = cylinder ? place.axis : cells(place.size3Mm)};

            std::vector<SpeciesAmount> contents(decoded->count);
            const uint32_t read = std::min(decoded->count, WORLD_PLACE_MAX_SPECIES);
            for (uint32_t i = 0; i < read; ++i) {
                contents[i] = {
                    .species = decoded->amounts[i].species,
                    .amount = CellAmountFromDensity(decoded->amounts[i].micromolesPerCubicMeter, CELL_SIZE_MM)};
            }

            Command placed = MakeCellPlaceCommand(command.targetTick, command.sequence, shape, contents);
            placed.type = static_cast<uint16_t>(gpuworld::GW_COMMAND_TYPE_PLACE_CELLS);
            return placed;
        }

        // --- 押す: 箱のセルの形は無い(物を持つ世界は GpuWorld::TakeFrameCommands がそのままリングへ入れる。T-1686)---
        if (command.type == WORLD_COMMAND_TYPE_PUSH)
            return std::nullopt;

        return command;
    }

    std::optional<Command> ToGpuWorldBoxCommand(const Command& command, const GpuWorldOptions& options,
                                                const BakedReactionTable& table) {
        std::optional<Command> boxCommand = ToGpuWorldBoxCommand(command, options);
        if (options.truth == GpuWorldTruth::Tree || !boxCommand)
            return boxCommand;

        if (boxCommand->type == gpuworld::GW_COMMAND_TYPE_POKE_CELL)
            return boxCommand;

        if (boxCommand->type != gpuworld::GW_COMMAND_TYPE_PLACE_CELLS)
            return std::nullopt;  // 実験室の箱のコマンドは Pages の道ではまだ当てない(T-1653)

        // --- 置く: 量を µmol/m³ からレベル 0 のセルあたりの体積の単位へ(Q241 の仮。直す所は GpuWorldPlaceUnits 1 か所)---
        const std::optional<WorldPlaceDecoded> decoded = DecodeWorldPlace(command);
        if (!decoded)
            return std::nullopt;

        // payload の材料の行([物質][量の下位][量の上位])の物質ごとに、世界のコマンドの同じ物質の濃さから直す
        const uint32_t count = std::min(decoded->count, WORLD_PLACE_MAX_SPECIES);
        for (uint32_t entry = 0; entry < CELL_EDIT_PLACE_MAX_SPECIES; ++entry) {
            const uint32_t word = CELL_EDIT_PLACE_WORD_ENTRIES + (entry * CELL_EDIT_PLACE_WORDS_PER_ENTRY);
            const uint32_t species = boxCommand->payload.at(word);
            std::optional<uint32_t> units;
            for (uint32_t i = 0; i < count && species != 0; ++i) {
                if (decoded->amounts[i].species == species) {
                    units = GpuWorldPlaceUnits(table, species, decoded->amounts[i].micromolesPerCubicMeter,
                                               GpuWorld::CELL_SIZE_MM);
                }
            }

            boxCommand->payload.at(word + 1) = units.value_or(0);
            boxCommand->payload.at(word + 2) = 0;
        }

        boxCommand->type = static_cast<uint16_t>(gpuworld::GW_COMMAND_TYPE_PLACE_PAGE_CELLS);
        return boxCommand;
    }

    void GpuWorld::RetireQueuedTicks(uint64_t endTick) {
        const auto applied = std::ranges::find_if(
            m_queuedTicks, [&](const QueuedTick& queued) { return queued.targetTick >= endTick; });
        for (auto queued = m_queuedTicks.begin(); queued != applied; ++queued)
            m_queuedCommandCount -= queued->count;

        m_queuedTicks.erase(m_queuedTicks.begin(), applied);
    }

    ID3D12CommandList* GpuWorld::RecordFrame(uint32_t slot, const WorldFrameInput& input) {
        if (!ValidateInput(slot, input))
            return nullptr;

        FrameSlot& frame = m_slots[slot];
        frame.keepAlive.clear();  // この枠の前のリストは GPU が終えている(呼ぶ側の約束)
        ReadSaveStatus(frame);    // 呼ぶ側が読まなかった枠でも、写した保存点の失敗を落とさない
        frame.savedRow = WORLD_NO_SAVE_POINT;

        // 戻す・写すと待っていたコマンドは捨てる(呼ぶ側がその刻みからのコマンドを足し直す = 並びの確かめも初めから)
        if (input.restoreFrom != WORLD_NO_SAVE_POINT || input.adoptFrom != nullptr) {
            m_ringTail = 0;
            m_queuedTicks.clear();
            m_queuedCommandCount = 0;
            m_lastEnqueued.reset();
            m_refines.clear();
        }

        frame.refineUploadUsed = 0;  // この枠の前のリストは GPU が終えている(写しの元を前から使い直す)
        if (!TakeFrameCommands(frame, input))
            return nullptr;

        frame.firstTick = input.firstTick;
        frame.firstUnit = input.firstUnit;
        frame.unitCount = input.unitCount;
        frame.summaryCount = TickUnitCount(input.firstUnit, input.unitCount);

        if (FAILED(frame.allocator->Reset()) || FAILED(frame.list->Reset(frame.allocator.Get(), nullptr))) {
            Log(Channel::Sim, Level::Error, "GpuWorld のリストを記録し直せない(slot {})", slot);
            return nullptr;
        }

        ID3D12GraphicsCommandList10* list = frame.list.Get();
        list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * TIMESTAMPS_PER_SLOT);
        m_ring.RecordBegin(list);

        // --- 初めの箱(最初のフレームだけ)---
        if (!m_uploaded) {
            if (!m_box.RecordUpload(list, m_initial))
                return nullptr;

            RecordRingClear(list);
            list->CopyBufferRegion(m_ledgerMask.Get(), 0, m_ledgerMaskUpload.Get(), 0, LEDGER_MASK_BYTES);
            CopiedToUav(list, m_ledgerMask.Get());
            RecordPageTruthUpload(list);
            RecordObjectsUpload(list);
            if (m_cellPageSide) {
                list->CopyBufferRegion(m_cellPageSide.Get(), 0, m_cellPageSideUpload.Get(), 0, m_cellPageSideBytes);
                list->CopyBufferRegion(m_cellPageBundle.Get(), 0, m_cellPageBundleUpload.Get(), 0,
                                       m_cellPageBundleBytes);
                CopiedToUav(list, m_cellPageSide.Get());
                CopiedToUav(list, m_cellPageBundle.Get());
                list->CopyBufferRegion(m_cellCoarsen.Get(), 0, m_cellCoarsenUpload.Get(), 0, m_cellCoarsenBytes);
                CopiedToUav(list, m_cellCoarsen.Get());
            }
            m_uploaded = true;
            GlobalUavBarrier(list);
        }

        // --- スナップショットの早送り: 写す元の S(firstTick) をこの世界へ(セーブポイントの前 = 写した状態をそのまま写せる)---
        if (input.adoptFrom != nullptr) {
            if (!RecordAdopt(list, frame, *static_cast<const GpuWorld*>(input.adoptFrom)))
                return nullptr;

            ResetObjectsCursor(input.firstTick);
        }

        // --- 保存点: 戻す / 写す(単位とコマンドの前 = S(firstTick))---
        if (!RecordSavePoints(list, frame, input))
            return nullptr;

        if (!RecordEnqueue(list, frame))
            return nullptr;

        RecordSummaryClear(list, frame);
        if (!RecordUnits(list, slot, input))
            return nullptr;

        const UnitPosition end = AdvanceUnits(input.firstTick, input.firstUnit, input.unitCount);
        RetireQueuedTicks(NextApplyTick(end.tick, end.unit));
        if (input.extract)
            RecordExtract(list, slot, input);

        // --- 試験用: 世界の木を読み戻す(ReadState)---
        // 試験の ReadState と問い合わせ(T-1529)は同じ読み戻しの置き場(木を丸ごと)
        frame.queries.assign(input.queries.begin(), input.queries.end());
        if (input.readBodies || !frame.queries.empty()) {
            GlobalUavBarrier(list);
            m_box.RecordReadback(list);
            if (input.readBodies && m_physics)
                m_physics->RecordReadback(list);
        }

        m_querySlot = frame.queries.empty() ? m_querySlot : slot;

        m_box.Nest().SetExternalViews(0, 0);  // 枠のバッファを次のフレームの段に結んだままにしない
        RecordReadbacks(list, slot);
        if (FAILED(list->Close())) {
            Log(Channel::Sim, Level::Error, "GpuWorld のリストを閉じられない(slot {})", slot);
            return nullptr;
        }

        return list;
    }

    // 最初のフレーム: リングの見出し(先頭・末尾)を 0 に
    void GpuWorld::RecordRingClear(ID3D12GraphicsCommandList10* list) {
        list->CopyBufferRegion(m_commandRing.Get(), 0, m_summaryZeros.Get(), 0, RING_HEADER_BYTES);
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(m_commandRing.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);
    }

    // 新しいコマンドを枠の写しへ書き、GPU のリングの末尾へ足す(EnqueueWorldCommands)
    bool GpuWorld::RecordEnqueue(ID3D12GraphicsCommandList10* list, FrameSlot& frame) {
        if (frame.newCommands.empty())
            return true;

        void* mapped = nullptr;
        const D3D12_RANGE noRead{.Begin = 0, .End = 0};
        if (FAILED(frame.commandUpload->Map(0, &noRead, &mapped)))
            return false;

        const std::span<const Command> commands = frame.newCommands;
        std::memcpy(mapped, commands.data(), commands.size_bytes());
        frame.commandUpload->Unmap(0, nullptr);

        // 列のバッファは COMMON から COPY_DEST へ暗黙に上がる(バッファはリストの終わりに COMMON へ戻る)
        list->CopyBufferRegion(frame.commands.Get(), 0, frame.commandUpload.Get(), 0, commands.size_bytes());
        const D3D12_RESOURCE_BARRIER toUav = gpu::Transition(frame.commands.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);

        const auto count = static_cast<uint32_t>(commands.size());
        GpuMultires& nest = m_box.Nest();
        nest.SetExternalViews(m_commandRing->GetGPUVirtualAddress(), frame.commands->GetGPUVirtualAddress());
        nest.RecordExternalDispatch(list, m_ring.GpuAddress(), m_enqueuePipeline.Get(),
                                    DivideUp(count, gpuworld::GW_GROUP_THREADS), {count, m_ringTail, 0, 0});

        // --- CPU の側: 末尾・刻みごとの数・最後のコマンド ---
        m_ringTail += count;
        for (const Command& command : commands) {
            if (m_queuedTicks.empty() || m_queuedTicks.back().targetTick != command.targetTick)
                m_queuedTicks.push_back({.targetTick = command.targetTick});

            ++m_queuedTicks.back().count;
        }

        m_queuedCommandCount += count;
        m_lastEnqueued = commands.back();

        return true;
    }

    // 刻み tick のコマンドをリングの先頭から当てる(1 グループ 256 スレッド。ApplyWorldCommands)
    void GpuWorld::RecordApply(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint64_t tick) {
        GlobalUavBarrier(list);  // 前の段(Enqueue・前の刻みの要約)がリングとセルを読み書きし終える
        if (m_options.truth == GpuWorldTruth::Pages) {
            RecordPageApply(list, frame, tick);  // gpu_world_page_steps.cpp(T-1653)
            GlobalUavBarrier(list);
            return;
        }

        GpuMultires& nest = m_box.Nest();
        nest.SetExternalViews(m_commandRing->GetGPUVirtualAddress(), frame.events->GetGPUVirtualAddress());
        nest.RecordExternalDispatch(
            list, m_ring.GpuAddress(), m_applyPipeline.Get(), 1,
            {static_cast<uint32_t>(tick), static_cast<uint32_t>(tick >> 32), lab::LabPackShape(m_options.shape),
             static_cast<uint32_t>(m_table.species.size())});

        GlobalUavBarrier(list);  // 刻みの段が当てたセルを読む
    }

    // 細かくする印(T-1557・ADR-0614): 刻み tick の印を CPU の ApplyLabRefines と同じ組(LabRefineRounds = 段ごと・親の中の位置ごと)
    // にして、組ごとに要求を写して処理する(GpuLabBox::RecordTickFromBuffer と同じ順)。写しの元は枠のもの(前から詰める)なので、
    // 数フレームが GPU に載っていても前の枠の要求を上書きしない(GpuMultires の写しの枠 16 個を回す形は 1 本のリストの中だけ安全)
    bool GpuWorld::RecordRefines(ID3D12GraphicsCommandList10* list, FrameSlot& frame, uint64_t tick) {
        const auto end = std::ranges::find_if(m_refines,
                                              [&](const Command& refine) { return refine.targetTick > tick; });
        if (end == m_refines.begin())
            return true;

        std::vector<Command> now;
        std::copy_if(m_refines.begin(), end, std::back_inserter(now),
                     [&](const Command& refine) { return refine.targetTick == tick; });
        m_refines.erase(m_refines.begin(), end);

        const std::vector<std::vector<multires::MrRequest>> rounds = LabRefineRounds(now, m_options.shape);
        if (rounds.empty())
            return true;

        // --- 組ごとに [数][要求の一覧] を枠の写しの元へ ---
        void* mapped = nullptr;
        const D3D12_RANGE noRead{.Begin = 0, .End = 0};
        if (FAILED(frame.refineUpload->Map(0, &noRead, &mapped)))
            return false;

        std::vector<std::pair<uint64_t, uint32_t>> placed;  // 組の写しの元の場所と要求の数
        for (const std::vector<multires::MrRequest>& requests : rounds) {
            const uint64_t bytes = ((REFINE_HEADER_BYTES + requests.size() * sizeof(multires::MrRequest) + 255) / 256) *
                                   256;
            if (frame.refineUploadUsed + bytes > REFINE_UPLOAD_BYTES)
                break;

            auto* at = static_cast<std::byte*>(mapped) + frame.refineUploadUsed;
            const auto count = static_cast<uint32_t>(requests.size());
            std::memcpy(at, &count, sizeof(count));
            std::memcpy(at + REFINE_HEADER_BYTES, requests.data(), requests.size() * sizeof(multires::MrRequest));
            placed.emplace_back(frame.refineUploadUsed, count);
            frame.refineUploadUsed += bytes;
        }

        frame.refineUpload->Unmap(0, nullptr);
        if (placed.size() != rounds.size()) {
            Log(Channel::Sim, Level::Error,
                "GpuWorld の細かくする要求が 1 フレームの写しの元({} バイト)に入らない(刻み {})", REFINE_UPLOAD_BYTES,
                tick);
            return false;
        }

        // --- 組ごとに写して処理する(前の段 = 表の差し替え・前の刻みの要約がセルと木を読み書きし終えてから)---
        GlobalUavBarrier(list);
        GpuMultires& nest = m_box.Nest();
        for (const auto& [offset, count] : placed) {
            nest.RecordRequestsFrom(list, frame.refineUpload.Get(), offset, offset + REFINE_HEADER_BYTES, count);
            nest.RecordProcessRequests(list, m_ring.GpuAddress());
        }

        return true;
    }

    // 要約の欄と出来事のリストの見出しを 0 に
    void GpuWorld::RecordSummaryClear(ID3D12GraphicsCommandList10* list, FrameSlot& frame) {
        list->CopyBufferRegion(frame.summaries.Get(), 0, m_summaryZeros.Get(), 0, FRAME_SUMMARY_BYTES);
        list->CopyBufferRegion(frame.events.Get(), 0, m_summaryZeros.Get(), 0, EVENT_HEADER_BYTES);
        CopiedToUav(list, frame.summaries.Get());
        CopiedToUav(list, frame.events.Get());
    }

    // 単位ごと(T-1513): 単位 0 = 表の差し替え → リングからコマンドを当てる / 単位 1 = 刻む → 要約。単位ごとの終わりにタイムスタンプ
    bool GpuWorld::RecordUnits(ID3D12GraphicsCommandList10* list, uint32_t slot, const WorldFrameInput& input) {
        FrameSlot& frame = m_slots[slot];
        uint32_t summaryIndex = 0;
        const uint64_t endTick = AdvanceUnits(input.firstTick, input.firstUnit, input.unitCount).tick;
        for (uint32_t index = 0; index < input.unitCount; ++index) {
            const UnitPosition position = AdvanceUnits(input.firstTick, input.firstUnit, index);
            const uint64_t tick = position.tick;
            // 前のティックの境界 S(E − 1)(T-1593): その境界の単位の前 = 前のティックの刻む単位の後ろで見る体積へ。
            // 次の単位がセルを書く前に、見る体積の段の読みを終える
            if (input.extractPrevious && position.unit == 0 && tick + 1 == endTick) {
                RecordViewVolume(list, input.previousExtractionTarget, false);
                m_box.Nest().SetExternalViews(0, 0);
                GlobalUavBarrier(list);
            }

            if (position.unit == TICK_UNIT) {
                // (E, 1) から始めるフレーム: 前の段(足したコマンド・保存点の置き場)を読み書きし終えてから刻む
                if (index == 0)
                    GlobalUavBarrier(list);

                // ティックの初めにセルのページの器の段と C-6 の制御(器を持つ世界だけ。T-1565。gpu_world_cell_pages.cpp)
                if (m_cellPageSide) {
                    RecordCellPageTick(list, slot, summaryIndex, tick);
                    list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                   (slot * TIMESTAMPS_PER_SLOT) + CELL_PAGE_STAMP_BASE + summaryIndex);
                }

                // コマンドと細かくする印は単位 0 が当てたので、箱の刻みにはコマンドなしで(刻みの段は LabStepOptions)。
                // Pages の道は木を刻まず(木は真実ではない = T-1653)、ページの上の法則を回す(段 4a = 温度の伝導。T-1654)
                const bool treeTruth = m_options.truth == GpuWorldTruth::Tree;
                if (treeTruth && !m_box.RecordTickFromBuffer(list, m_ring.GpuAddress(), tick, {}, 0)) {
                    Log(Channel::Sim, Level::Error, "GpuWorld の刻み {} を記録できない", tick);
                    return false;
                }

                if (!treeTruth)
                    RecordPageConduct(list, tick);  // gpu_world_page_steps.cpp

                // 物の 1 刻みと物の状態のハッシュ(物を持つ世界だけ。T-1685)
                if (!RecordObjectsTick(list, slot, summaryIndex, tick))
                    return false;

                RecordSummarize(list, slot, summaryIndex++);
                list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                               (slot * TIMESTAMPS_PER_SLOT) + index + 1);
                continue;
            }

            for (const WorldTableSwap& swap : input.tableSwaps) {
                if (swap.table == nullptr || swap.tick != tick)
                    continue;

                if (!RecordTableChange(list, frame, *swap.table, true))
                    return false;

                m_tableSnapshot.reset();  // 次の保存点は新しい表の写しを持つ
            }

            if (!RecordRefines(list, frame, tick))
                return false;

            RecordObjectsCommands(list, tick);  // 押す(物を持つ世界だけ。セルの段がリングの先頭を進める前に。T-1686)
            RecordApply(list, frame, tick);
            list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, (slot * TIMESTAMPS_PER_SLOT) + index + 1);
        }

        return true;
    }

    // 表を替える(T-1542・ADR-0603): GPU の表 → (物質の一覧が変われば)世界の全部のセルを名前で付け替える → 見る物質を名前で追う
    // → 要約の帳簿の印(液体・押す物質)を写し直す。帳簿の列の数は作った時の表のまま(新しい物質の ID が列の外なら、改造の帳簿は帳簿の外の数に入る。
    // CPU の AddWorldLedgerBits も同じ)
    bool GpuWorld::RecordTableChange(ID3D12GraphicsCommandList10* list, FrameSlot& frame,
                                     const BakedReactionTable& table, bool remapCells) {
        std::optional<SpeciesRemap> remap;
        if (remapCells && table.speciesNames != m_table.speciesNames) {
            auto built = BuildSpeciesRemap(m_table, table);
            if (!built) {
                Log(Channel::Sim, Level::Error, "GpuWorld の物質を付け替えられない: {}", built.error());
                return false;
            }

            if (!built->identity)
                remap = std::move(*built);
        }

        auto retired = m_box.ReplaceTable(table);
        if (!retired) {
            Log(Channel::Sim, Level::Error, "GpuWorld の表を替えられない: {}", retired.error());
            return false;
        }

        frame.keepAlive.insert(frame.keepAlive.end(), retired->begin(), retired->end());

        // --- Pages の道: ページの面 A を付け替え・物質の印を写し直す(木は真実ではないので付け替えない。T-1653)---
        if (m_options.truth == GpuWorldTruth::Pages) {
            if (remap && !RecordPageRemap(list, frame, remap->newIds))
                return false;

            if (!RecordPageMasks(list, frame, table))
                return false;
        }

        // --- 世界のセル(一様の値と頁 = MultiresNest::cells の並び)を新しい表の ID へ(CPU の参照は RemapLabBox)---
        if (remap && m_options.truth == GpuWorldTruth::Tree) {
            GlobalUavBarrier(list);  // 前の段が書いたセルを読む
            if (!m_box.RecordSpeciesRemap(list, m_ring.GpuAddress(), PackSpeciesRemap(*remap),
                                          static_cast<uint32_t>(DenseCellCount(m_initial)))) {
                Log(Channel::Sim, Level::Error, "GpuWorld の物質の付け替えを記録できない");
                return false;
            }

            const auto buffers = m_box.RemapBuffers();
            frame.keepAlive.insert(frame.keepAlive.end(), buffers.begin(), buffers.end());
        }

        for (uint32_t& species : m_viewSpecies)
            species = FollowSpecies(m_table, table, species);

        // --- 要約の帳簿の印(相・押す物質の印が変わった時だけ写し直す。前の段の読みは状態の遷移が待つ)---
        std::vector<uint32_t> mask = MakeLedgerMask(table);
        if (mask != m_ledgerMaskWords) {
            ComPtr<ID3D12Device> device;
            if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
                return false;

            std::vector<std::byte> bytes(LEDGER_MASK_BYTES);
            std::memcpy(bytes.data(), mask.data(), mask.size() * 4);
            ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(device.Get(), bytes);
            if (!upload)
                return false;

            const D3D12_RESOURCE_BARRIER toCopy = gpu::Transition(
                m_ledgerMask.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResourceBarrier(1, &toCopy);
            list->CopyBufferRegion(m_ledgerMask.Get(), 0, upload.Get(), 0, LEDGER_MASK_BYTES);
            CopiedToUav(list, m_ledgerMask.Get());
            frame.keepAlive.push_back(std::move(upload));
            m_ledgerMaskWords = std::move(mask);
        }

        ChangeObjectsGravity(table);  // 物の重力も今の表の環境の値へ(物を持つ世界だけ。T-1686)
        m_table = table;

        return true;
    }

    // 要約の段: 帳簿の量(本物のブロックのセル)→ 状態の区画ごと(置き場ごとに 1 回。区画どうしは原子的な足し算なので間にバリアは要らない)
    void GpuWorld::RecordSummarize(ID3D12GraphicsCommandList10* list, uint32_t slot, uint32_t summaryIndex) {
        GlobalUavBarrier(list);  // 刻みの段が書いたセルを読む
        list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                       (slot * TIMESTAMPS_PER_SLOT) + SUMMARY_STAMP_BASE + summaryIndex);

        GpuMultires& nest = m_box.Nest();
        const D3D12_GPU_VIRTUAL_ADDRESS summary = m_slots[slot].summaries->GetGPUVirtualAddress() +
                                                  (uint64_t{summaryIndex} * SUMMARY_BYTES);
        const uint32_t blocks = nest.BlockCapacity();
        if (m_options.truth == GpuWorldTruth::Pages) {
            RecordPageSummarize(list, slot, summaryIndex);  // ledger はページから(T-1653)
            // 区画のハッシュの出口(u4)は要約。結ばないと前の段(保存点の置き場など)が残り、そこへ足してしまう
            nest.SetExternalViews(summary, 0);
        } else {
            nest.SetExternalViews(summary, m_ledgerMask->GetGPUVirtualAddress());
            nest.RecordExternalDispatch(list, m_ring.GpuAddress(), m_summarizePipeline.Get(), blocks,
                                        {blocks, static_cast<uint32_t>(m_table.species.size()), 0, 0});
        }

        std::vector<GpuMultires::ExternalDispatch> dispatches;
        for (uint32_t region = 0; region < m_regions.size(); ++region) {
            const StateRegion& state = m_regions[region];
            const uint64_t itemBytes = state.readAs == gpuworld::GW_REGION_CELLS ? sizeof(reaction::RxCell) : 4;
            const uint32_t summaryWord = gpuworld::GW_SUMMARY_REGION_BASE + (2 * region);
            uint32_t position = 0;
            for (const GpuMultires::StateSpan& span : state.spans) {
                const auto items = static_cast<uint32_t>(span.bytes / itemBytes);
                if (items == 0)
                    continue;

                // セルは u1(自分のセルのバッファ)を読むので u5 は結ばない
                dispatches.push_back({.second = state.readAs == gpuworld::GW_REGION_CELLS ? 0 : span.address,
                                      .groupCount = DivideUp(items, REGION_ITEMS_PER_GROUP),
                                      .external = {items, position, summaryWord, state.readAs}});
                position += items;
            }
        }

        // 区画どうしは要約の別の語へ原子的に足すだけ(読む状態は書かない)なので、続けて起動して最後に 1 回だけ待つ
        nest.RecordExternalDispatches(list, m_ring.GpuAddress(), m_summarizeRegionPipeline.Get(), dispatches);
    }

    void GpuWorld::RecordExtract(ID3D12GraphicsCommandList10* list, uint32_t slot, const WorldFrameInput& input) {
        RecordViewVolume(list, input.extractionTarget, input.writeSolidMark);
        if (!input.afterExtract)
            return;

        // 書いた刻みの境界: 単位の後ろのカーソルの刻み((E, 1) で止めたなら E = 当てた後・刻む前の状態)
        WorldExtractContext context{.tick = AdvanceUnits(input.firstTick, input.firstUnit, input.unitCount).tick,
                                    .slot = slot,
                                    .view = m_views[input.extractionTarget].Get(),
                                    .debugRing = m_ring.GpuAddress(),
                                    .keepAlive = &m_slots[slot].keepAlive};
        input.afterExtract(list, context);
    }

    // 見る体積を書く(前の段が書いたセルを読む)。固い物の印は頼まれた時だけ
    void GpuWorld::RecordViewVolume(ID3D12GraphicsCommandList10* list, uint32_t target, bool writeSolidMark) {
        GlobalUavBarrier(list);
        if (m_options.truth == GpuWorldTruth::Pages) {
            RecordPageView(list, target, writeSolidMark);  // gpu_world_page_steps.cpp(T-1653)
            return;
        }

        GpuMultires& nest = m_box.Nest();
        ID3D12Resource* view = m_views[target].Get();
        const uint32_t side = ViewCellsPerSide();
        const std::array<uint32_t, 3> offset = BoxOffsetInView();
        const std::array<uint32_t, VIEW_VOLUME_SPECIES_COUNT>& species = m_viewSpecies;
        const std::array<uint32_t, 4> external = {side | (offset[0] << 8) | (offset[1] << 16) | (offset[2] << 24),
                                                  lab::LabPackShape(m_options.shape), species[0] | (species[1] << 16),
                                                  species[2]};
        nest.SetExternalViews(view->GetGPUVirtualAddress(), 0);
        nest.RecordExternalDispatch(list, m_ring.GpuAddress(), m_extractPipeline.Get(),
                                    DivideUp(side * side * side, gpuworld::GW_GROUP_THREADS), external);

        // 固い物の印(頼まれたフレームだけ。区画は別の語なので見る体積の段と並んでよい。T-1441・D-733)
        if (writeSolidMark && m_extractSolidPipeline) {
            nest.RecordExternalDispatch(list, m_ring.GpuAddress(), m_extractSolidPipeline.Get(),
                                        DivideUp(ViewVolumeSolidMarkWords(side), gpuworld::GW_GROUP_THREADS), external);
        }
    }

    void GpuWorld::RecordReadbacks(ID3D12GraphicsCommandList10* list, uint32_t slot) {
        FrameSlot& frame = m_slots[slot];
        const uint32_t firstQuery = slot * TIMESTAMPS_PER_SLOT;
        list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, firstQuery + frame.unitCount + 1);
        list->ResolveQueryData(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, firstQuery, frame.unitCount + 2,
                               frame.timestampReadback.Get(), 0);
        if (frame.summaryCount > 0) {
            list->ResolveQueryData(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, firstQuery + SUMMARY_STAMP_BASE,
                                   frame.summaryCount, frame.timestampReadback.Get(), uint64_t{SUMMARY_STAMP_BASE} * 8);
        }

        if (m_cellPageSide && frame.summaryCount > 0) {
            list->ResolveQueryData(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, firstQuery + CELL_PAGE_STAMP_BASE,
                                   frame.summaryCount, frame.timestampReadback.Get(),
                                   uint64_t{CELL_PAGE_STAMP_BASE} * 8);
        }

        gpu::RecordCopyToReadback(list, frame.summaries.Get(), frame.summaryReadback.Get());
        gpu::RecordCopyToReadback(list, frame.events.Get(), frame.eventReadback.Get());
        m_ring.RecordReadbackAndReset(list, slot);
        RecordSaveStatus(list, frame);
    }

    // --- 読み戻し ---

    namespace {

        // 出来事のリスト(common/gpu_world.hlsli)を口の出来事へ
        std::vector<WorldEvent> ParseEvents(std::span<const uint32_t> words, uint32_t& dropped) {
            const uint32_t written = words[gpuworld::GW_EVENT_COUNT];
            const uint32_t count = std::min(written, gpuworld::GW_EVENT_CAPACITY);
            dropped = written - count;

            std::vector<WorldEvent> events;
            for (uint32_t i = 0; i < count; ++i) {
                const std::span<const uint32_t> event = words.subspan(
                    gpuworld::GW_EVENT_HEADER_WORDS + (size_t{i} * gpuworld::GW_EVENT_WORDS), gpuworld::GW_EVENT_WORDS);
                const auto place = [&](uint32_t word) {
                    return int64_t{static_cast<int32_t>(event[word])};
                };
                events.push_back({.tick = JoinWords(event[0], event[1]),
                                  .type = event[2] == gpuworld::GW_EVENT_POKED ? WorldEventType::PokeApplied
                                                                               : WorldEventType::PlaceApplied,
                                  .rawType = event[3],
                                  .detail = event[4],
                                  .place = WorldPointMm{.x = place(5), .y = place(6), .z = place(7)}});
            }

            return events;
        }

        // 口の約束の並び: (刻み, 種類, 場所)。同じなら書いた順(stable)
        void SortEvents(std::vector<WorldEvent>& events) {
            const auto key = [](const WorldEvent& event) {
                const WorldPointMm place = event.place.value_or(WorldPointMm{});
                return std::tuple(event.tick, static_cast<uint32_t>(event.type), event.place.has_value(), place.x,
                                  place.y, place.z);
            };
            std::ranges::stable_sort(events, {}, key);
        }

    }  // namespace

    WorldFrameReadback GpuWorld::ReadFrame(uint32_t slot) {
        WorldFrameReadback result;
        if (slot >= FRAME_SLOT_COUNT)
            return result;

        ReadSaveStatus(m_slots[slot]);  // 写した保存点が失敗したか(プールが尽きた)
        const FrameSlot& frame = m_slots[slot];

        // --- 出来事: CPU が見つけたもの(刻みを過ぎたコマンド)+ 当てる段が書いたもの ---
        result.events = frame.cpuEvents;
        std::vector<uint32_t> eventWords(gpuworld::GW_EVENT_LIST_WORDS);
        if (gpu::ReadBuffer(frame.eventReadback.Get(), std::as_writable_bytes(std::span(eventWords)))) {
            std::vector<WorldEvent> applied = ParseEvents(eventWords, result.droppedEventCount);

            // 当てる段の場所は箱の角から(世界の mm へ)
            const std::array<uint32_t, 3>& box = m_options.boxOriginCells;
            for (WorldEvent& event : applied) {
                if (!event.place)
                    continue;

                event.place->x += int64_t{box[0]} * CELL_SIZE_MM;
                event.place->y += int64_t{box[1]} * CELL_SIZE_MM;
                event.place->z += int64_t{box[2]} * CELL_SIZE_MM;
            }

            result.events.insert(result.events.end(), applied.begin(), applied.end());
        }

        SortEvents(result.events);

        // --- 刻みの要約(刻み i の要約は S(firstTick + i + 1))。状態のハッシュは区画ごとの値を区画の一覧の順に混ぜる ---
        std::vector<uint32_t> words(size_t{frame.summaryCount} * gpuworld::GW_SUMMARY_WORDS);
        if (!words.empty() && gpu::ReadBuffer(frame.summaryReadback.Get(), std::as_writable_bytes(std::span(words)))) {
            for (uint32_t index = 0; index < frame.summaryCount; ++index) {
                const std::span<const uint32_t> summary = std::span<const uint32_t>(words).subspan(
                    size_t{index} * gpuworld::GW_SUMMARY_WORDS, gpuworld::GW_SUMMARY_WORDS);
                m_lastRegionHashes.clear();
                for (uint32_t region = 0; region < m_regions.size(); ++region) {
                    const uint32_t word = gpuworld::GW_SUMMARY_REGION_BASE + (2 * region);
                    m_lastRegionHashes.push_back(JoinWords(summary[word], summary[word + 1]));
                }

                result.summaries.push_back({.tick = frame.firstTick + index + 1,
                                            .cellHash = CombineRegionHashes(m_lastRegionHashes),
                                            .bodyHash = JoinWords(summary[gpuworld::GW_SUMMARY_BODY_HASH_LOW],
                                                                  summary[gpuworld::GW_SUMMARY_BODY_HASH_HIGH]),
                                            .energy = JoinLevelWords(summary, gpuworld::GW_SUMMARY_ENERGY_LOW,
                                                                     gpuworld::GW_SUMMARY_ENERGY_REMAINDER_LOW),
                                            .liquidAmount = JoinLevelWords(summary, gpuworld::GW_SUMMARY_LIQUID_LOW,
                                                                           gpuworld::GW_SUMMARY_LIQUID_REMAINDER_LOW),
                                            .pushedAmount = JoinLevelWords(summary, gpuworld::GW_SUMMARY_PUSHED_LOW,
                                                                           gpuworld::GW_SUMMARY_PUSHED_REMAINDER_LOW),
                                            .bodyEnergy = JoinWords(summary[gpuworld::GW_SUMMARY_BODY_ENERGY_LOW],
                                                                    summary[gpuworld::GW_SUMMARY_BODY_ENERGY_HIGH]),
                                            .scheduledBlocks = summary[gpuworld::GW_SUMMARY_BLOCKS],
                                            .coarsenSteps = summary[gpuworld::GW_SUMMARY_COARSEN_STEPS],
                                            .pageShortage = summary[gpuworld::GW_SUMMARY_PAGE_SHORTAGE],
                                            .coarsenChange = summary[gpuworld::GW_SUMMARY_COARSEN_CHANGE]});
            }
        }

        // --- GPU の時間(単位ごと・要約の段 = 要約の始めから刻む単位の終わりまで)---
        std::vector<uint64_t> stamps(TIMESTAMPS_PER_SLOT);
        m_lastSummaryTicks.clear();
        m_lastCellPageTicks.clear();
        result.firstUnit = frame.firstUnit;
        if (gpu::ReadBuffer(frame.timestampReadback.Get(), std::as_writable_bytes(std::span(stamps)))) {
            for (uint32_t index = 0; index < frame.unitCount; ++index)
                result.unitGpuTicks.push_back(stamps[index + 1] - stamps[index]);

            for (uint32_t index = 0; index < frame.summaryCount; ++index) {
                const uint32_t unitEnd = SummaryUnitIndex(frame.firstUnit, index) + 1;
                m_lastSummaryTicks.push_back(stamps[unitEnd] - stamps[SUMMARY_STAMP_BASE + index]);
                if (m_cellPageSide) {
                    // 器の段 = 刻む単位の始め(前の単位の終わり)から器の段の終わりまで(T-1566)
                    const uint32_t unitStart = unitEnd - 1;
                    m_lastCellPageTicks.push_back(stamps[CELL_PAGE_STAMP_BASE + index] - stamps[unitStart]);
                }
            }

            result.gpuBeginTimestamp = stamps.front();
            result.gpuEndTimestamp = stamps[frame.unitCount + 1];
        }

        // --- 問い合わせの答え(T-1529)---
        if (!frame.queries.empty()) {
            result.queryAnswers = AnswerQueries(frame.queries);
            m_slots[slot].queries.clear();
            m_querySlot = WORLD_NO_SAVE_POINT;
        }

        result.debugAssertCount = m_ring.Drain(MAX_LOGGED_DEBUG_MESSAGES, slot).assertCount;

        return result;
    }

    // 読み戻した木の箱のセル(レベル 0。細かくする枠を持たない箱)を世界の mm で足す(AnswerGpuWorldQueries)
    std::vector<uint64_t> GpuWorld::AnswerQueries(std::span<const WorldQuery> queries) {
        if (!m_box.Read(m_queryNest)) {
            Log(Channel::Sim, Level::Error, "GpuWorld の問い合わせ: 木を読み戻せない");
            return std::vector<uint64_t>(queries.size(), 0);
        }

        return AnswerGpuWorldQueries(m_queryNest, m_table, m_options, queries);
    }

    // 箱のセル(レベル 0)を世界の mm で足す。温度はセルから(RxComputeThermal)
    std::vector<uint64_t> AnswerGpuWorldQueries(const MultiresNest& nest, const BakedReactionTable& table,
                                                const GpuWorldOptions& options, std::span<const WorldQuery> queries) {
        constexpr uint32_t CELL_SIZE_MM = GpuWorld::CELL_SIZE_MM;
        WorldQueryAccumulator answers(queries);
        const auto view = table.View();
        const std::array<uint32_t, 3> cells = GpuWorldBoxCells(options.shape);
        const std::array<uint32_t, 3>& box = options.boxOriginCells;
        const auto center = [](uint32_t originCell, uint32_t cell) {
            return (int64_t{originCell + cell} * CELL_SIZE_MM) + (CELL_SIZE_MM / 2);
        };
        for (uint32_t z = 0; z < cells[2]; ++z) {
            for (uint32_t y = 0; y < cells[1]; ++y) {
                for (uint32_t x = 0; x < cells[0]; ++x) {
                    const reaction::RxCell cell = LabBoxCell(nest, lab::LabCellIndex(x, y, z), options.shape);
                    const int32_t temperature = reaction::RxComputeThermal(view, cell).temperature;
                    answers.Add({.x = center(box[0], x), .y = center(box[1], y), .z = center(box[2], z)}, CELL_SIZE_MM,
                                static_cast<uint32_t>(std::max(temperature, 0)), cell);
                }
            }
        }

        return answers.Answers();
    }

}  // namespace bicameral::sim
