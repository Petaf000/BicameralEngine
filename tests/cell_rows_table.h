// cell_rows_table.h — 反応の表の新しい行の形(design-cells §4.1)の作り手の定義を、GPU と CPU が読む整数の表(行 3 × uint4・物質 1 × uint4。
// shaders/bench/cell_rows.hlsli)へベイクし、表の網羅の検査(§4.3)を流す。捨てる試作(T-1449 = C-4)。今の reaction_table は変えない
// (置き換えの計画は docs/tickets/T-1449)。
//
// データの流れ: TableDefinition(物質・行・引きずり・同じセルに置かれうる組。試験か、今のパッケージの写し tests/cell_rows_coverage_test.cpp)
//   → Bake(名前の順に ID・行は入る物 1 の ID → 名前の順 = 行 ID の順)→ BakedTable(表 + 検査の結果)。誤りが 1 つでもあれば表を作らない。
// 検査(結果は Finding の一覧。表 1 枚の報告は ReportTable):
//   0 形: 知らない物質・係数・温度の範囲・速さが 0・隣の条件の面など(誤り)
//   1 押す物質 × 各量(D-701): 相 4 つ・温度・物・ほかの押す物質に行か引きずりが 1 つ以上(抜けは誤り。物の口は wt4 まで注意)
//   2 見え方の欄(物差しの ①): 全部の物質に見え方。それ自体では見えない物質は「何で見えるか」が要り、その決まりが効くこと(誤り)。
//     見え方は描画と同じ値(sim::SpeciesLook。それ自体が見えるかは光の値から。sim::BakeSpeciesLook。T-1451)。
//     押す物質がそれ自体では見えない(注意。D-701 の芯の案)
//   3 体積と明滅: 出る固い・粒・液体の体積 > 入る物の体積(注意 = 空きが要る)/ 行き来する 2 行の温度が重なる(注意 = 明滅)
//   4 9 種目が出来うる組: 置かれうる組から行で出来る物を足し切って 8 を超える組(注意 = §1.4 の溢れが常に起きる表)
// 浮動小数点は使わない。
#pragma once

#include <algorithm>
#include <expected>
#include <format>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bench/cell_rows.hlsli"
#include "core/aliases.h"
#include "sim/species_look.h"

namespace bicameral::cell_rows_test {

    using namespace bicameral::cell_rows;

    // --- 定義(人が書く値)---
    enum class Phase : uint8_t {
        Solid = CR_PHASE_SOLID,
        Granular = CR_PHASE_GRANULAR,
        Liquid = CR_PHASE_LIQUID,
        Gas = CR_PHASE_GAS,
    };

    inline const char* PhaseName(Phase phase) {
        switch (phase) {
            case Phase::Solid: return "固い";
            case Phase::Granular: return "粒";
            case Phase::Liquid: return "液体";
            case Phase::Gas: return "気体";
        }

        return "";
    }

    struct SpeciesDefinition {
        std::string name;
        Phase phase = Phase::Gas;
        bool pushed = false;  // 押す物質(D-701。パッケージの pushed)
        // 見え方(物差しの ①)。描画と同じベイクした値(パッケージの look → sim::BakeSpeciesLook)。flags = 0 = 書いていない
        sim::SpeciesLook look;
        uint32_t conductivityQ16 = 0;
    };

    struct TermDefinition {
        std::string species;
        uint32_t coefficient = CR_COEF_ONE;  // Q8(256 = 進行 1 に 1)
        bool ledger = false;                 // 出る物だけ: 帳簿へ(消える。D-720)
    };

    struct RowDefinition {
        std::string name;
        std::vector<TermDefinition> inputs;   // 1〜2
        std::vector<TermDefinition> outputs;  // 0〜3

        // --- 条件 ---
        uint32_t lowTemperature = 0;  // 1/16 K
        uint32_t highTemperature = 65535;
        uint32_t fullTemperature = 0;  // 0 = 傾き無し
        std::string partner;
        uint32_t partnerMin = 0;
        uint32_t partnerMax = CR_CAP;
        uint32_t speedFlags = 0;  // CR_ROW_SPEED_*
        uint32_t speedBits = 0;   // f16 の大きさのビット
        uint32_t neighborFace = CR_NO_FACE;
        uint32_t neighborWhat = CR_NEIGHBOR_NONE;
        int32_t neighborValue = 0;

        // --- 速さと熱 ---
        uint32_t rateA = 0;  // 残りの何割/秒(4096 = 全部)
        uint32_t rateB = 0;  // どれだけ/秒(量の単位)
        int32_t heat = 0;    // 進行 1.0 当たりの温度の変化(1/16 K)
    };

    struct DragDefinition {
        std::string a;  // "heat" か物質の名前
        std::string b;
    };

    // 同じセルに置かれうる組(材料のひな形・世界の初めの領域)
    struct CellSetDefinition {
        std::string name;
        std::vector<std::string> species;
    };

    struct TableDefinition {
        std::vector<SpeciesDefinition> species;
        std::vector<RowDefinition> rows;
        std::vector<DragDefinition> drags;
        std::vector<CellSetDefinition> cellSets;
        bool objectPort = false;  // 物(塊)と押す物質の口があるか(wt4。今は無い)
    };

    // --- 検査の結果 ---
    enum class Severity : uint8_t { Error, Warning };

    struct Finding {
        Severity severity = Severity::Error;
        uint32_t check = 0;  // 0 形・1〜4 = §4.3
        std::string text;
    };

    struct BakedTable {
        std::vector<CrWords4> rows;     // 行 × 3
        std::vector<CrWords4> species;  // 256(添字 = ID)
        std::vector<std::string> rowNames;
        std::vector<std::string> speciesNames;  // 添字 = ID
        std::map<std::string, uint32_t> ids;
        std::vector<Finding> findings;  // 注意だけ(誤りがあれば表を作らない)

        [[nodiscard]] CrTableView View() const { return {.rows = rows.data(), .species = species.data()}; }
        [[nodiscard]] uint32_t Id(const std::string& name) const {
            const auto found = ids.find(name);
            return found == ids.end() ? 0u : found->second;
        }
    };

    // --- 0 形 ---
    namespace detail {

        inline void Add(std::vector<Finding>& findings, Severity severity, uint32_t check, std::string text) {
            findings.push_back({.severity = severity, .check = check, .text = std::move(text)});
        }

        inline void CheckTerm(std::vector<Finding>& findings,
                              const std::map<std::string, const SpeciesDefinition*>& known, const RowDefinition& row,
                              const TermDefinition& term) {
            if (!known.contains(term.species))
                Add(findings, Severity::Error, 0, std::format("{}: 知らない物質 {}", row.name, term.species));
            if (term.coefficient == 0 || term.coefficient > 65535)
                Add(findings, Severity::Error, 0,
                    std::format("{}: {} の係数 {} が 1〜65535 の外", row.name, term.species, term.coefficient));
        }

        inline void CheckRowShape(std::vector<Finding>& findings,
                                  const std::map<std::string, const SpeciesDefinition*>& known,
                                  const RowDefinition& row) {
            if (row.inputs.empty() || row.inputs.size() > 2 || row.outputs.size() > 3)
                Add(findings, Severity::Error, 0, std::format("{}: 入る物 1〜2・出る物 0〜3 の外", row.name));
            for (const TermDefinition& term : row.inputs)
                CheckTerm(findings, known, row, term);
            for (const TermDefinition& term : row.outputs)
                CheckTerm(findings, known, row, term);

            std::set<std::string> outputs;
            for (const TermDefinition& term : row.outputs) {
                if (!outputs.insert(term.species).second)
                    Add(findings, Severity::Error, 0, std::format("{}: 出る物 {} が 2 回", row.name, term.species));
            }

            if (row.inputs.size() == 2 && row.inputs[0].species == row.inputs[1].species)
                Add(findings, Severity::Error, 0, std::format("{}: 入る物が同じ物質", row.name));
            if (row.lowTemperature > row.highTemperature || row.highTemperature > 65535)
                Add(findings, Severity::Error, 0,
                    std::format("{}: 温度の範囲 {}〜{} が u16(1/16 K)に入らない", row.name, row.lowTemperature,
                                row.highTemperature));
            if (row.fullTemperature != 0 &&
                (row.fullTemperature <= row.lowTemperature || row.fullTemperature > row.highTemperature))
                Add(findings, Severity::Error, 0, std::format("{}: 温度の傾きの満ちる所が範囲の外", row.name));
            if (row.heat < -32768 || row.heat > 32767)
                Add(findings, Severity::Error, 0, std::format("{}: 熱 {} が i16 の外", row.name, row.heat));
            if ((row.rateA == 0 && row.rateB == 0) || row.rateA > 65535 || row.rateB > 65535)
                Add(findings, Severity::Error, 0, std::format("{}: 速さ a・b が両方 0 か u16 の外", row.name));
            if (!row.partner.empty() && !known.contains(row.partner))
                Add(findings, Severity::Error, 0, std::format("{}: 知らない相手 {}", row.name, row.partner));
            if (row.partnerMin > row.partnerMax || row.partnerMax > CR_CAP)
                Add(findings, Severity::Error, 0, std::format("{}: 相手の量の範囲が誤り", row.name));
            if (row.neighborWhat != CR_NEIGHBOR_NONE &&
                (row.neighborFace >= 6 || row.neighborWhat > CR_NEIGHBOR_FILL_AT_LEAST || row.neighborValue < -32768 ||
                 row.neighborValue > 32767))
                Add(findings, Severity::Error, 0, std::format("{}: 隣の条件の面・何を・値が誤り", row.name));
        }

        // --- 1 押す物質 × 各量 ---
        inline bool RowTouches(const RowDefinition& row, const std::string& name) {
            const auto has = [&](const std::vector<TermDefinition>& terms) {
                return rng::any_of(terms, [&](const TermDefinition& term) { return term.species == name; });
            };
            return has(row.inputs) || row.partner == name;
        }

        inline bool DragBetween(const TableDefinition& table, const std::string& a, const std::string& b) {
            return rng::any_of(table.drags, [&](const DragDefinition& drag) {
                return (drag.a == a && drag.b == b) || (drag.a == b && drag.b == a);
            });
        }

        inline void CheckPushed(std::vector<Finding>& findings, const TableDefinition& table,
                                const std::map<std::string, const SpeciesDefinition*>& known) {
            const Phase phases[] = {Phase::Solid, Phase::Granular, Phase::Liquid, Phase::Gas};
            bool anyPushed = false;
            for (const SpeciesDefinition& pushed : table.species) {
                if (!pushed.pushed)
                    continue;

                anyPushed = true;
                for (const Phase phase : phases) {
                    bool representative = false;
                    bool covered = false;
                    for (const SpeciesDefinition& other : table.species) {
                        if (other.name == pushed.name || other.phase != phase)
                            continue;

                        representative = true;
                        covered = covered || DragBetween(table, pushed.name, other.name) ||
                                  rng::any_of(table.rows, [&](const RowDefinition& row) {
                                      return RowTouches(row, pushed.name) && RowTouches(row, other.name);
                                  });
                    }

                    if (!representative)
                        Add(findings, Severity::Warning, 1,
                            std::format("押す物質 {} × {}: 表にその相の物質が無い(調べていない)", pushed.name,
                                        PhaseName(phase)));
                    else if (!covered)
                        Add(findings, Severity::Error, 1,
                            std::format("押す物質 {} × {}: 行も引きずりも無い", pushed.name, PhaseName(phase)));
                }

                const bool heat = DragBetween(table, pushed.name, "heat") ||
                                  rng::any_of(table.rows, [&](const RowDefinition& row) {
                                      return RowTouches(row, pushed.name) &&
                                             (row.heat != 0 || row.lowTemperature > 0 || row.highTemperature < 65535);
                                  });
                if (!heat)
                    Add(findings, Severity::Error, 1,
                        std::format("押す物質 {} × 温度: 行も引きずりも無い", pushed.name));
                if (!table.objectPort)
                    Add(findings, Severity::Warning, 1,
                        std::format("押す物質 {} × 物: 物の口がまだ無い(wt4 の引きずりの口)", pushed.name));

                for (const SpeciesDefinition& other : table.species) {
                    if (!other.pushed || other.name == pushed.name)
                        continue;

                    const bool both = DragBetween(table, pushed.name, other.name) ||
                                      rng::any_of(table.rows, [&](const RowDefinition& row) {
                                          return RowTouches(row, pushed.name) && RowTouches(row, other.name);
                                      });
                    if (!both)
                        Add(findings, Severity::Error, 1,
                            std::format("押す物質 {} × 押す物質 {}: 行も引きずりも無い", pushed.name, other.name));
                }
            }

            if (!anyPushed)
                Add(findings, Severity::Warning, 1, "押す物質の印のある物質が無い(① を調べていない)");
            (void)known;
        }

        // --- 2 見え方 ---
        // name が入る物か相手になる行があるか(visibleOutput なら、その行が帳簿でない「それ自体が見える」物を出すこと)
        inline bool SeenThroughRow(const TableDefinition& table,
                                   const std::map<std::string, const SpeciesDefinition*>& known,
                                   const std::string& name, bool visibleOutput) {
            return rng::any_of(table.rows, [&](const RowDefinition& row) {
                if (!RowTouches(row, name))
                    return false;
                if (!visibleOutput)
                    return true;

                return rng::any_of(row.outputs, [&](const TermDefinition& term) {
                    const auto found = known.find(term.species);
                    return !term.ledger && found != known.end() && found->second->look.SelfVisible();
                });
            });
        }

        inline void CheckLook(std::vector<Finding>& findings, const TableDefinition& table,
                              const std::map<std::string, const SpeciesDefinition*>& known,
                              const SpeciesDefinition& species) {
            const sim::SpeciesLook& look = species.look;
            switch (look.Seen()) {
                case sim::SeenBy::Itself:
                    if (!look.SelfVisible())
                        Add(findings, Severity::Error, 2,
                            std::format("{}({}): それ自体は見えない(光の値で短い帯を吸わず・曲げず、光らない)のに、"
                                        "何で見えるか(seen_by)が無い",
                                        species.name, PhaseName(species.phase)));
                    break;
                case sim::SeenBy::Flame:
                    if (!SeenThroughRow(table, known, species.name, false))
                        Add(findings, Severity::Error, 2,
                            std::format("{}: 炎で見えるとしたが、入る物・相手になる行が無い(燃えない)", species.name));
                    break;
                case sim::SeenBy::Reaction:
                    if (!SeenThroughRow(table, known, species.name, true))
                        Add(findings, Severity::Error, 2,
                            std::format(
                                "{}: 行で出来る物で見えるとしたが、入る物・相手になる行がそれ自体の見える物を出さない",
                                species.name));
                    break;
                case sim::SeenBy::HeatHaze: break;
            }

            if (species.pushed && !look.SelfVisible())
                Add(findings, Severity::Warning, 2,
                    std::format(
                        "押す物質 {} がそれ自体では見えない(D-701 の芯の案は「押す物質はいつも見える」。未確認)",
                        species.name));
        }

        inline void CheckLooks(std::vector<Finding>& findings, const TableDefinition& table,
                               const std::map<std::string, const SpeciesDefinition*>& known) {
            for (const SpeciesDefinition& species : table.species) {
                if (!species.look.Written()) {
                    Add(findings, Severity::Error, 2, std::format("{}: 見え方の欄(look)が無い", species.name));
                    continue;
                }

                CheckLook(findings, table, known, species);
            }
        }

        // --- 3 体積と明滅 ---
        inline void CheckVolumeAndFlicker(std::vector<Finding>& findings, const TableDefinition& table,
                                          const std::map<std::string, const SpeciesDefinition*>& known) {
            for (const RowDefinition& row : table.rows) {
                uint64_t inputs = 0;
                uint64_t condensed = 0;
                for (const TermDefinition& term : row.inputs)
                    inputs += term.coefficient;
                for (const TermDefinition& term : row.outputs) {
                    const auto found = known.find(term.species);
                    if (!term.ledger && found != known.end() && found->second->phase != Phase::Gas)
                        condensed += term.coefficient;
                }

                // 足りない分はセルの空きから取る(§4.1)。満ちたセルでは進まない(実行時に待つ)ので注意
                if (condensed > inputs)
                    Add(findings, Severity::Warning, 3,
                        std::format("{}: 出る固い・粒・液体の体積 {} > 入る物の体積 {}(空きが要る)", row.name,
                                    condensed, inputs));
            }

            for (size_t first = 0; first < table.rows.size(); ++first) {
                for (size_t second = first + 1; second < table.rows.size(); ++second) {
                    const RowDefinition& a = table.rows[first];
                    const RowDefinition& b = table.rows[second];
                    const auto makes = [](const RowDefinition& row, const std::string& name) {
                        return rng::any_of(row.outputs,
                                           [&](const TermDefinition& term) { return term.species == name; });
                    };
                    // 行き来 = 互いの入る物を全部出す 2 行(押す物質など片方にしか無い入る物があれば行き来ではない)
                    const auto makesAll = [&](const RowDefinition& maker, const RowDefinition& user) {
                        return rng::all_of(user.inputs,
                                           [&](const TermDefinition& term) { return makes(maker, term.species); });
                    };
                    const bool inverse = makesAll(a, b) && makesAll(b, a);
                    const bool overlap = std::max(a.lowTemperature, b.lowTemperature) <=
                                         std::min(a.highTemperature, b.highTemperature);
                    // 速さの条件で分かれる(≥ v1 と ≤ v2・v2 < v1)なら重ならない
                    const auto speedApart = [](const RowDefinition& fast, const RowDefinition& slow) {
                        return (fast.speedFlags & CR_ROW_SPEED_AT_LEAST) != 0 &&
                               (slow.speedFlags & CR_ROW_SPEED_AT_MOST) != 0 &&
                               (fast.speedFlags & CR_ROW_SPEED_GAS) == (slow.speedFlags & CR_ROW_SPEED_GAS) &&
                               slow.speedBits < fast.speedBits;
                    };
                    if (inverse && overlap && !speedApart(a, b) && !speedApart(b, a))
                        Add(findings, Severity::Warning, 3,
                            std::format("{} ⇄ {}: 行き来する 2 行の温度が {}〜{}(1/16 K)で重なる(明滅)", a.name, b.name,
                                        std::max(a.lowTemperature, b.lowTemperature),
                                        std::min(a.highTemperature, b.highTemperature)));
                }
            }
        }

        // --- 4 9 種目が出来うる組 ---
        // 組の物 + 世界のどこかに出来うる気体(気体は流れて来る)から、入る物が揃う行の出る物を足し切る
        inline std::set<std::string> Close(const TableDefinition& table, std::set<std::string> present) {
            for (bool grew = true; grew;) {
                grew = false;
                for (const RowDefinition& row : table.rows) {
                    const bool ready = rng::all_of(
                        row.inputs, [&](const TermDefinition& term) { return present.contains(term.species); });
                    const bool partner = row.partner.empty() || row.partnerMin == 0 || present.contains(row.partner);
                    if (!ready || !partner)
                        continue;

                    for (const TermDefinition& term : row.outputs) {
                        if (!term.ledger)
                            grew = present.insert(term.species).second || grew;
                    }
                }
            }

            return present;
        }

        inline void CheckNinth(std::vector<Finding>& findings, const TableDefinition& table,
                               const std::map<std::string, const SpeciesDefinition*>& known) {
            std::set<std::string> gases;
            for (bool grew = true; grew;) {
                grew = false;
                for (const CellSetDefinition& set : table.cellSets) {
                    std::set<std::string> present(set.species.begin(), set.species.end());
                    present.insert(gases.begin(), gases.end());
                    for (const std::string& name : Close(table, present)) {
                        const auto found = known.find(name);
                        if (found != known.end() && found->second->phase == Phase::Gas)
                            grew = gases.insert(name).second || grew;
                    }
                }
            }

            for (const CellSetDefinition& set : table.cellSets) {
                std::set<std::string> present(set.species.begin(), set.species.end());
                present.insert(gases.begin(), gases.end());
                const std::set<std::string> closed = Close(table, present);
                if (closed.size() <= CR_SLOTS)
                    continue;

                std::string names;
                for (const std::string& name : closed)
                    names += (names.empty() ? "" : "・") + name;
                Add(findings, Severity::Warning, 4,
                    std::format("{}: 同じセルに居うる物 {} 種(9 種目が出来うる = 溢れが起きる): {}", set.name,
                                closed.size(), names));
            }
        }

        inline CrWords4 PackRow(const RowDefinition& row, const std::map<std::string, uint32_t>& ids) {
            const auto id = [&](const std::string& name) {
                return name.empty() ? 0u : ids.at(name);
            };
            const auto term = [&](const std::vector<TermDefinition>& terms, size_t index) {
                return index < terms.size() ? std::pair{id(terms[index].species), terms[index].coefficient}
                                            : std::pair{0u, 0u};
            };
            const auto [in1, c1] = term(row.inputs, 0);
            const auto [in2, c2] = term(row.inputs, 1);
            const auto [out1, d1] = term(row.outputs, 0);
            const auto [out2, d2] = term(row.outputs, 1);
            const auto [out3, d3] = term(row.outputs, 2);
            uint32_t flags = row.speedFlags;
            for (size_t index = 0; index < row.outputs.size(); ++index)
                flags |= row.outputs[index].ledger ? (1u << index) : 0u;

            return {.x = in1 | (in2 << 8) | (out1 << 16) | (out2 << 24),
                    .y = c1 | (c2 << 16),
                    .z = d1 | (d2 << 16),
                    .w = out3 | (flags << 8) | (d3 << 16)};
        }

    }  // namespace detail

    // --- ベイク ---
    inline std::expected<BakedTable, std::vector<Finding>> Bake(const TableDefinition& table) {
        std::vector<Finding> findings;
        std::map<std::string, const SpeciesDefinition*> known;
        for (const SpeciesDefinition& species : table.species) {
            if (!known.emplace(species.name, &species).second)
                detail::Add(findings, Severity::Error, 0, std::format("物質 {} が 2 回", species.name));
        }

        if (known.size() > 255)
            detail::Add(findings, Severity::Error, 0, std::format("物質 {} 種 > 255(ID u8)", known.size()));
        for (const RowDefinition& row : table.rows)
            detail::CheckRowShape(findings, known, row);

        detail::CheckPushed(findings, table, known);
        detail::CheckLooks(findings, table, known);
        detail::CheckVolumeAndFlicker(findings, table, known);
        detail::CheckNinth(findings, table, known);
        if (rng::any_of(findings, [](const Finding& finding) { return finding.severity == Severity::Error; }))
            return std::unexpected(std::move(findings));

        // ID は名前のバイト順(1〜)。行は入る物 1 の ID → 名前の順(= 行 ID の順)
        BakedTable baked;
        baked.species.assign(256, CrWords4{0, 0, 0, 0});
        baked.speciesNames.assign(1, "");
        for (const auto& [name, species] : known) {
            const auto id = static_cast<uint32_t>(baked.speciesNames.size());
            baked.ids[name] = id;
            baked.speciesNames.push_back(name);
            baked.species[id].x = static_cast<uint32_t>(species->phase) |
                                  ((species->pushed ? CR_SPECIES_PUSHED : 0u) << 8);
            baked.species[id].z = species->conductivityQ16;
        }

        std::vector<const RowDefinition*> order;
        for (const RowDefinition& row : table.rows)
            order.push_back(&row);
        rng::sort(order, [&](const RowDefinition* a, const RowDefinition* b) {
            const uint32_t idA = baked.Id(a->inputs.front().species);
            const uint32_t idB = baked.Id(b->inputs.front().species);
            return idA != idB ? idA < idB : a->name < b->name;
        });

        for (const RowDefinition* row : order) {
            const auto index = static_cast<uint32_t>(baked.rowNames.size());
            const uint32_t owner = baked.Id(row->inputs.front().species);
            CrWords4& species = baked.species[owner];
            if ((species.y >> 16) == 0)
                species.y = index;
            species.y += 1u << 16;
            if (row->neighborWhat != CR_NEIGHBOR_NONE)
                species.x |= CR_SPECIES_NEIGHBOR_ROWS << 8;
            if (row->neighborWhat == CR_NEIGHBOR_FILL_AT_MOST || row->neighborWhat == CR_NEIGHBOR_FILL_AT_LEAST)
                species.x |= CR_SPECIES_NEIGHBOR_FILL << 8;

            baked.rowNames.push_back(row->name);
            baked.rows.push_back(detail::PackRow(*row, baked.ids));
            baked.rows.push_back({.x = row->lowTemperature | (row->highTemperature << 16),
                                  .y = row->fullTemperature | ((static_cast<uint32_t>(row->heat) & 0xFFFFu) << 16),
                                  .z = (row->partner.empty() ? 0u : baked.Id(row->partner)) | (row->neighborFace << 8) |
                                       (row->neighborWhat << 16),
                                  .w = row->partnerMin | (row->partnerMax << 16)});
            baked.rows.push_back({.x = row->speedBits | ((static_cast<uint32_t>(row->neighborValue) & 0xFFFFu) << 16),
                                  .y = row->rateA | (row->rateB << 16),
                                  .z = 0,
                                  .w = 0});
        }

        baked.findings = std::move(findings);
        return baked;
    }

    // 検査の結果の表 1 枚(Markdown の行)。誤りと注意を検査ごとに数える
    inline std::vector<std::string> ReportTable(const std::vector<Finding>& findings) {
        const char* names[] = {"0 形", "1 押す物質 × 各量", "2 見え方の欄", "3 体積と明滅", "4 9 種目が出来うる組"};
        std::vector<std::string> lines{"| 検査 | 誤り | 注意 | 例 |", "|---|---|---|---|"};
        for (uint32_t check = 0; check < 5; ++check) {
            uint32_t errors = 0;
            uint32_t warnings = 0;
            std::string example;
            for (const Finding& finding : findings) {
                if (finding.check != check)
                    continue;
                (finding.severity == Severity::Error ? errors : warnings) += 1;
                if (example.empty())
                    example = finding.text;
            }
            lines.push_back(std::format("| {} | {} | {} | {} |", names[check], errors, warnings, example));
        }

        return lines;
    }

}  // namespace bicameral::cell_rows_test
