// cell_coarsen_order.h — C-6「器が尽きたら粗く」を GPU の並びで書いた CPU のモデル(T-1489。捨てる試作)。
// tests/cell_coarsen_bench.cpp(T-1488)の形を、GPU で 1 パスずつ並べて回せる並びに直したもの:
//   - 出来事(煙の雲)はティックの雲を全部まとめて「セル = max(今, 各雲の目標)」で入れる(雲の順によらない)。雲の形は整数の放物面。
//   - ページの中の拡散は軸ごとに 2 面を同時に(x → y → z のヤコビ。差 ÷ 8 を近い方へ丸める。1 軸なら出る量 ≤ 値 で負にならない)。
//   - ページを取る要求は、パスの初めに空いていたページの数を、ブロックの番号の順に配る(同じパスで空けたページは次のパスから)。
//     GPU では要求の数の前置和(スキャン)で順位を決める。
//   - 粗くする時は子のページの 1 枚(八分の一の番号の若い方)をその場で親に使い、細かくする時は親のページを最初の子に使う。
// gpu_cell_coarsen_bench.cpp が GPU と毎ティックの使用・段数・帳簿を突き合わせる(量はビット単位・計器は同じ数)。

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "common/cell_coarsen.hlsli"

namespace cell_coarsen {

    // --- 世界の形(レベル 0 のページ = 8³ セル・0.5 m = 4 m 角。cell_coarsen.hlsl と同じ)---
    constexpr int LEVELS = 4;
    constexpr uint32_t PAGE_CELLS = 512;
    constexpr int WORLD_PAGES[3] = {96, 8, 96};
    constexpr int BODY_PAGE[3] = {48, 1, 48};
    constexpr uint32_t SLOT_OFFSET[LEVELS + 1] = {0, 73728, 82944, 84096, 84240};
    constexpr uint32_t SLOT_COUNT = SLOT_OFFSET[LEVELS];
    constexpr uint32_t FOLD_EPS = 64;
    constexpr int INITIAL_RADIUS[LEVELS - 1] = {4, 16, 40};
    constexpr uint32_t NO_PAGE = 0xFFFFFFFFu;

    // --- 制御(T-1488 と同じ。85 % は整数の比 17 / 20 で)---
    constexpr int HOLD_TICKS = 120;
    constexpr int HOLD_MAX = 1920;
    constexpr int CALM_TICKS = 600;
    constexpr int OSCILLATION_WINDOW = 300;
    constexpr int MAX_STEPS = 16;
    constexpr int TICKS = 1800;

    enum SlotState : uint32_t { Outside = 0, Leaf = 1, Interior = 2 };

    // 雲 = 4 語(x | z << 16・y・半径・振幅。位置と半径は 1/4 m)
    struct Cloud {
        uint32_t xz = 0;
        uint32_t y = 0;
        uint32_t radius = 0;
        uint32_t amplitude = 0;
    };

    constexpr uint64_t Weight(int level) {
        return uint64_t{1} << (3 * level);
    }

    constexpr int Size(int level, int axis) {
        return WORLD_PAGES[axis] >> level;
    }

    inline void CoordOf(int level, uint32_t local, int coord[3]) {
        const int i = static_cast<int>(local);
        coord[0] = i % Size(level, 0);
        coord[1] = (i / Size(level, 0)) % Size(level, 1);
        coord[2] = i / (Size(level, 0) * Size(level, 1));
    }

    inline uint32_t LocalOf(int level, int x, int y, int z) {
        return static_cast<uint32_t>((z * Size(level, 1) + y) * Size(level, 0) + x);
    }

    // 体からブロックまでのチェビシェフの距離(レベル 0 のページの数)
    inline int Distance(int level, const int coord[3]) {
        int distance = 0;
        for (int a = 0; a < 3; ++a) {
            const int lo = coord[a] << level;
            const int hi = (coord[a] + 1) << level;
            const int d = BODY_PAGE[a] < lo ? lo - BODY_PAGE[a] : (BODY_PAGE[a] >= hi ? BODY_PAGE[a] - hi + 1 : 0);
            distance = std::max(distance, d);
        }
        return distance;
    }

    // セルの中心(1/4 m)。レベル l のセルは 2^(l+1) 単位
    inline int CellQuarter(int level, int block, int cell) {
        return (block * 8 + cell) * (2 << level) + (1 << level);
    }

    // 雲の目標 = 振幅 × (R² − d²) / R²(d < R)。32bit の内(振幅 ≤ 50000・R ≤ 96)
    inline uint32_t CloudTarget(const Cloud& cloud, const int p[3]) {
        const int c[3] = {static_cast<int>(cloud.xz & 0xFFFFu), static_cast<int>(cloud.y),
                          static_cast<int>(cloud.xz >> 16)};
        const int dx = p[0] - c[0];
        const int dy = p[1] - c[1];
        const int dz = p[2] - c[2];
        const auto d2 = static_cast<uint32_t>(dx * dx + dy * dy + dz * dz);
        const uint32_t r2 = cloud.radius * cloud.radius;
        if (d2 >= r2)
            return 0;

        return cloud.amplitude * (r2 - d2) / r2;
    }

    // ブロックの箱(1/4 m)と雲の球が触れるか
    inline bool CloudTouches(const Cloud& cloud, int level, const int coord[3]) {
        const int c[3] = {static_cast<int>(cloud.xz & 0xFFFFu), static_cast<int>(cloud.y),
                          static_cast<int>(cloud.xz >> 16)};
        uint32_t d2 = 0;
        for (int a = 0; a < 3; ++a) {
            const int lo = coord[a] << (level + 4);
            const int hi = (coord[a] + 1) << (level + 4);
            const int d = c[a] - std::clamp(c[a], lo, hi);
            d2 += static_cast<uint32_t>(d * d);
        }
        return d2 < cloud.radius * cloud.radius;
    }

    // 拡散の 1 面の流れ(差 ÷ 8 を近い方へ。反対向きで符号だけ変わる)
    inline int64_t Flow(int64_t gap) {
        return gap >= 0 ? (gap + 4) / 8 : -((4 - gap) / 8);
    }

    struct Slot {
        uint32_t state = Outside;
        uint32_t page = NO_PAGE;
        uint32_t uniform = 0;
    };

    struct Counters {
        uint64_t shortage = 0;
        uint32_t shortageTicks = 0;
        int lastShortageTick = -1;
        uint32_t peakUsed = 0;
        int coarsenSteps = 0;
        int peakSteps = 0;
        int coarsenEvents = 0;
        int restoreEvents = 0;
        int oscillations = 0;
        int cannotCoarsen = 0;
        int hold = HOLD_TICKS;
        uint32_t coarsenedBlocks = 0;
        uint32_t refinedBlocks = 0;
    };

    // 毎ティックの終わりの使用・段数・そのティックの変更(1 粗くした・2 戻した)
    struct TickTrace {
        uint32_t used = 0;
        uint32_t steps = 0;
        uint32_t change = 0;
        bool operator==(const TickTrace&) const = default;
    };

    class Model {
    public:
        explicit Model(uint32_t capacity) : m_capacity(capacity) {
            m_pool.assign(size_t{capacity} * PAGE_CELLS, 0);
            m_owner.assign(capacity, NO_PAGE);
            for (uint32_t i = 0; i < capacity; ++i)
                m_free.push_back(i);
            m_slots.resize(SLOT_COUNT);
            for (uint32_t i = SLOT_OFFSET[LEVELS - 1]; i < SLOT_COUNT; ++i)
                m_slots[i].state = Leaf;
            for (int b = 0; b < LEVELS - 1; ++b)
                m_radius[b] = INITIAL_RADIUS[b];

            Adjust();
        }

        // --- 1 ティック(GPU と同じ順: 出来事 → ページ(拡散・畳む・戻す予測)→ ⑤ の制御 → 粗くする 1〜3 → 細かくする 3〜1)---
        TickTrace Tick(int tick, std::span<const Cloud> clouds) {
            if (!clouds.empty())
                Events(clouds);
            Pages();
            const uint32_t change = Control(tick);
            Adjust();

            m_counters.coarsenSteps = m_steps;
            m_counters.peakSteps = std::max(m_counters.peakSteps, m_steps);
            m_counters.peakUsed = std::max(m_counters.peakUsed, Used());
            return {Used(), static_cast<uint32_t>(m_steps), change};
        }

        [[nodiscard]] uint32_t Used() const { return m_capacity - static_cast<uint32_t>(m_free.size()); }
        [[nodiscard]] const Counters& Stats() const { return m_counters; }
        [[nodiscard]] uint64_t Ledger() const { return m_ledger; }
        [[nodiscard]] uint64_t Injected() const { return m_injected; }

        [[nodiscard]] uint64_t Total() const {
            uint64_t total = m_ledger;
            for (int level = 0; level < LEVELS; ++level) {
                for (uint32_t i = SLOT_OFFSET[level]; i < SLOT_OFFSET[level + 1]; ++i) {
                    const Slot& slot = m_slots[i];
                    if (slot.state != Leaf)
                        continue;

                    uint64_t sum = uint64_t{slot.uniform} * PAGE_CELLS;
                    if (slot.page != NO_PAGE) {
                        sum = 0;
                        for (uint32_t c = 0; c < PAGE_CELLS; ++c)
                            sum += m_pool[size_t{slot.page} * PAGE_CELLS + c];
                    }
                    total += sum * Weight(level);
                }
            }
            return total;
        }

    private:
        uint32_t m_capacity = 0;
        std::vector<uint32_t> m_pool;
        std::vector<uint32_t> m_owner;  // ページ → スロット
        std::vector<uint32_t> m_free;
        std::vector<uint32_t> m_released;  // このパスで空けたページ(次のパスから使える)
        std::vector<Slot> m_slots;
        int m_radius[LEVELS - 1] = {};
        int m_stack[MAX_STEPS] = {};
        int m_steps = 0;
        uint32_t m_available = 0;  // このパスで配れるページの残り
        uint32_t m_shortageThisTick = 0;
        uint64_t m_ledger = 0;
        uint64_t m_injected = 0;
        int m_lastChangeTick = -1000000;
        int m_lastRestoreTick = -1;
        int m_lastCoarsenTick = -1000000;
        int m_hold = HOLD_TICKS;
        int64_t m_predict[LEVELS - 1] = {};
        Counters m_counters;

        static int LevelOf(uint32_t slot) {
            int level = 0;
            while (slot >= SLOT_OFFSET[level + 1])
                ++level;
            return level;
        }

        uint32_t* Cells(uint32_t page) { return &m_pool[size_t{page} * PAGE_CELLS]; }

        uint32_t ValueAt(const Slot& slot, uint32_t cell) {
            return slot.page == NO_PAGE ? slot.uniform : Cells(slot.page)[cell];
        }

        void BeginPass() {
            m_available = static_cast<uint32_t>(m_free.size());
            m_released.clear();
        }

        void EndPass() { m_free.insert(m_free.end(), m_released.begin(), m_released.end()); }

        uint32_t Take(uint32_t slot) {
            if (m_available == 0) {
                ++m_counters.shortage;
                ++m_shortageThisTick;
                return NO_PAGE;
            }
            --m_available;
            const uint32_t page = m_free.back();
            m_free.pop_back();
            m_owner[page] = slot;
            return page;
        }

        void Release(uint32_t page) {
            m_owner[page] = NO_PAGE;
            m_released.push_back(page);
        }

        [[nodiscard]] bool Wants(int level, const int coord[3]) const {
            return level > 0 && Distance(level, coord) < m_radius[level - 1];
        }

        // --- 出来事: 雲を全部まとめて max で。ページの要求はスロットの番号の順 ---
        void Events(std::span<const Cloud> clouds) {
            BeginPass();
            for (int level = 0; level < LEVELS; ++level) {
                for (uint32_t local = 0; local < SLOT_OFFSET[level + 1] - SLOT_OFFSET[level]; ++local) {
                    const uint32_t index = SLOT_OFFSET[level] + local;
                    Slot& slot = m_slots[index];
                    if (slot.state != Leaf)
                        continue;

                    int coord[3];
                    CoordOf(level, local, coord);
                    if (std::ranges::none_of(clouds, [&](const Cloud& c) { return CloudTouches(c, level, coord); }))
                        continue;

                    std::array<uint32_t, PAGE_CELLS> add{};
                    uint32_t total = 0;
                    for (uint32_t i = 0; i < PAGE_CELLS; ++i) {
                        const int p[3] = {CellQuarter(level, coord[0], static_cast<int>(i & 7)),
                                          CellQuarter(level, coord[1], static_cast<int>((i >> 3) & 7)),
                                          CellQuarter(level, coord[2], static_cast<int>(i >> 6))};
                        uint32_t target = 0;
                        for (const Cloud& cloud : clouds)
                            target = std::max(target, CloudTarget(cloud, p));
                        const uint32_t now = ValueAt(slot, i);
                        add[i] = target > now ? target - now : 0;
                        total += add[i];
                    }
                    if (total == 0)
                        continue;

                    m_injected += uint64_t{total} * Weight(level);
                    if (slot.page == NO_PAGE) {
                        const uint32_t page = Take(index);
                        if (page == NO_PAGE) {  // 取れない: 一様のまま平均を足す(量は厳密・形は失う)
                            slot.uniform += total / PAGE_CELLS;
                            m_ledger += uint64_t{total % PAGE_CELLS} * Weight(level);
                            continue;
                        }
                        std::fill_n(Cells(page), PAGE_CELLS, slot.uniform);
                        slot.page = page;
                    }
                    uint32_t* cells = Cells(slot.page);
                    for (uint32_t i = 0; i < PAGE_CELLS; ++i)
                        cells[i] += add[i];
                }
            }
            EndPass();
        }

        // --- ページ: 拡散(軸ごとのヤコビ)→ 一様なら畳む / 畳まないなら「戻すと増えるページ」を数える ---
        void Pages() {
            BeginPass();
            for (int64_t& p : m_predict)
                p = 0;
            for (uint32_t page = 0; page < m_capacity; ++page) {
                const uint32_t index = m_owner[page];
                if (index == NO_PAGE)
                    continue;

                uint32_t* cells = Cells(page);
                std::array<uint32_t, PAGE_CELLS> next{};
                for (int axis = 0; axis < 3; ++axis) {
                    const int stride = axis == 0 ? 1 : (axis == 1 ? 8 : 64);
                    for (uint32_t i = 0; i < PAGE_CELLS; ++i) {
                        const int c = (static_cast<int>(i) / stride) & 7;
                        int64_t change = 0;
                        if (c > 0)
                            change -= Flow(int64_t{cells[i]} - cells[i - stride]);
                        if (c < 7)
                            change -= Flow(int64_t{cells[i]} - cells[i + stride]);
                        next[i] = static_cast<uint32_t>(cells[i] + change);
                    }
                    std::ranges::copy(next, cells);
                }

                const auto [low, high] = std::ranges::minmax_element(next);
                const int level = LevelOf(index);
                Slot& slot = m_slots[index];
                if (*high - *low <= FOLD_EPS) {
                    uint64_t sum = 0;
                    for (const uint32_t value : next)
                        sum += value;
                    slot.uniform = static_cast<uint32_t>(sum / PAGE_CELLS);
                    m_ledger += (sum % PAGE_CELLS) * Weight(level);
                    slot.page = NO_PAGE;
                    Release(page);
                    continue;
                }
                if (level == 0)
                    continue;

                int coord[3];
                CoordOf(level, index - SLOT_OFFSET[level], coord);
                const int b = level - 1;
                if (Distance(level, coord) < m_radius[b] + (2 << b))
                    m_predict[b] += static_cast<int64_t>(OctantsOver(cells)) - 1;
            }
            EndPass();
        }

        static uint32_t OctantsOver(const uint32_t* cells) {
            uint32_t over = 0;
            for (int o = 0; o < 8; ++o) {
                uint32_t low = 0xFFFFFFFFu;
                uint32_t high = 0;
                for (int i = 0; i < 64; ++i) {
                    const int x = (o & 1) * 4 + (i & 3);
                    const int y = ((o >> 1) & 1) * 4 + ((i >> 2) & 3);
                    const int z = (o >> 2) * 4 + (i >> 4);
                    low = std::min(low, cells[(z * 8 + y) * 8 + x]);
                    high = std::max(high, cells[(z * 8 + y) * 8 + x]);
                }
                over += high - low > FOLD_EPS ? 1 : 0;
            }
            return over;
        }

        // --- ⑤ の制御(共通の部品 common/cell_coarsen.hlsli の CcControlDecide。T-1565)。戻り値: 1 粗くした・2 戻した・0 変えない ---
        uint32_t Control(int tick) {
            using namespace bicameral::cell_coarsen;
            const bool shortage = m_shortageThisTick > 0;
            m_shortageThisTick = 0;

            CcControlState state{.steps = m_steps,
                                 .hold = m_hold,
                                 .lastChange = m_lastChangeTick,
                                 .lastRestore = m_lastRestoreTick,
                                 .lastCoarsen = m_lastCoarsenTick,
                                 .shortageTicks = m_counters.shortageTicks,
                                 .lastShortage = m_counters.lastShortageTick,
                                 .coarsenEvents = static_cast<uint32_t>(m_counters.coarsenEvents),
                                 .restoreEvents = static_cast<uint32_t>(m_counters.restoreEvents),
                                 .oscillations = static_cast<uint32_t>(m_counters.oscillations),
                                 .cannot = static_cast<uint32_t>(m_counters.cannotCoarsen)};
            constexpr CcControlRules RULES{.holdTicks = HOLD_TICKS,
                                           .holdMaxTicks = HOLD_MAX,
                                           .calmTicks = CALM_TICKS,
                                           .oscillationWindow = OSCILLATION_WINDOW,
                                           .maxSteps = MAX_STEPS};
            const int b = CcCoarsenableBoundary(m_radius[0], m_radius[1], m_radius[2]);
            const int top = m_steps > 0 ? m_stack[m_steps - 1] : 0;
            const int64_t predicted = static_cast<int64_t>(Used()) + m_predict[top];
            const uint32_t change = CcControlDecide(state, RULES, tick, shortage, b,
                                                    predicted * 20 <= int64_t{m_capacity} * 17);
            if (change == CC_CHANGE_COARSEN) {
                m_radius[b] -= CcBoundaryStepPages(static_cast<uint32_t>(b));
                m_stack[state.steps - 1] = b;
            } else if (change == CC_CHANGE_RESTORE) {
                m_radius[top] += CcBoundaryStepPages(static_cast<uint32_t>(top));
            }

            m_steps = state.steps;
            m_hold = state.hold;
            m_lastChangeTick = state.lastChange;
            m_lastRestoreTick = state.lastRestore;
            m_lastCoarsenTick = state.lastCoarsen;
            m_counters.shortageTicks = state.shortageTicks;
            m_counters.lastShortageTick = state.lastShortage;
            m_counters.coarsenEvents = static_cast<int>(state.coarsenEvents);
            m_counters.restoreEvents = static_cast<int>(state.restoreEvents);
            m_counters.oscillations = static_cast<int>(state.oscillations);
            m_counters.cannotCoarsen = static_cast<int>(state.cannot);
            m_counters.hold = m_hold;
            return change == CC_CHANGE_CANNOT ? 0 : change;
        }

        void Adjust() {
            for (int level = 1; level < LEVELS; ++level)
                CoarsenLevel(level);
            for (int level = LEVELS - 1; level >= 1; --level)
                RefineLevel(level);
        }

        uint32_t ChildIndex(int level, const int coord[3], int octant) const {
            return SLOT_OFFSET[level - 1] + LocalOf(level - 1, coord[0] * 2 + (octant & 1),
                                                    coord[1] * 2 + ((octant >> 1) & 1), coord[2] * 2 + (octant >> 2));
        }

        // --- 粗くする: 内側のブロックで細かくしたくないもの → 子 8 つの和 ÷ 8(余りは帳簿)---
        void CoarsenLevel(int level) {
            BeginPass();
            for (uint32_t local = 0; local < SLOT_OFFSET[level + 1] - SLOT_OFFSET[level]; ++local) {
                const uint32_t index = SLOT_OFFSET[level] + local;
                int coord[3];
                CoordOf(level, local, coord);
                if (m_slots[index].state != Interior || Wants(level, coord))
                    continue;

                std::array<uint32_t, 8> children{};
                for (int o = 0; o < 8; ++o)
                    children[static_cast<size_t>(o)] = ChildIndex(level, coord, o);

                std::array<uint32_t, PAGE_CELLS> values{};
                uint32_t remainder = 0;
                for (uint32_t i = 0; i < PAGE_CELLS; ++i) {
                    const uint32_t x = i & 7;
                    const uint32_t y = (i >> 3) & 7;
                    const uint32_t z = i >> 6;
                    const uint32_t o = (x >> 2) | ((y >> 2) << 1) | ((z >> 2) << 2);
                    const Slot& child = m_slots[children[o]];
                    uint32_t sum = 0;
                    for (uint32_t k = 0; k < 8; ++k) {
                        const uint32_t cx = (x & 3) * 2 + (k & 1);
                        const uint32_t cy = (y & 3) * 2 + ((k >> 1) & 1);
                        const uint32_t cz = (z & 3) * 2 + (k >> 2);
                        sum += ValueAt(child, (cz * 8 + cy) * 8 + cx);
                    }
                    values[i] = sum / 8;
                    remainder += sum % 8;
                }
                m_ledger += uint64_t{remainder} * Weight(level - 1);

                uint32_t reuse = NO_PAGE;
                for (const uint32_t child : children) {
                    if (m_slots[child].page != NO_PAGE && reuse == NO_PAGE)
                        reuse = m_slots[child].page;
                }

                const auto [low, high] = std::ranges::minmax_element(values);
                uint32_t page = NO_PAGE;
                if (*high - *low > FOLD_EPS)
                    page = reuse != NO_PAGE ? reuse : Take(index);
                for (const uint32_t child : children) {
                    Slot& slot = m_slots[child];
                    if (slot.page != NO_PAGE && slot.page != page)
                        Release(slot.page);
                    slot = Slot{};
                }

                Slot& parent = m_slots[index];
                parent.state = Leaf;
                parent.page = page;
                if (page != NO_PAGE) {
                    m_owner[page] = index;
                    std::ranges::copy(values, Cells(page));
                } else {
                    uint64_t sum = 0;
                    for (const uint32_t value : values)
                        sum += value;
                    parent.uniform = static_cast<uint32_t>(sum / PAGE_CELLS);
                    m_ledger += (sum % PAGE_CELLS) * Weight(level);
                }
                ++m_counters.coarsenedBlocks;
            }
            EndPass();
        }

        // --- 細かくする: 葉で細かくしたいもの → 子 8 つへ写す(ばらつく八分の一だけページ。親のページは最初の子へ)---
        void RefineLevel(int level) {
            BeginPass();
            for (uint32_t local = 0; local < SLOT_OFFSET[level + 1] - SLOT_OFFSET[level]; ++local) {
                const uint32_t index = SLOT_OFFSET[level] + local;
                int coord[3];
                CoordOf(level, local, coord);
                Slot& parent = m_slots[index];
                if (parent.state != Leaf || !Wants(level, coord))
                    continue;

                // 親のページは最初の子に使うので、先に写しておく(GPU ではグループの共有メモリ)
                std::array<uint32_t, PAGE_CELLS> source{};
                if (parent.page != NO_PAGE)
                    std::copy_n(Cells(parent.page), PAGE_CELLS, source.begin());

                bool parentUsed = false;
                for (int o = 0; o < 8; ++o) {
                    Slot& child = m_slots[ChildIndex(level, coord, o)];
                    child = Slot{.state = Leaf, .page = NO_PAGE, .uniform = parent.uniform};
                    if (parent.page == NO_PAGE)
                        continue;

                    std::array<uint32_t, PAGE_CELLS> values{};
                    uint32_t octantSum = 0;
                    uint32_t low = 0xFFFFFFFFu;
                    uint32_t high = 0;
                    for (uint32_t i = 0; i < PAGE_CELLS; ++i) {
                        const uint32_t x = (o & 1) * 4 + (i & 7) / 2;
                        const uint32_t y = ((o >> 1) & 1) * 4 + ((i >> 3) & 7) / 2;
                        const uint32_t z = (o >> 2) * 4 + (i >> 6) / 2;
                        values[i] = source[(z * 8 + y) * 8 + x];
                    }
                    for (uint32_t i = 0; i < 64; ++i) {
                        const uint32_t x = (o & 1) * 4 + (i & 3);
                        const uint32_t y = ((o >> 1) & 1) * 4 + ((i >> 2) & 3);
                        const uint32_t z = (o >> 2) * 4 + (i >> 4);
                        const uint32_t value = source[(z * 8 + y) * 8 + x];
                        octantSum += value;
                        low = std::min(low, value);
                        high = std::max(high, value);
                    }

                    const uint32_t childIndex = ChildIndex(level, coord, o);
                    uint32_t page = NO_PAGE;
                    if (high - low > FOLD_EPS) {
                        if (!parentUsed) {
                            page = parent.page;
                            parentUsed = true;
                            m_owner[page] = childIndex;
                        } else {
                            page = Take(childIndex);
                        }
                    }
                    if (page != NO_PAGE) {
                        child.page = page;
                        std::ranges::copy(values, Cells(page));
                    } else {
                        child.uniform = octantSum / 64;
                        m_ledger += uint64_t{8 * (octantSum % 64)} * Weight(level - 1);
                    }
                }
                if (parent.page != NO_PAGE && !parentUsed)
                    Release(parent.page);
                parent = Slot{.state = Interior};
                ++m_counters.refinedBlocks;
            }
            EndPass();
        }
    };

    // --- 場面(決まった乱数。T-1488 と同じ数の雲・同じ間隔。形は整数の放物面)---
    struct Random {
        uint64_t state = 0x9E3779B97F4A7C15ull;
        double Next() {
            state = state * 6364136223846793005ull + 1442695040888963407ull;
            return static_cast<double>(state >> 11) / 9007199254740992.0;
        }
    };

    inline Cloud RandomCloud(Random& random) {
        const auto x = static_cast<uint32_t>(random.Next() * WORLD_PAGES[0] * 16.0);
        const auto y = static_cast<uint32_t>((2.0 + random.Next() * 18.0) * 4.0);
        const auto z = static_cast<uint32_t>(random.Next() * WORLD_PAGES[2] * 16.0);
        const auto radius = static_cast<uint32_t>((10.0 + random.Next() * 14.0) * 4.0);
        const uint32_t amplitude = 20000 + static_cast<uint32_t>(random.Next() * 30000);
        return {.xz = x | (z << 16), .y = y, .radius = radius, .amplitude = amplitude};
    }

    // 場面の全ティックの雲(first[t] から count[t] 個)
    struct Schedule {
        std::vector<Cloud> clouds;
        std::vector<uint32_t> first;
        std::vector<uint32_t> count;
    };

    // steady: 30 個の雲を 30 ティックごとに満たし直す / burst: 2 s まで 6 個・2 s に 80 個・その後は無し /
    // flicker: 1 s ごとに新しい所に 40 個
    inline Schedule MakeSchedule(std::string_view scene) {
        Schedule schedule;
        Random random;
        std::vector<Cloud> fixed;
        for (int tick = 0; tick < TICKS; ++tick) {
            schedule.first.push_back(static_cast<uint32_t>(schedule.clouds.size()));
            if (scene == "steady") {
                if (tick == 0)
                    for (int i = 0; i < 30; ++i)
                        fixed.push_back(RandomCloud(random));
                if (tick % 30 == 0)
                    schedule.clouds.insert(schedule.clouds.end(), fixed.begin(), fixed.end());
            } else if (scene == "burst") {
                if (tick == 0)
                    for (int i = 0; i < 6; ++i)
                        fixed.push_back(RandomCloud(random));
                if (tick < 120 && tick % 30 == 0)
                    schedule.clouds.insert(schedule.clouds.end(), fixed.begin(), fixed.end());
                if (tick == 120)
                    for (int i = 0; i < 80; ++i)
                        schedule.clouds.push_back(RandomCloud(random));
            } else if (scene == "flicker" && tick % 60 == 0) {
                for (int i = 0; i < 40; ++i)
                    schedule.clouds.push_back(RandomCloud(random));
            }
            schedule.count.push_back(static_cast<uint32_t>(schedule.clouds.size()) - schedule.first.back());
        }
        return schedule;
    }

}  // namespace cell_coarsen
