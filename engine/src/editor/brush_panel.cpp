// brush_panel.cpp — 世界に物を置く筆のパネル(T-0222・T-0245・D-449)。流れは brush_panel.h。
#include "editor/brush_panel.h"

#include <algorithm>
#include <array>
#include <format>
#include <iterator>

#include <imgui.h>

#include "common/probe_surface.hlsli"
#include "core/log.h"
#include "editor/surface_pick.h"

namespace bicameral::editor {
    namespace {

        static_assert(lab::LAB_MAX_FILL_SPECIES == sim::PROBE_PLACE_MAX_SPECIES,
                      "材料の行の数 = 置くコマンドの物質の数");

        constexpr int MAX_TEMPERATURE_KELVIN = 6000;  // common/probe_place.hlsli の温度の上限
        constexpr auto MAX_SIZE = static_cast<int>(sim::PROBE_PLACE_MAX_RADIUS);

        // --- --auto-place の 1 回ずつの筆の運び(フレーム・材料・形・当たるはずか)---
        // 木箱の左の空気に木の球を置く → その中心に木炭を足す → 木の球に仮の魔素を足す(材料の一覧に魔素がある確認。T-0225)
        // → 格子の角にはみ出す 1 セル → 格子の端からはみ出す大きな空気の足し → 半径が上限を超える(当たらない)
        // → 木の球に火を付ける(つつき)。当たるのは 5 つ
        struct AutoStroke {
            uint64_t frame;
            std::string_view material;  // 材料の鍵(サンプルのパッケージの material_templates。T-0399)
            sim::ProbePlaceShape shape;
            bool expectApplied;
        };

        constexpr uint32_t AUTO_CENTER_X = 20;
        constexpr uint32_t AUTO_CENTER_Y = 32;
        constexpr uint64_t AUTO_IGNITE_FRAME = 16;

        constexpr std::array<AutoStroke, 6> AUTO_STROKES = {{
            {.frame = 6,
             .material = "wood",
             .shape = {.x = AUTO_CENTER_X, .y = AUTO_CENTER_Y, .z = sim::PROBE_VIEW_Z, .radius = 3},
             .expectApplied = true},
            {.frame = 8,
             .material = "charcoal",
             .shape = {.x = AUTO_CENTER_X, .y = AUTO_CENTER_Y, .z = sim::PROBE_VIEW_Z, .radius = 1, .replace = false},
             .expectApplied = true},
            {.frame = 9,
             .material = "mana_test",
             .shape = {.x = AUTO_CENTER_X, .y = AUTO_CENTER_Y, .z = sim::PROBE_VIEW_Z, .radius = 2, .replace = false},
             .expectApplied = true},
            {.frame = 10,
             .material = "carbon_dioxide",
             .shape = {.x = 0, .y = 0, .z = 0, .radius = 0, .temperatureMilliKelvin = 900000},
             .expectApplied = true},
            {.frame = 12,
             .material = "air",
             .shape = {.x = 63, .y = 63, .z = 40, .radius = sim::PROBE_PLACE_MAX_RADIUS, .replace = false},
             .expectApplied = true},
            {.frame = 14,
             .material = "wood",
             .shape = {.x = 40, .y = 10, .z = 10, .radius = sim::PROBE_PLACE_MAX_RADIUS + 1},
             .expectApplied = false},
        }};

        // --- --auto-place のドラッグ(T-0245)---
        // フレーム 18: 木の直方体(半幅 1・2・0。置き換え)を (8, 44) で押し、(12, 44)・(20, 46) へ動かす。間隔 1 で 13 個のうち
        //   1 フレームの上限の 8 個 → 19: 離す(残りの 5 個を続きから)。22: 自由に組んだ材料(木炭を g で・仮の魔素を mol で。900 K)の
        //   z の軸の円柱(半径 1・厚さ 1)を足すで (40, 48) から (52, 48) へ。重ならない間隔 3 で 5 個。合わせて 18 個が当たる
        constexpr uint64_t AUTO_PAINT_BOX_FRAME = 18;
        constexpr uint64_t AUTO_PAINT_RELEASE_FRAME = 19;
        constexpr uint64_t AUTO_PAINT_CYLINDER_FRAME = 22;
        constexpr uint32_t AUTO_PAINT_STEPS = 3;
        constexpr uint32_t AUTO_PAINTED = 18;

        // --- --auto-place の元に戻す(T-0278・ADR-0101)---
        // フレーム 23: 円柱の後につつく(元に戻した運びより後のコマンドは、流し直しで残る)。26 以降: 投げた置くコマンドが全部
        //   届いたら、最後の運び(円柱 5 個)を元に戻す → 流し直しが戻す前の最後の状態まで届いたら、次の運び(直方体のドラッグ
        //   13 個。2 フレームに分かれた 1 つの運び)を元に戻す。残る置いたのは 1 回ずつの 5 つだけ
        constexpr uint64_t AUTO_AFTER_POKE_FRAME = 23;
        constexpr uint64_t AUTO_UNDO_FRAME = 26;
        constexpr uint32_t AUTO_UNDO_COUNT = 2;
        constexpr uint32_t AUTO_UNDONE_COMMANDS = 18;

        // --- --auto-place の面に沿って塗る(T-0332)---
        // 2 つ目の元に戻すが済んだ後(残る置いたのは 1 回ずつの 5 つで、木箱の東の壁から離れている)に、+x の側から -x へ向く決まった光線
        // (画面の画素ではなく格子の座標。カメラに依らない)で、物の印から拾ったセルに木の 1 セル(球・半径 0・置き換え)を z = 30 の
        // y = 29 で押し、y = 31・34 へドラッグする。拾うのは東の壁 x = 35 の外に接する x = 36(初めの世界の木箱 28〜35。
        // 試験のパッケージの world_cells.luau)で、(36, 29〜34, 30) に間隔 1 で 6 個が当たる
        constexpr float AUTO_SURFACE_ORIGIN_X = 60.5f;
        constexpr uint32_t AUTO_SURFACE_X = 36;
        constexpr uint32_t AUTO_SURFACE_Z = 30;
        constexpr std::array<uint32_t, 3> AUTO_SURFACE_Y = {29, 31, 34};
        constexpr uint32_t AUTO_SURFACE_PAINTED = 6;

        constexpr size_t MAX_UNDO_STROKES = 64;  // 控える運び(古いものから忘れる。保存点より古い運びはどうせ戻せない)

        render::CellCoordinate AutoCell(uint32_t x, uint32_t y) {
            return {.x = x, .y = y, .z = sim::PROBE_VIEW_Z};
        }

        BrushCell ToBrushCell(const render::CellCoordinate& cell) {
            return {cell.x, cell.y, cell.z};
        }

    }  // namespace

    void BrushPanel::UseTable(std::shared_ptr<const sim::BakedReactionTable> table, uint64_t version) {
        if (table == nullptr || (m_table != nullptr && version == m_tableVersion))
            return;

        // --- 材料の行の物質 ID を名前で新しい表へ(初めの表ならパッケージの既定のひな形と温度を読み込む。T-0399)---
        const bool first = m_table == nullptr;
        if (!first)
            RemapMaterialRows(*m_table, *table, m_rows);

        m_table = std::move(table);
        m_tableVersion = version;
        m_materials = sim::MakeLabMaterials(*m_table);
        if (!first)
            return;

        const sim::MaterialTemplates& templates = m_table->templates;
        m_preset = templates.placeMaterial.value_or(0);
        if (templates.temperatureMilliKelvin > 0)
            m_temperatureKelvin = templates.temperatureMilliKelvin / 1000;

        if (m_preset < m_materials.size())
            LoadMaterialRows(m_materials[m_preset], m_rows);
    }

    const sim::LabMaterial* BrushPanel::FindMaterial(std::string_view key) const {
        return sim::FindLabMaterial(m_materials, key);
    }

    // --- 形 ---

    uint32_t BrushPanel::TemperatureMilliKelvin() const {
        return static_cast<uint32_t>(std::clamp(m_temperatureKelvin, 1, MAX_TEMPERATURE_KELVIN)) * 1000u;
    }

    sim::ProbePlaceShape BrushPanel::MakeShape(const BrushCell& center) const {
        sim::ProbePlaceShape shape{.x = center[0],
                                   .y = center[1],
                                   .z = center[2],
                                   .radius = static_cast<uint32_t>(m_radiusCells),
                                   .replace = m_replace,
                                   .temperatureMilliKelvin = TemperatureMilliKelvin()};
        if (m_shape == ShapeKind::Box) {
            shape.kind = sim::PROBE_PLACE_SHAPE_BOX;
            shape.size2 = static_cast<uint32_t>(m_halfY);
            shape.size3 = static_cast<uint32_t>(m_halfZ);
        } else if (m_shape == ShapeKind::Cylinder) {
            shape.kind = sim::PROBE_PLACE_SHAPE_CYLINDER;
            shape.size2 = static_cast<uint32_t>(m_halfLength);
            shape.size3 = static_cast<uint32_t>(m_axis);
        }

        return shape;
    }

    sim::Command BrushPanel::PlaceCommand(uint32_t sequence, const sim::ProbePlaceShape& shape,
                                          std::span<const sim::SpeciesAmount> contents) const {
        const uint32_t cell = m_volume.cellSizeMm;
        sim::WorldPlace place{.center = m_volume.CellCenter(shape.x, shape.y, shape.z),
                              .size1Mm = shape.radius * cell,
                              .size2Mm = shape.size2 * cell,
                              .replace = shape.replace,
                              .temperatureMilliKelvin = shape.temperatureMilliKelvin};
        if (shape.kind == sim::PROBE_PLACE_SHAPE_CYLINDER) {
            place.kind = sim::WorldPlaceKind::Cylinder;
            place.axis = shape.size3;
        } else {
            place.kind = shape.kind == sim::PROBE_PLACE_SHAPE_BOX ? sim::WorldPlaceKind::Box
                                                                  : static_cast<sim::WorldPlaceKind>(shape.kind);
            place.size3Mm = shape.size3 * cell;
        }

        std::vector<sim::WorldPlaceAmount> amounts;
        amounts.reserve(contents.size());
        for (const sim::SpeciesAmount& amount : contents)
            amounts.push_back({.species = amount.species,
                               .micromolesPerCubicMeter = sim::DensityFromCellAmount(amount.amount, cell)});

        return sim::MakeWorldPlaceCommand(0, sequence, place, amounts);
    }

    sim::Command BrushPanel::PokeCommand(uint32_t sequence, uint32_t x, uint32_t y, uint32_t z) const {
        return sim::MakeWorldPokeCommand(0, sequence, m_volume.CellCenter(x, y, z));
    }

    // 形を囲む箱の半幅(common/probe_place.hlsli の ProbeDecodePlace と同じ。ドラッグの間隔に使う)
    BrushExtents BrushPanel::Extents() const {
        const auto radius = static_cast<uint32_t>(m_radiusCells);
        if (m_shape == ShapeKind::Box)
            return {radius, static_cast<uint32_t>(m_halfY), static_cast<uint32_t>(m_halfZ)};

        BrushExtents extents = {radius, radius, radius};
        if (m_shape == ShapeKind::Cylinder)
            extents[static_cast<size_t>(m_axis)] = static_cast<uint32_t>(m_halfLength);

        return extents;
    }

    // --- コマンド ---

    std::vector<sim::Command> BrushPanel::Paint(std::span<const render::CellCoordinate> pressed,
                                                std::span<const render::CellCoordinate> dragged, bool released,
                                                size_t waitingCommands, uint32_t& sequence) {
        std::vector<sim::Command> commands;
        if (m_table == nullptr)
            return commands;

        const std::vector<sim::SpeciesAmount> contents = ComposeMaterial(*m_table, m_rows, TemperatureMilliKelvin());
        if (contents.empty())
            return commands;  // 材料が空(パネルに出す)

        std::vector<BrushCell> pressedCells;
        std::vector<BrushCell> draggedCells;
        std::ranges::transform(pressed, std::back_inserter(pressedCells), ToBrushCell);
        std::ranges::transform(dragged, std::back_inserter(draggedCells), ToBrushCell);

        if (!pressedCells.empty())
            BeginStroke();

        const std::vector<BrushCell> dabs = m_stroke.Paint(pressedCells, draggedCells, released, Extents(), !m_replace,
                                                           BrushStroke::Budget(waitingCommands));
        for (const BrushCell& dab : dabs) {
            if (!m_strokes.empty())
                m_strokes.back().push_back(sequence);

            commands.push_back(PlaceCommand(sequence++, MakeShape(dab), contents));
        }

        m_paintedCount += static_cast<uint32_t>(commands.size());

        return commands;
    }

    void BrushPanel::NotePlaced(uint64_t tick, const render::CellCoordinate& cell) {
        m_placedCount += 1;
        m_placedTicks.push_back(tick);
        m_lastPlaced = std::format("刻み {} に ({}, {}, {}) を中心に置いた", tick, cell.x, cell.y, cell.z);
        Log(Channel::Sim, Level::Info, "筆: {}", m_lastPlaced);
    }

    // --- 元に戻す(T-0278・ADR-0101)---

    // 運びを始める(コマンドをまだ 1 つも作っていない運びは使い回す)
    void BrushPanel::BeginStroke() {
        if (!m_strokes.empty() && m_strokes.back().empty())
            return;

        m_redo.clear();  // 新しい運びを始めたら、やり直しの列は捨てる(T-0497)
        m_strokes.emplace_back();
        if (m_strokes.size() > MAX_UNDO_STROKES)
            m_strokes.erase(m_strokes.begin());
    }

    std::span<const uint32_t> BrushPanel::LastStroke() const {
        if (m_strokes.empty())
            return {};

        return m_strokes.back();
    }

    void BrushPanel::NoteUndone(uint64_t firstTick, uint64_t rewindTick, const sim::WorldTickSummary& latest,
                                UndoneStroke undone) {
        const size_t count = m_strokes.empty() ? 0 : m_strokes.back().size();
        if (!m_strokes.empty()) {
            undone.sequences = std::move(m_strokes.back());
            m_strokes.pop_back();
            m_redo.push_back(std::move(undone));
        }

        m_autoUndone += m_autoRunning ? 1 : 0;
        m_autoUndoneCommands += m_autoRunning ? static_cast<uint32_t>(count) : 0;
        if (rewindTick == UINT64_MAX) {
            m_undoMessage = std::format("元に戻した: {} 個(まだ世界へ送っていなかったので除いただけ)", count);
        } else {
            m_undoMessage = std::format("元に戻した: {} 個(刻み {} に置いた運び。刻み {} の保存点から流し直す)", count,
                                        firstTick, rewindTick);
            // 戻す前に読み戻した状態にその運びが入っていたなら、流し直した同じ刻みの状態は違うはず
            if (latest.tick > firstTick)
                m_undoChecks.push_back({.tick = latest.tick, .hashBefore = latest.WorldHash()});
        }

        Log(Channel::Sim, Level::Info, "筆: {}", m_undoMessage);
    }

    void BrushPanel::NoteUndoFailed(std::string reason) {
        m_undoMessage = std::format("元に戻せない: {}", reason);
        m_autoUndoFailed = m_autoUndoFailed || m_autoRunning;
        Log(Channel::Sim, Level::Warning, "筆: {}", m_undoMessage);
    }

    void BrushPanel::NoteRedone(uint64_t rewindTick) {
        if (m_redo.empty())
            return;

        const size_t count = m_redo.back().sequences.size();
        m_strokes.push_back(std::move(m_redo.back().sequences));
        m_redo.pop_back();
        m_undoMessage = rewindTick == UINT64_MAX
                            ? std::format("やり直した: {} 個(まだ世界へ送っていなかった分を戻した)", count)
                            : std::format("やり直した: {} 個(刻み {} の保存点から流し直す)", count, rewindTick);
        Log(Channel::Sim, Level::Info, "筆: {}", m_undoMessage);
    }

    void BrushPanel::NoteRedoFailed(std::string reason) {
        m_undoMessage = std::format("やり直せない: {}", reason);
        Log(Channel::Sim, Level::Warning, "筆: {}", m_undoMessage);
    }

    void BrushPanel::ForgetStrokesFrom(uint32_t sequence) {
        const auto madeAfter = [&](const BrushStrokeSequences& stroke) {
            return std::ranges::any_of(stroke, [&](uint32_t value) { return value >= sequence; });
        };

        std::erase_if(m_strokes, madeAfter);
        std::erase_if(m_redo, [&](const UndoneStroke& undone) { return madeAfter(undone.sequences); });
    }

    std::vector<sim::Command> BrushPanel::StrokeOnce(const sim::ProbePlaceShape& shape, std::string_view material,
                                                     uint32_t& sequence) {
        const sim::LabMaterial* found = FindMaterial(material);
        if (found == nullptr) {
            Log(Channel::Sim, Level::Error, "筆: 材料「{}」が反応表に無い", material);
            return {};
        }

        BeginStroke();
        m_strokes.back().push_back(sequence);

        return {PlaceCommand(sequence++, shape, found->contents)};
    }

    void BrushPanel::NoteRewound(uint64_t tick) {
        std::erase_if(m_placedTicks, [&](uint64_t placed) { return placed >= tick; });
    }

    void BrushPanel::NoteHash(uint64_t tick, uint64_t worldHash) {
        for (UndoCheck& check : m_undoChecks) {
            if (check.observed || check.tick != tick)
                continue;

            check.observed = true;
            check.changed = worldHash != check.hashBefore;
            Log(Channel::Sim, check.changed ? Level::Info : Level::Error, "筆: 元に戻した後の刻み {} の状態は{}", tick,
                check.changed ? "戻す前と違う(運びを除けた)" : "戻す前と同じ(運びが除けていない)");
        }
    }

    // --- パネル ---

    void BrushPanel::Build() {
        ImGui::SetNextWindowPos({16.0f, 520.0f}, ImGuiCond_FirstUseEver);
        ImGui::Begin("筆(世界に置く)", nullptr, ImGuiWindowFlags_AlwaysAutoResize);

        if (m_table == nullptr) {
            ImGui::TextUnformatted("反応表がまだ無い");
            ImGui::End();
            return;
        }

        ImGui::Checkbox("筆を持つ(左ボタンで置く・ドラッグで塗る。外すとつつき)", &m_holding);
        BuildShape();
        BuildMaterial();

        ImGui::SeparatorText("置き方");
        if (ImGui::RadioButton("置き換え", m_replace))
            m_replace = true;

        ImGui::SameLine();
        if (ImGui::RadioButton("足す", !m_replace))
            m_replace = false;

        ImGui::SeparatorText("当て方");
        if (ImGui::RadioButton("断面", !m_onSurface))
            m_onSurface = false;

        ImGui::SameLine();
        if (ImGui::RadioButton("面に沿って", m_onSurface))
            m_onSurface = true;

        if (m_onSurface) {
            ImGui::TextDisabled(
                "カーソルの光線が最初に当たる物のセルの手前に置く(物 = 物質量の合計が %llu mol 以上のセル。仮)。",
                static_cast<unsigned long long>(sim::PROBE_SURFACE_THRESHOLD_MICROMOLES / 1000000));
            ImGui::TextDisabled("物に当たらなければ断面。ドラッグの間は押した時の面で塗る(数フレーム前の世界)");
        }

        ImGui::TextDisabled("ドラッグの間隔: 置き換え = 半幅ごと・足す = 重ならない間隔(2 × 半幅 + 1)");
        ImGui::TextDisabled("1 フレームに %u 個まで・待っているコマンドが %zu 個を超える間は待つ",
                            BrushStroke::MAX_DABS_PER_FRAME, BrushStroke::MAX_WAITING_COMMANDS);
        ImGui::Text("投げた %u・置いた回数 %u", m_paintedCount, m_placedCount);
        if (!m_lastPlaced.empty())
            ImGui::TextUnformatted(m_lastPlaced.c_str());

        BuildUndo();
        ImGui::End();
    }

    void BrushPanel::BuildUndo() {
        ImGui::SeparatorText("元に戻す");
        const bool empty = LastStroke().empty() || Stroking();
        ImGui::BeginDisabled(empty);
        if (ImGui::Button("最後の運びを元に戻す (Ctrl+Z)"))
            m_undoRequested = true;

        ImGui::EndDisabled();
        // 文字の入力中は入力欄の Ctrl+Z が先(RouteGlobal は焦点のある窓より後)
        if (!empty && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Z, ImGuiInputFlags_RouteGlobal))
            m_undoRequested = true;

        ImGui::SameLine();
        ImGui::BeginDisabled(m_redo.empty());
        if (ImGui::Button("やり直す (Ctrl+Y)"))
            m_redoRequested = true;

        ImGui::EndDisabled();
        if (!m_redo.empty() && ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_Y, ImGuiInputFlags_RouteGlobal))
            m_redoRequested = true;

        ImGui::SameLine();
        ImGui::TextDisabled("控えた運び %zu・やり直せる %zu", m_strokes.size(), m_redo.size());
        ImGui::TextDisabled("保存点へ戻して、その運びを除いて(やり直しは戻して)今の刻みまで流し直す");
        ImGui::TextDisabled(
            "編集の状態では何回でも戻せる。プレイ中は最近約 12 秒の運びだけ(プレイ前に置いたものはやめてから)");
        if (!m_undoMessage.empty())
            ImGui::TextUnformatted(m_undoMessage.c_str());
    }

    void BrushPanel::BuildShape() {
        ImGui::SeparatorText("形");
        int shape = static_cast<int>(m_shape);
        ImGui::RadioButton("球", &shape, static_cast<int>(ShapeKind::Sphere));
        ImGui::SameLine();
        ImGui::RadioButton("直方体", &shape, static_cast<int>(ShapeKind::Box));
        ImGui::SameLine();
        ImGui::RadioButton("円柱", &shape, static_cast<int>(ShapeKind::Cylinder));
        m_shape = static_cast<ShapeKind>(shape);

        switch (m_shape) {
            case ShapeKind::Sphere: ImGui::SliderInt("半径(セル)", &m_radiusCells, 0, MAX_SIZE); break;
            case ShapeKind::Box:
                ImGui::SliderInt("x の半幅(セル)", &m_radiusCells, 0, MAX_SIZE);
                ImGui::SliderInt("y の半幅(セル)", &m_halfY, 0, MAX_SIZE);
                ImGui::SliderInt("z の半幅(セル)", &m_halfZ, 0, MAX_SIZE);
                break;
            case ShapeKind::Cylinder:
                ImGui::SliderInt("半径(セル)", &m_radiusCells, 0, MAX_SIZE);
                ImGui::SliderInt("軸の向きの半幅(セル)", &m_halfLength, 0, MAX_SIZE);
                ImGui::RadioButton("軸 x", &m_axis, 0);
                ImGui::SameLine();
                ImGui::RadioButton("軸 y(縦)", &m_axis, 1);
                ImGui::SameLine();
                ImGui::RadioButton("軸 z", &m_axis, 2);
                break;
        }

        m_radiusCells = std::clamp(m_radiusCells, 0, MAX_SIZE);
    }

    void BrushPanel::BuildMaterial() {
        ImGui::SeparatorText("材料(表の全物質から 3 つまで・1 セルあたり。kPa は 1 セル 0.125 m³ の理想気体の分圧)");
        const char* preview = m_preset < m_materials.size() ? m_materials[m_preset].name.data() : "(読み込む)";
        ImGui::SetNextItemWidth(150.0f);
        if (ImGui::BeginCombo("ひな形", preview)) {
            for (size_t i = 0; i < m_materials.size(); ++i) {
                if (ImGui::Selectable(m_materials[i].name.data(), i == m_preset)) {
                    m_preset = i;
                    LoadMaterialRows(m_materials[i], m_rows);
                }
            }

            ImGui::EndCombo();
        }

        ImGui::SetNextItemWidth(150.0f);
        ImGui::InputInt("温度 (K)", &m_temperatureKelvin, 10, 100);
        m_temperatureKelvin = std::clamp(m_temperatureKelvin, 1, MAX_TEMPERATURE_KELVIN);
        BuildMaterialRowsUi(*m_table, m_rows, TemperatureMilliKelvin());
        if (ComposeMaterial(*m_table, m_rows, TemperatureMilliKelvin()).empty())
            ImGui::TextColored({1.0f, 0.4f, 0.4f, 1.0f}, "材料が空(置けない)");
    }

    // --- 人がいない確認(--auto-place)---

    std::vector<sim::Command> BrushPanel::TakeAutoCommands(uint64_t frame, size_t waitingCommands,
                                                           std::span<const uint32_t> surface, uint32_t& sequence) {
        std::vector<sim::Command> commands;
        if (!m_autoRunning)
            return commands;

        RunAutoStrokes(frame, sequence, commands);
        if (frame == AUTO_IGNITE_FRAME)
            commands.push_back(PokeCommand(sequence++, AUTO_CENTER_X, AUTO_CENTER_Y, sim::PROBE_VIEW_Z));

        RunAutoPaint(frame, waitingCommands, sequence, commands);
        if (frame == AUTO_AFTER_POKE_FRAME)
            commands.push_back(PokeCommand(sequence++, 44, 20, sim::PROBE_VIEW_Z));

        RunAutoUndo(frame);
        RunAutoSurface(frame, waitingCommands, surface, sequence, commands);

        return commands;
    }

    void BrushPanel::RunAutoStrokes(uint64_t frame, uint32_t& sequence, std::vector<sim::Command>& commands) {
        for (const AutoStroke& stroke : AUTO_STROKES) {
            if (stroke.frame != frame)
                continue;

            const sim::LabMaterial* material = FindMaterial(stroke.material);
            if (material == nullptr) {
                Log(Channel::Sim, Level::Error, "--auto-place: 材料「{}」が反応表に無い", stroke.material);
                continue;
            }

            BeginStroke();
            m_strokes.back().push_back(sequence);
            commands.push_back(PlaceCommand(sequence++, stroke.shape, material->contents));
            m_autoSent += 1;
            m_autoExpected += stroke.expectApplied ? 1 : 0;
        }
    }

    // ドラッグで塗る(T-0245): パネルの値を決めて、窓の入力と同じ Paint の道で投げる
    void BrushPanel::RunAutoPaint(uint64_t frame, size_t waitingCommands, uint32_t& sequence,
                                  std::vector<sim::Command>& commands) {
        std::vector<render::CellCoordinate> pressed;
        std::vector<render::CellCoordinate> dragged;
        bool released = false;
        if (frame == AUTO_PAINT_BOX_FRAME) {
            const sim::LabMaterial* wood = FindMaterial("wood");
            if (wood == nullptr)
                return;

            LoadMaterialRows(*wood, m_rows);
            m_shape = ShapeKind::Box;
            m_radiusCells = 1;
            m_halfY = 2;
            m_halfZ = 0;
            m_replace = true;
            m_temperatureKelvin = 300;
            pressed = {AutoCell(8, 44)};
            dragged = {AutoCell(12, 44), AutoCell(20, 46)};
        } else if (frame == AUTO_PAINT_RELEASE_FRAME) {
            released = true;
        } else if (frame == AUTO_PAINT_CYLINDER_FRAME) {
            const sim::LabMaterial* charcoal = FindMaterial("charcoal");
            const sim::LabMaterial* mana = FindMaterial("mana_test");
            if (charcoal == nullptr || mana == nullptr)
                return;

            m_rows = {};
            m_rows[0] = {.species = static_cast<int>(charcoal->contents.front().species),
                         .amount = 6.0,
                         .unit = AmountUnit::Gram};
            m_rows[1] = {
                .species = static_cast<int>(mana->contents.front().species), .amount = 0.5, .unit = AmountUnit::Mole};
            m_shape = ShapeKind::Cylinder;
            m_radiusCells = 1;
            m_halfLength = 0;
            m_axis = 2;
            m_replace = false;
            m_temperatureKelvin = 900;
            pressed = {AutoCell(40, 48)};
            dragged = {AutoCell(52, 48)};
            released = true;
        } else {
            return;
        }

        const std::vector<sim::Command> painted = Paint(pressed, dragged, released, waitingCommands, sequence);
        Log(Channel::Sim, Level::Info, "--auto-place: フレーム {} にドラッグで {} 個", frame, painted.size());
        m_autoPaintSteps += 1;
        m_autoPainted += static_cast<uint32_t>(painted.size());
        m_autoExpected += static_cast<uint32_t>(painted.size());
        commands.insert(commands.end(), painted.begin(), painted.end());
    }

    // 元に戻す(T-0278): 投げた置くコマンドが全部届いてから、最後の運びを戻す。2 つ目は 1 つ目の流し直しが戻す前の最後の状態まで
    // 届いてから(どちらも、戻す前の状態にその運びが入っている = 本当に除けたかを比べられる時)
    void BrushPanel::RunAutoUndo(uint64_t frame) {
        if (frame < AUTO_UNDO_FRAME || m_autoUndoRequests >= AUTO_UNDO_COUNT || m_autoUndoFailed ||
            m_autoPaintSteps < AUTO_PAINT_STEPS)
            return;

        const bool allPlaced = m_placedTicks.size() >= m_autoExpected - m_autoUndoneCommands;
        const bool previousSeen = std::ranges::all_of(m_undoChecks,
                                                      [](const UndoCheck& check) { return check.observed; });
        if (!allPlaced || !previousSeen || m_autoUndone != m_autoUndoRequests)
            return;

        m_autoUndoRequests += 1;
        m_undoRequested = true;
        Log(Channel::Sim, Level::Info, "--auto-place: フレーム {} に最後の運びを元に戻す({} 回目)", frame,
            m_autoUndoRequests);
    }

    // 面に沿って塗る(T-0332): 元に戻すが 2 つとも済み、流し直しが届き、物の印が読み戻されてから 1 回
    void BrushPanel::RunAutoSurface(uint64_t frame, size_t waitingCommands, std::span<const uint32_t> surface,
                                    uint32_t& sequence, std::vector<sim::Command>& commands) {
        const bool undone = m_autoUndone == AUTO_UNDO_COUNT && m_undoChecks.size() == AUTO_UNDO_COUNT &&
                            std::ranges::all_of(m_undoChecks, [](const UndoCheck& check) { return check.observed; });
        if (m_autoSurfaceDone || !undone || surface.empty())
            return;

        m_autoSurfaceDone = true;
        const sim::LabMaterial* wood = FindMaterial("wood");
        if (wood == nullptr)
            return;

        LoadMaterialRows(*wood, m_rows);
        m_shape = ShapeKind::Sphere;
        m_radiusCells = 0;
        m_replace = true;
        m_temperatureKelvin = 300;

        // --- 決まった光線で拾う(窓のカーソルと同じ PickSurfaceCell)---
        std::vector<render::CellCoordinate> cells;
        for (const uint32_t y : AUTO_SURFACE_Y) {
            const render::CameraRay ray{.origin = {AUTO_SURFACE_ORIGIN_X, static_cast<float>(y) + 0.5f,
                                                   static_cast<float>(AUTO_SURFACE_Z) + 0.5f},
                                        .direction = {-1.0f, 0.0f, 0.0f}};
            const auto hit = PickSurfaceCell(ray, surface, sim::PROBE_GRID_SIZE);
            if (!hit)
                continue;

            const render::CellCoordinate expected{.x = AUTO_SURFACE_X, .y = y, .z = AUTO_SURFACE_Z};
            m_autoSurfaceMatched += hit->cell == expected && hit->normalAxis == 0 ? 1 : 0;
            cells.push_back(hit->cell);
        }

        if (cells.empty())
            return;

        const std::vector<render::CellCoordinate> pressed = {cells.front()};
        const std::span<const render::CellCoordinate> dragged = std::span(cells).subspan(1);
        const std::vector<sim::Command> painted = Paint(pressed, dragged, true, waitingCommands, sequence);
        Log(Channel::Sim, Level::Info, "--auto-place: フレーム {} に面に沿って {} 個(拾った {} / {})", frame,
            painted.size(), m_autoSurfaceMatched, AUTO_SURFACE_Y.size());
        m_autoSurfacePainted = static_cast<uint32_t>(painted.size());
        m_autoExpected += m_autoSurfacePainted;
        commands.insert(commands.end(), painted.begin(), painted.end());
    }

    bool BrushPanel::AutoPassed() const {
        const bool undone = m_autoUndone == AUTO_UNDO_COUNT && m_autoUndoneCommands == AUTO_UNDONE_COMMANDS &&
                            !m_autoUndoFailed && m_undoChecks.size() == AUTO_UNDO_COUNT &&
                            std::ranges::all_of(m_undoChecks, [](const UndoCheck& check) { return check.changed; });

        const bool surface = m_autoSurfaceMatched == AUTO_SURFACE_Y.size() &&
                             m_autoSurfacePainted == AUTO_SURFACE_PAINTED;

        return m_autoSent == AUTO_STROKES.size() && m_autoPaintSteps == AUTO_PAINT_STEPS &&
               m_autoPainted == AUTO_PAINTED && undone && surface &&
               m_placedTicks.size() == m_autoExpected - m_autoUndoneCommands;
    }

    std::string BrushPanel::AutoSummary() const {
        const auto changed = std::ranges::count_if(m_undoChecks, [](const UndoCheck& check) { return check.changed; });

        return std::format(
            "投げた {} / {}・ドラッグ {} 手順で {} 個(はず {})・元に戻した運び {} で {} 個(はず {} で {})・"
            "戻す前と違う状態になった {} / {}・面に沿って拾った {} / {} で {} 個(はず {})・残って当たった {}(はず {})",
            m_autoSent, AUTO_STROKES.size(), m_autoPaintSteps, m_autoPainted, AUTO_PAINTED, m_autoUndone,
            m_autoUndoneCommands, AUTO_UNDO_COUNT, AUTO_UNDONE_COMMANDS, changed, m_undoChecks.size(),
            m_autoSurfaceMatched, AUTO_SURFACE_Y.size(), m_autoSurfacePainted, AUTO_SURFACE_PAINTED,
            m_placedTicks.size(), m_autoExpected - m_autoUndoneCommands);
    }

}  // namespace bicameral::editor
