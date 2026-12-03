// cell_coarsen_bench.cpp — C-6「器が尽きたら粗く」(design-cells §5.4・§6.1・D-725・D-468)の捨てる試作(T-1488)。CPU のモデル。
// ページのプール(上限つき)・同心の輪(体からの距離でセル 0.5 / 1 / 2 / 4 m)・粗くする / 細かくする(§6.1 の量の規則)・
// ⑤ の制御(ページが取れなかったティックの次に、体から遠い輪の境から 1 シェル縮める。使っているページが
// 「戻した後でも上限の 85 % 以下」と予測でき、最後の変更から HOLD ティック経っていれば 1 つ戻す)を回し、
// 止まらない・ページが上限の内・計器が出る・行き来しない と、量(煙)の保存がビット単位で厳密かを確かめる。
// ページの中の動き = ページの中だけの拡散(ページをまたぐ面・輪の境の面は W-5 の仕事でここには無い)。出来事 = 煙の雲(半径の勾配)。
// GPU への移しと 1 ティックの時間は T-1489。ctest には登録しない(合否の確かめを含む計測)。
// 走らせ方: `job.py run -Preset release -Exe cell_coarsen_bench [-- --only steady,burst,flicker]`

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace {

    // --- 世界の形(レベル 0 のページ = 8³ セル・0.5 m = 4 m 角)---
    constexpr int LEVELS = 4;  // 0..3(セル 0.5 / 1 / 2 / 4 m)
    constexpr int PAGE_CELLS = 512;
    constexpr int WORLD_PAGES[3] = {96, 8, 96};  // 384 × 32 × 384 m
    constexpr int BODY_PAGE[3] = {48, 1, 48};    // 体の位置(レベル 0 のページの角)
    constexpr double PAGE_M = 4.0;
    constexpr uint32_t FULL = 60000;   // 量の 1.0(ADR-0548)
    constexpr uint32_t FOLD_EPS = 64;  // ページの中の最大 − 最小がこれ以下なら一様へ畳む

    // --- 輪の境(レベル 0 のページの数で測るチェビシェフの距離)---
    // 境 b: レベル b+1 のブロックは、体からの距離 < radius[b] なら細かくする(レベル b へ)
    constexpr int INITIAL_RADIUS[LEVELS - 1] = {4, 16, 40};

    // --- 制御 ---
    constexpr double RESTORE_SHARE = 0.85;   // 戻した後の予測がこの割合以下なら 1 つ戻す(§5.4)
    constexpr int HOLD_TICKS = 120;          // 最後の変更から戻すまでの最短(2 s)。行き来したら倍にする(上限 HOLD_MAX)
    constexpr int HOLD_MAX = 1920;           // 32 s
    constexpr int CALM_TICKS = 600;          // これだけ粗くしなければ戻すまでの最短を HOLD_TICKS に戻す(10 s)
    constexpr int OSCILLATION_WINDOW = 300;  // 戻してからこのティック内にまた粗くしたら「行き来」(5 s)

    constexpr uint64_t Weight(int level) {
        return uint64_t{1} << (3 * level);
    }  // レベル 0 のセル何個分か
    constexpr int Size(int level, int axis) {
        return WORLD_PAGES[axis] >> level;
    }

    struct Slot {
        int32_t page = -1;     // ページの番号(-1 = 一様)
        uint32_t uniform = 0;  // 一様の値
        bool leaf = false;     // 今の木の葉か
    };

    struct Counters {
        uint64_t shortage = 0;       // ページが取れなかった要求(累計)
        uint64_t shortageTicks = 0;  // 取れない要求があったティック
        int lastShortageTick = -1;
        uint32_t peakUsed = 0;
        int coarsenSteps = 0;  // 今の粗くした段数(シェルの数)
        int peakSteps = 0;
        int coarsenEvents = 0;
        int restoreEvents = 0;
        int oscillations = 0;  // 戻した後 OSCILLATION_WINDOW 内にまた粗くした回数
        int cannotCoarsen = 0;
        int hold =
            HOLD_TICKS;  // 今の戻すまでの最短(ティック)    // もう縮められない(一番粗い形)のに取れなかったティック
        uint64_t coarsenedBlocks = 0;
        uint64_t refinedBlocks = 0;
    };

    // --- 世界(ページのプール・各レベルのブロック・帳簿)---
    class World {
    public:
        explicit World(uint32_t capacity) : m_capacity(capacity) {
            m_pool.assign(size_t{capacity} * PAGE_CELLS, 0);
            m_owner.assign(capacity, {-1, -1});
            for (uint32_t i = capacity; i > 0; --i)
                m_free.push_back(static_cast<int32_t>(i - 1));
            for (int level = 0; level < LEVELS; ++level)
                m_slots[level].resize(size_t{static_cast<uint32_t>(Size(level, 0) * Size(level, 1) * Size(level, 2))});
            for (int b = 0; b < LEVELS - 1; ++b)
                m_radius[b] = INITIAL_RADIUS[b];

            for (Slot& slot : m_slots[LEVELS - 1])
                slot.leaf = true;
            Adjust();
        }

        // --- 読み取り ---
        [[nodiscard]] uint32_t Used() const { return m_capacity - static_cast<uint32_t>(m_free.size()); }
        [[nodiscard]] uint32_t Capacity() const { return m_capacity; }
        [[nodiscard]] const Counters& Stats() const { return m_counters; }
        [[nodiscard]] int64_t Ledger() const { return m_ledger; }
        [[nodiscard]] int64_t Injected() const { return m_injected; }

        // セルの和 + 帳簿(レベル 0 の単位)。出来事で入れた量と一致するはず
        [[nodiscard]] int64_t Total() const {
            int64_t total = m_ledger;
            for (int level = 0; level < LEVELS; ++level) {
                for (const Slot& slot : m_slots[level]) {
                    if (!slot.leaf)
                        continue;

                    uint64_t sum = 0;
                    if (slot.page < 0)
                        sum = uint64_t{slot.uniform} * PAGE_CELLS;
                    else
                        for (int i = 0; i < PAGE_CELLS; ++i)
                            sum += m_pool[size_t{static_cast<uint32_t>(slot.page)} * PAGE_CELLS + i];
                    total += static_cast<int64_t>(sum * Weight(level));
                }
            }
            return total;
        }

        // 各レベルの葉の数(一様 / ページ)
        [[nodiscard]] std::string Shape() const {
            std::string text;
            for (int level = 0; level < LEVELS; ++level) {
                uint32_t leaves = 0;
                uint32_t paged = 0;
                for (const Slot& slot : m_slots[level]) {
                    leaves += slot.leaf ? 1 : 0;
                    paged += slot.leaf && slot.page >= 0 ? 1 : 0;
                }
                text += std::format("L{} {}/{} ", level, paged, leaves);
            }
            return text + std::format("境 {} {} {}", m_radius[0], m_radius[1], m_radius[2]);
        }

        // --- 煙の雲(中心と半径は m。target(r) = amplitude × (1 − r/R) まで満たす。足すだけで減らさない)---
        void Cloud(const double center[3], double radiusM, uint32_t amplitude) {
            for (int level = 0; level < LEVELS; ++level) {
                const double blockM = PAGE_M * (1 << level);
                int lo[3];
                int hi[3];
                for (int a = 0; a < 3; ++a) {
                    lo[a] = std::max(0, static_cast<int>((center[a] - radiusM) / blockM));
                    hi[a] = std::min(Size(level, a) - 1, static_cast<int>((center[a] + radiusM) / blockM));
                }
                for (int z = lo[2]; z <= hi[2]; ++z)
                    for (int y = lo[1]; y <= hi[1]; ++y)
                        for (int x = lo[0]; x <= hi[0]; ++x)
                            CloudBlock(level, x, y, z, center, radiusM, amplitude);
            }
        }

        // --- ページの中の拡散(面の差 ÷ 8 を近い方へ丸める。止まった時のばらつきは 3 × 7 × 3 = 63 ≤ FOLD_EPS。量はビット単位で保たれる)---
        void Diffuse() {
            for (uint32_t page = 0; page < m_capacity; ++page) {
                if (m_owner[page].first < 0)
                    continue;

                uint32_t* cells = &m_pool[size_t{page} * PAGE_CELLS];
                for (int axis = 0; axis < 3; ++axis) {
                    const int stride = axis == 0 ? 1 : (axis == 1 ? 8 : 64);
                    for (int i = 0; i < PAGE_CELLS; ++i) {
                        if (((i / stride) & 7) == 7)
                            continue;

                        const int64_t gap = static_cast<int64_t>(cells[i]) - cells[i + stride];
                        const int64_t flow = gap >= 0 ? (gap + 4) / 8
                                                      : -((4 - gap) / 8);  // 近い方へ丸める(差 < 4 で止まる)
                        cells[i] = static_cast<uint32_t>(cells[i] - flow);
                        cells[i + stride] = static_cast<uint32_t>(cells[i + stride] + flow);
                    }
                }
            }
        }

        // --- 一様になったページを畳む ---
        void Fold() {
            for (uint32_t page = 0; page < m_capacity; ++page) {
                const auto [level, index] = m_owner[page];
                if (level < 0)
                    continue;

                const uint32_t* cells = &m_pool[size_t{page} * PAGE_CELLS];
                const auto [low, high] = std::minmax_element(cells, cells + PAGE_CELLS);
                if (*high - *low <= FOLD_EPS)
                    FoldSlot(level, static_cast<size_t>(index));
            }
        }

        // --- ⑤ の制御: 粗くする / 戻す を決めて、木を作り直す ---
        void Control(int tick) {
            const bool shortage = m_shortageThisTick > 0;
            if (shortage) {
                ++m_counters.shortageTicks;
                m_counters.lastShortageTick = tick;
            }
            m_shortageThisTick = 0;

            if (shortage) {
                const int b = CoarsenableBoundary();
                if (b < 0) {
                    ++m_counters.cannotCoarsen;
                } else {
                    m_radius[b] -= 2 << b;
                    m_steps.push_back(b);
                    ++m_counters.coarsenEvents;
                    if (m_lastRestoreTick >= 0 && tick - m_lastRestoreTick <= OSCILLATION_WINDOW) {
                        ++m_counters.oscillations;
                        m_hold = std::min(m_hold * 2, HOLD_MAX);
                    }
                    m_lastCoarsenTick = tick;
                    m_lastChangeTick = tick;
                }
            } else if (!m_steps.empty() && tick - m_lastChangeTick >= m_hold) {
                const int b = m_steps.back();
                const int64_t predicted = static_cast<int64_t>(Used()) + PredictRestore(b);
                if (static_cast<double>(predicted) <= RESTORE_SHARE * m_capacity) {
                    m_radius[b] += 2 << b;
                    m_steps.pop_back();
                    ++m_counters.restoreEvents;
                    m_lastRestoreTick = tick;
                    m_lastChangeTick = tick;
                }
            }

            if (tick - m_lastCoarsenTick >= CALM_TICKS)
                m_hold = HOLD_TICKS;
            m_counters.hold = m_hold;

            Adjust();
            m_counters.coarsenSteps = static_cast<int>(m_steps.size());
            m_counters.peakSteps = std::max(m_counters.peakSteps, m_counters.coarsenSteps);
            m_counters.peakUsed = std::max(m_counters.peakUsed, Used());
        }

    private:
        uint32_t m_capacity = 0;
        std::vector<uint32_t> m_pool;
        std::vector<std::pair<int, int>> m_owner;  // ページ → (レベル, ブロック)
        std::vector<int32_t> m_free;
        std::array<std::vector<Slot>, LEVELS> m_slots;
        int m_radius[LEVELS - 1] = {};
        std::vector<int> m_steps;  // 粗くした境の番号(積み重ね。戻す時は後ろから)
        int64_t m_ledger = 0;      // 端数の帳簿(レベル 0 の単位)
        int64_t m_injected = 0;    // 出来事で入れた量(レベル 0 の単位)
        uint32_t m_shortageThisTick = 0;
        int m_lastChangeTick = -1000000;
        int m_lastRestoreTick = -1;
        int m_lastCoarsenTick = -1000000;
        int m_hold = HOLD_TICKS;
        Counters m_counters;

        static size_t IndexOf(int level, int x, int y, int z) {
            return static_cast<size_t>((z * Size(level, 1) + y) * Size(level, 0) + x);
        }

        static void CoordOf(int level, size_t index, int coord[3]) {
            const int i = static_cast<int>(index);
            coord[0] = i % Size(level, 0);
            coord[1] = (i / Size(level, 0)) % Size(level, 1);
            coord[2] = i / (Size(level, 0) * Size(level, 1));
        }

        // 体からブロックまでのチェビシェフの距離(レベル 0 のページの数)
        static int Distance(int level, const int coord[3]) {
            int distance = 0;
            for (int a = 0; a < 3; ++a) {
                const int lo = coord[a] << level;
                const int hi = (coord[a] + 1) << level;
                const int d = BODY_PAGE[a] < lo ? lo - BODY_PAGE[a] : (BODY_PAGE[a] >= hi ? BODY_PAGE[a] - hi + 1 : 0);
                distance = std::max(distance, d);
            }
            return distance;
        }

        uint32_t* Cells(const Slot& slot) { return &m_pool[size_t{static_cast<uint32_t>(slot.page)} * PAGE_CELLS]; }

        int32_t Allocate(int level, size_t index) {
            if (m_free.empty()) {
                ++m_counters.shortage;
                ++m_shortageThisTick;
                return -1;
            }
            const int32_t page = m_free.back();
            m_free.pop_back();
            m_owner[static_cast<size_t>(page)] = {level, static_cast<int>(index)};
            return page;
        }

        void Release(Slot& slot) {
            if (slot.page < 0)
                return;

            m_owner[static_cast<size_t>(slot.page)] = {-1, -1};
            m_free.push_back(slot.page);
            slot.page = -1;
        }

        // ページの値を一様へ畳む(和 ÷ 512 の余りは帳簿へ)
        void FoldSlot(int level, size_t index) {
            Slot& slot = m_slots[level][index];
            const uint32_t* cells = Cells(slot);
            uint64_t sum = 0;
            for (int i = 0; i < PAGE_CELLS; ++i)
                sum += cells[i];
            slot.uniform = static_cast<uint32_t>(sum / PAGE_CELLS);
            m_ledger += static_cast<int64_t>((sum % PAGE_CELLS) * Weight(level));
            Release(slot);
        }

        // 512 個の値をブロックに置く: ばらつきが FOLD_EPS 以下かページが取れなければ一様(余りは帳簿)
        void Place(int level, size_t index, const std::array<uint32_t, PAGE_CELLS>& values) {
            Slot& slot = m_slots[level][index];
            const auto [low, high] = std::minmax_element(values.begin(), values.end());
            if (*high - *low > FOLD_EPS) {
                slot.page = Allocate(level, index);
                if (slot.page >= 0) {
                    std::ranges::copy(values, Cells(slot));
                    return;
                }
            }
            uint64_t sum = 0;
            for (const uint32_t value : values)
                sum += value;
            slot.uniform = static_cast<uint32_t>(sum / PAGE_CELLS);
            m_ledger += static_cast<int64_t>((sum % PAGE_CELLS) * Weight(level));
        }

        uint32_t ValueAt(const Slot& slot, int cell) { return slot.page < 0 ? slot.uniform : Cells(slot)[cell]; }

        // --- 粗くする: 子 8 つ(全部が葉)→ 親(セルの和 ÷ 8・余りは帳簿。§6.1)---
        void Coarsen(int level, size_t index) {
            int coord[3];
            CoordOf(level, index, coord);
            std::array<uint32_t, PAGE_CELLS> values{};
            std::array<size_t, 8> children{};
            for (int o = 0; o < 8; ++o)
                children[static_cast<size_t>(o)] = IndexOf(level - 1, coord[0] * 2 + (o & 1),
                                                           coord[1] * 2 + ((o >> 1) & 1), coord[2] * 2 + (o >> 2));

            for (int z = 0; z < 8; ++z) {
                for (int y = 0; y < 8; ++y) {
                    for (int x = 0; x < 8; ++x) {
                        const int o = (x >> 2) | ((y >> 2) << 1) | ((z >> 2) << 2);
                        const Slot& child = m_slots[level - 1][children[static_cast<size_t>(o)]];
                        uint64_t sum = 0;
                        for (int k = 0; k < 8; ++k) {
                            const int cx = (x & 3) * 2 + (k & 1);
                            const int cy = (y & 3) * 2 + ((k >> 1) & 1);
                            const int cz = (z & 3) * 2 + (k >> 2);
                            sum += ValueAt(child, (cz * 8 + cy) * 8 + cx);
                        }
                        values[static_cast<size_t>((z * 8 + y) * 8 + x)] = static_cast<uint32_t>(sum / 8);
                        m_ledger += static_cast<int64_t>((sum % 8) * Weight(level - 1));
                    }
                }
            }

            for (const size_t child : children) {
                Release(m_slots[level - 1][child]);
                m_slots[level - 1][child].leaf = false;
            }
            m_slots[level][index].leaf = true;
            Place(level, index, values);
            ++m_counters.coarsenedBlocks;
        }

        // --- 細かくする: 親 → 子 8 つ(写す。量は厳密)---
        void Refine(int level, size_t index) {
            int coord[3];
            CoordOf(level, index, coord);
            Slot& parent = m_slots[level][index];
            for (int o = 0; o < 8; ++o) {
                const size_t child = IndexOf(level - 1, coord[0] * 2 + (o & 1), coord[1] * 2 + ((o >> 1) & 1),
                                             coord[2] * 2 + (o >> 2));
                Slot& slot = m_slots[level - 1][child];
                slot.leaf = true;
                slot.page = -1;
                if (parent.page < 0) {
                    slot.uniform = parent.uniform;
                    continue;
                }

                std::array<uint32_t, PAGE_CELLS> values{};
                for (int i = 0; i < PAGE_CELLS; ++i) {
                    const int x = (o & 1) * 4 + (i & 7) / 2;
                    const int y = ((o >> 1) & 1) * 4 + ((i >> 3) & 7) / 2;
                    const int z = (o >> 2) * 4 + (i >> 6) / 2;
                    values[static_cast<size_t>(i)] = Cells(parent)[(z * 8 + y) * 8 + x];
                }
                Place(level - 1, child, values);
            }
            Release(parent);
            parent.leaf = false;
            ++m_counters.refinedBlocks;
        }

        // 戻すとページが何枚増えるか(境 b を 1 シェル広げると細かくなるレベル b+1 の葉)
        int64_t PredictRestore(int b) {
            const int level = b + 1;
            int64_t added = 0;
            for (size_t index = 0; index < m_slots[level].size(); ++index) {
                const Slot& slot = m_slots[level][index];
                int coord[3];
                CoordOf(level, index, coord);
                if (!slot.leaf || slot.page < 0 || Distance(level, coord) >= m_radius[b] + (2 << b))
                    continue;

                added -= 1;
                const uint32_t* cells = &m_pool[size_t{static_cast<uint32_t>(slot.page)} * PAGE_CELLS];
                for (int o = 0; o < 8; ++o) {
                    uint32_t low = FULL;
                    uint32_t high = 0;
                    for (int i = 0; i < 64; ++i) {
                        const int x = (o & 1) * 4 + (i & 3);
                        const int y = ((o >> 1) & 1) * 4 + ((i >> 2) & 3);
                        const int z = (o >> 2) * 4 + (i >> 4);
                        low = std::min(low, cells[(z * 8 + y) * 8 + x]);
                        high = std::max(high, cells[(z * 8 + y) * 8 + x]);
                    }
                    added += high - low > FOLD_EPS ? 1 : 0;
                }
            }
            return added;
        }

        // 縮められる境(体から遠い順)。縮めた後も帯の幅がレベル b+1 のブロック 1 つ以上
        int CoarsenableBoundary() const {
            for (int b = LEVELS - 2; b >= 0; --b) {
                const int inner = b == 0 ? 0 : m_radius[b - 1];
                if (m_radius[b] - (2 << b) >= inner + (2 << b))
                    return b;
            }
            return -1;
        }

        // --- 木を輪の境に合わせる: 先に粗くする(ページを空ける)→ 細かくする ---
        void Adjust() {
            for (int level = LEVELS - 1; level >= 1; --level) {
                for (size_t index = 0; index < m_slots[level].size(); ++index) {
                    if (m_slots[level][index].leaf || !IsActive(level, index) || WantsRefined(level, index))
                        continue;

                    Collapse(level, index);
                }
            }
            for (int level = LEVELS - 1; level >= 1; --level) {
                for (size_t index = 0; index < m_slots[level].size(); ++index) {
                    if (m_slots[level][index].leaf && WantsRefined(level, index))
                        Refine(level, index);
                }
            }
        }

        // 親の側から見て、このブロックが木の中にある(葉か、葉の上)か
        bool IsActive(int level, size_t index) {
            if (m_slots[level][index].leaf)
                return true;

            int coord[3];
            CoordOf(level, index, coord);
            if (level == LEVELS - 1)
                return true;

            const size_t parent = IndexOf(level + 1, coord[0] / 2, coord[1] / 2, coord[2] / 2);
            return !m_slots[level + 1][parent].leaf && IsActive(level + 1, parent);
        }

        bool WantsRefined(int level, size_t index) const {
            int coord[3];
            CoordOf(level, index, coord);
            return Distance(level, coord) < m_radius[level - 1];
        }

        void Collapse(int level, size_t index) {
            if (m_slots[level][index].leaf)
                return;

            int coord[3];
            CoordOf(level, index, coord);
            for (int o = 0; o < 8; ++o)
                Collapse(level - 1, IndexOf(level - 1, coord[0] * 2 + (o & 1), coord[1] * 2 + ((o >> 1) & 1),
                                            coord[2] * 2 + (o >> 2)));
            Coarsen(level, index);
        }

        void CloudBlock(int level, int bx, int by, int bz, const double center[3], double radiusM, uint32_t amplitude) {
            const size_t index = IndexOf(level, bx, by, bz);
            Slot& slot = m_slots[level][index];
            if (!slot.leaf)
                return;

            const double cellM = PAGE_M * (1 << level) / 8.0;
            std::array<uint32_t, PAGE_CELLS> add{};
            uint64_t total = 0;
            for (int i = 0; i < PAGE_CELLS; ++i) {
                const double p[3] = {(bx * 8 + (i & 7) + 0.5) * cellM, (by * 8 + ((i >> 3) & 7) + 0.5) * cellM,
                                     (bz * 8 + (i >> 6) + 0.5) * cellM};
                const double dx = p[0] - center[0];
                const double dy = p[1] - center[1];
                const double dz = p[2] - center[2];
                const double r2 = dx * dx + dy * dy + dz * dz;
                if (r2 >= radiusM * radiusM)
                    continue;

                const double r = r2 > 0 ? std::sqrt(r2) : 0.0;
                const auto target = static_cast<uint32_t>(amplitude * (1.0 - r / radiusM));
                const uint32_t now = ValueAt(slot, i);
                add[static_cast<size_t>(i)] = target > now ? target - now : 0;
                total += add[static_cast<size_t>(i)];
            }
            if (total == 0)
                return;

            m_injected += static_cast<int64_t>(total * Weight(level));
            if (slot.page < 0) {
                slot.page = Allocate(level, index);
                if (slot.page < 0) {  // 取れない: 一様のまま平均を足す(量は厳密・形は失う)
                    slot.uniform += static_cast<uint32_t>(total / PAGE_CELLS);
                    m_ledger += static_cast<int64_t>((total % PAGE_CELLS) * Weight(level));
                    return;
                }
                std::fill_n(Cells(slot), PAGE_CELLS, slot.uniform);
            }
            uint32_t* cells = Cells(slot);
            for (int i = 0; i < PAGE_CELLS; ++i)
                cells[i] += add[static_cast<size_t>(i)];
        }
    };

    // --- 場面(決まった乱数)---
    struct Random {
        uint64_t state = 0x9E3779B97F4A7C15ull;
        double Next() {
            state = state * 6364136223846793005ull + 1442695040888963407ull;
            return static_cast<double>(state >> 11) / 9007199254740992.0;
        }
    };

    struct CloudSpec {
        double center[3];
        double radiusM;
        uint32_t amplitude;
    };

    CloudSpec RandomCloud(Random& random) {
        CloudSpec spec{};
        spec.center[0] = random.Next() * WORLD_PAGES[0] * PAGE_M;
        spec.center[1] = 2.0 + random.Next() * 18.0;
        spec.center[2] = random.Next() * WORLD_PAGES[2] * PAGE_M;
        spec.radiusM = 10.0 + random.Next() * 14.0;
        spec.amplitude = 20000 + static_cast<uint32_t>(random.Next() * 30000);
        return spec;
    }

    constexpr int TICKS = 1800;  // 30 s

    // steady: 30 個の雲を 30 ティックごとに満たし直す(需要がほぼ一定)
    // burst:  2 s まで 6 個・2 s に 80 個を一度に・その後は出来事なし(拡散で一様に戻る → 戻せるか)
    // flicker: 1 s ごとに新しい所に 40 個(需要が脈打つ。行き来しやすい)
    void Events(std::string_view scene, int tick, World& world, std::vector<CloudSpec>& fixed, Random& random) {
        if (scene == "steady") {
            if (tick == 0)
                for (int i = 0; i < 30; ++i)
                    fixed.push_back(RandomCloud(random));
            if (tick % 30 == 0)
                for (const CloudSpec& spec : fixed)
                    world.Cloud(spec.center, spec.radiusM, spec.amplitude);
            return;
        }
        if (scene == "burst") {
            if (tick == 0)
                for (int i = 0; i < 6; ++i)
                    fixed.push_back(RandomCloud(random));
            if (tick < 120 && tick % 30 == 0)
                for (const CloudSpec& spec : fixed)
                    world.Cloud(spec.center, spec.radiusM, spec.amplitude);
            if (tick == 120)
                for (int i = 0; i < 80; ++i) {
                    const CloudSpec spec = RandomCloud(random);
                    world.Cloud(spec.center, spec.radiusM, spec.amplitude);
                }
            return;
        }
        if (scene == "flicker" && tick % 60 == 0) {
            for (int i = 0; i < 40; ++i) {
                const CloudSpec spec = RandomCloud(random);
                world.Cloud(spec.center, spec.radiusM, spec.amplitude);
            }
        }
    }

    struct Result {
        Counters counters;
        uint32_t capacity = 0;
        bool overCap = false;
        bool conserved = true;
        int64_t ledger = 0;
        double maxUsedShare = 0;
        std::string shape;
        int lastShortageTick = -1;
        uint64_t fingerprint = 0;
    };

    Result Run(std::string_view scene, uint32_t capacity) {
        World world(capacity);
        Random random;
        std::vector<CloudSpec> fixed;
        Result result;
        result.capacity = capacity;
        uint64_t hash = 1469598103934665603ull;
        for (int tick = 0; tick < TICKS; ++tick) {
            Events(scene, tick, world, fixed, random);
            world.Diffuse();
            world.Fold();
            world.Control(tick);
            result.overCap = result.overCap || world.Used() > capacity;
            result.maxUsedShare = std::max(result.maxUsedShare, static_cast<double>(world.Used()) / capacity);
            hash = (hash ^ world.Used()) * 1099511628211ull;
            hash = (hash ^ static_cast<uint64_t>(world.Stats().coarsenSteps)) * 1099511628211ull;
            if (tick % 300 == 299 || tick == TICKS - 1) {
                const bool same = world.Total() == world.Injected();
                result.conserved = result.conserved && same;
                std::printf("  %-7s cap %5u | %5.1f s | 使用 %5u | 段 %d | 取れない(累計)%llu | %s\n",
                            std::string(scene).c_str(), capacity, (tick + 1) / 60.0, world.Used(),
                            world.Stats().coarsenSteps, static_cast<unsigned long long>(world.Stats().shortage),
                            world.Shape().c_str());
            }
        }
        result.counters = world.Stats();
        result.ledger = world.Ledger();
        result.shape = world.Shape();
        result.lastShortageTick = world.Stats().lastShortageTick;
        result.fingerprint = hash ^ static_cast<uint64_t>(world.Total());
        return result;
    }

    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        if (condition)
            return;

        ++failureCount;
        std::printf("合わない: %s\n", std::string(text).c_str());
    }

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> only;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--only" && i + 1 < argc) {
            std::string list = argv[++i];
            size_t start = 0;
            while (start <= list.size()) {
                const size_t comma = std::min(list.find(',', start), list.size());
                only.push_back(list.substr(start, comma - start));
                start = comma + 1;
            }
        }
    }

    std::printf(
        "| 場面 | 上限 | 使用の最大 | 取れないティック | 最後に取れなかった | 粗くした段(最大)| 粗く / 戻す | 行き来 | "
        "量 | 1 ティックの見込み(最大)|\n");
    for (const std::string_view scene : {"steady", "burst", "flicker"}) {
        if (!only.empty() && std::ranges::find(only, scene) == only.end())
            continue;

        // 1 回目: 上限なし(十分に大きいプール)で需要の山を測る → 2 回目: その半分を上限に(C-6)
        const Result uncapped = Run(scene, 20000);
        const uint32_t half = std::max(1u, uncapped.counters.peakUsed / 2);
        const Result capped = Run(scene, half);
        const Result again = Run(scene, half);

        for (const Result* result : {&uncapped, &capped}) {
            const Counters& c = result->counters;
            std::printf("| %s | %u | %u(%.0f %%)| %llu | %.2f s | %d(%d)| %d / %d | %d | %s | %.3f ms |\n",
                        std::string(scene).c_str(), result->capacity, c.peakUsed, 100.0 * result->maxUsedShare,
                        static_cast<unsigned long long>(c.shortageTicks),
                        c.lastShortageTick < 0 ? 0.0 : (c.lastShortageTick + 1) / 60.0, c.coarsenSteps, c.peakSteps,
                        c.coarsenEvents, c.restoreEvents, c.oscillations, result->conserved ? "厳密" : "合わない",
                        0.04 + 0.26e-3 * c.peakUsed);
        }

        Expect(uncapped.conserved && capped.conserved, std::format("{}: 量がビット単位で合う", scene));
        Expect(!capped.overCap, std::format("{}: ページが上限の内", scene));
        Expect(uncapped.counters.shortageTicks == 0, std::format("{}: 上限なしで取れない要求が無い", scene));
        Expect(capped.counters.peakSteps > 0, std::format("{}: 半分の上限で粗くした(計器が出る)", scene));
        Expect(capped.counters.cannotCoarsen == 0, std::format("{}: 一番粗い形で足りないティックが無い", scene));
        Expect(capped.fingerprint == again.fingerprint, std::format("{}: 同じ入力で同じ結果", scene));
        if (scene != "flicker")
            Expect(capped.counters.oscillations == 0, std::format("{}: 行き来しない", scene));
        if (scene == "burst")
            Expect(capped.counters.coarsenSteps == 0, std::format("{}: 収まった後に全部戻す", scene));
    }

    std::printf("%s(合わない %d)\n", failureCount == 0 ? "OK" : "NG", failureCount);
    return failureCount == 0 ? 0 : 1;
}
