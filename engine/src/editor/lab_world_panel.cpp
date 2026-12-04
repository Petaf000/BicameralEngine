// lab_world_panel.cpp — 実験室のパネル(editor/lab_panel.h)の新しい世界の側(--new-world。R-12・T-1532・ADR-0589)。
// 箱は世界と同じ sim::GpuWorld の箱の形(sim::LabWorldSession)。刻むのは待たずに投げ、毎フレーム Poll で読む。
// CPU とはボタン「CPU と比べる」で許容誤差つき(D-709)。表の差し替え(物質の一覧が同じ表)と記録のファイル(BLAB 版 7 =
// GpuWorld のハッシュ + 機械の指紋)と断面(待たずに頼む読み戻し)は T-1533。物質の付け替えは T-1542。計器と比べる画面は
// editor/gauge_world_panel.cpp(T-1543。計器の値は断面と同じ読み戻しから取る)。細かくする・立方体でない箱はまだ(T-1557・T-1558)。
#include <algorithm>
#include <array>
#include <format>
#include <fstream>
#include <iterator>
#include <string_view>

#include <imgui.h>

#include "core/log.h"
#include "editor/lab_panel.h"
#include "frame/replay_machine.h"
#include "save/replay_file.h"
#include "sim/lab_gauge.h"

namespace bicameral::editor {

    namespace {

        constexpr int MAX_KELVIN = static_cast<int>(lab::LAB_MAX_TEMPERATURE_MILLIKELVIN / 1000);
        constexpr float SLICE_CELL_PIXELS = 22.0f;  // 根 1 つの箱の断面の 1 セル(lab_panel.cpp と同じ見た目)
        constexpr float SLICE_MAX_PIXELS = 190.0f;
        constexpr float HOT_KELVIN = 2000.0f;

        // 新しい世界の箱(根を x・y・z に並べる。立方体でなくてよい = T-1558)。細かくできる箱は仮の世界の実験室と同じ枠の数(T-1557)
        constexpr std::array<lab::LabBoxShape, 8> WORLD_BOX_SHAPES = {
            lab::LabBoxShape{.rootsX = 1, .rootsY = 1, .rootsZ = 1},
            lab::LabBoxShape{.rootsX = 2, .rootsY = 2, .rootsZ = 2},
            lab::LabBoxShape{.rootsX = 4, .rootsY = 4, .rootsZ = 4},
            lab::LabBoxShape{.rootsX = 2, .rootsY = 1, .rootsZ = 1},
            lab::LabBoxShape{.rootsX = 4, .rootsY = 1, .rootsZ = 2},
            lab::LabBoxShape{.rootsX = 4, .rootsY = 4, .rootsZ = 1},
            lab::LabBoxShape{.rootsX = 1, .rootsY = 1, .rootsZ = 1, .refineBlocks = sim::LAB_DEFAULT_REFINE_BLOCKS},
            lab::LabBoxShape{.rootsX = 2, .rootsY = 2, .rootsZ = 2, .refineBlocks = sim::LAB_DEFAULT_REFINE_BLOCKS}};
        constexpr std::array<const char*, 8> WORLD_BOX_LABELS = {
            "4 m 角(根 1)",       "8 m 角(根 2×2×2)",    "16 m 角(根 4×4×4)",    "8×4×4 m(根 2×1×1)",
            "16×4×8 m(根 4×1×2)", "16×16×4 m(根 4×4×1)", "4 m 角・細かくできる", "8 m 角・細かくできる"};

        // 箱の軸ごとのセルの数
        std::array<int, 3> BoxEdges(lab::LabBoxShape shape) {
            return {static_cast<int>(sim::LAB_BOX_EDGE * shape.rootsX),
                    static_cast<int>(sim::LAB_BOX_EDGE * shape.rootsY),
                    static_cast<int>(sim::LAB_BOX_EDGE * shape.rootsZ)};
        }

        // --auto-lab(新しい世界): 仮の世界の --auto-lab と同じ実験(表の差し替えは T-1533 なので通さない)
        constexpr size_t AUTO_LARGE_SHAPE = 1;   // WORLD_BOX_SHAPES の 2×2×2
        constexpr size_t AUTO_REFINE_SHAPE = 6;  // WORLD_BOX_SHAPES の根 1・細かくできる(T-1557)
        constexpr uint32_t AUTO_IGNITE_TICK = 3;
        constexpr uint32_t AUTO_TICKS = 60;
        constexpr uint32_t AUTO_LARGE_TICKS = 20;
        constexpr uint32_t AUTO_IGNITE_MILLIKELVIN = 1500000;
        constexpr uint64_t AUTO_OXYGEN_PASCAL = 60000;
        constexpr uint64_t AUTO_NITROGEN_PASCAL = 140000;
        constexpr uint32_t AUTO_ROOM_MILLIKELVIN = 300000;

        ImVec4 SliceColor(int32_t milliKelvin) {
            const float t = std::clamp((static_cast<float>(milliKelvin) / 1000.0f - 300.0f) / (HOT_KELVIN - 300.0f),
                                       0.0f, 1.0f);
            return {0.15f + (0.85f * std::min(1.0f, t * 2.0f)), std::max(0.0f, (t * 2.0f) - 1.0f) * 0.9f, 0.1f, 1.0f};
        }

        // 断面 z の箱のセルの温度(細かくしない箱なので、細かい断面の各セルの左下の 1 つ)
        int32_t SliceTemperature(std::span<const sim::LabSliceCell> slice, lab::LabBoxShape shape, uint32_t x,
                                 uint32_t y) {
            const size_t width = size_t{sim::LAB_BOX_EDGE} * shape.rootsX * sim::LAB_FINE_SLICE_SCALE;
            return slice[(size_t{y} * sim::LAB_FINE_SLICE_SCALE * width) + (size_t{x} * sim::LAB_FINE_SLICE_SCALE)]
                .temperatureMilliKelvin;
        }

        sim::LabCellPosition PositionOf(const std::array<int, 3>& cell) {
            return {.x = static_cast<uint32_t>(cell[0]),
                    .y = static_cast<uint32_t>(cell[1]),
                    .z = static_cast<uint32_t>(cell[2])};
        }

        [[nodiscard]] uint64_t AmountOf(const reaction::RxCell& cell, uint32_t species) {
            for (uint32_t i = 0; i < cell.speciesCount; ++i) {
                if (cell.species[i] == species)
                    return cell.amounts[i];
            }

            return 0;
        }

        std::string DescribeComparison(const sim::LabWorldComparison& comparison) {
            return std::format(
                "S({}) のセル {} 個: 許容の外 {} 個(エネルギーの差の最大 {} mJ・量の差の最大 {} µmol){}{}",
                comparison.tick, comparison.cells, comparison.outside, comparison.maxEnergyDifference,
                comparison.maxAmountDifference, comparison.first.empty() ? "" : "。最初 ", comparison.first);
        }

    }  // namespace

    // --- 箱を作る ---

    bool LabPanel::CreateWorldSession() {
        if (m_table == nullptr || !m_device) {
            m_error = "反応表か ID3D12Device5 がまだ無い";
            return false;
        }

        m_worldSession.reset();  // 前の箱の GPU を待ってから捨てる(新しい箱の VRAM と重ねない)
        auto session = sim::LabWorldSession::Create(m_device.Get(), *m_table, m_tableVersion,
                                                    WORLD_BOX_SHAPES.at(m_worldShapeChoice));
        if (!session) {
            m_error = session.error();
            return false;
        }

        m_worldSession.emplace(std::move(*session));
        m_worldSession->AddTable(*m_table, m_tableVersion, m_loaded->tableBytes);  // 記録に残す中身
        m_comparison.reset();
        m_error.clear();
        m_materials = sim::MakeLabMaterials(m_worldSession->Table());
        LoadPreset(m_preset);
        Log(Channel::Sim, Level::Info, "実験室の箱を新しい世界(GpuWorld)で作った({})",
            WORLD_BOX_LABELS.at(m_worldShapeChoice));

        return true;
    }

    // --- 窓 ---

    void LabPanel::BuildWorld() {
        if (m_autoPending) {
            m_autoPending = false;
            RunAutoWorld();
        }

        ImGui::SetNextWindowPos({12.0f, 420.0f}, ImGuiCond_FirstUseEver);
        ImGui::Begin("実験室", nullptr, ImGuiWindowFlags_AlwaysAutoResize);
        ImGui::SetNextItemWidth(180.0f);
        int shape = static_cast<int>(m_worldShapeChoice);
        ImGui::Combo("箱の大きさ", &shape, WORLD_BOX_LABELS.data(), static_cast<int>(WORLD_BOX_LABELS.size()));
        m_worldShapeChoice = static_cast<size_t>(shape);
        ImGui::SameLine();
        if (ImGui::Button(m_worldSession ? "この大きさで作り直す" : "箱を作る")) {
            m_running = false;
            static_cast<void>(CreateWorldSession());
        }

        if (!m_worldSession) {
            ImGui::TextUnformatted(
                "新しい世界と同じ箱(GpuWorld)に物を置いて反応を試す。CPU とはボタンで許容誤差つきで比べる");
            if (!m_error.empty())
                ImGui::TextColored({1.0f, 0.4f, 0.4f, 1.0f}, "%s", m_error.c_str());

            ImGui::End();
            return;
        }

        // --- 待たずに進める: 終えた枠を読み、流し続けるなら 1 ティック足す。断面の状態が古ければ読み戻しを頼む ---
        Report(m_worldSession->Poll());
        if (m_running && !m_worldSession->Busy())
            Report(m_worldSession->Step(1));

        if (!m_worldSession->HasState() || m_worldSession->StateTick() < m_worldSession->CompletedTicks())
            m_worldSession->RequestState();

        ImGui::Text("次のティック %llu ・ GPU が終えたティック %llu ・ 置いて待っているコマンド %zu",
                    static_cast<unsigned long long>(m_worldSession->NextTick()),
                    static_cast<unsigned long long>(m_worldSession->CompletedTicks()),
                    m_worldSession->PendingCommands());
        if (const auto divergence = m_worldSession->ReplayDivergence(); divergence)
            ImGui::TextColored({1.0f, 0.6f, 0.2f, 1.0f}, "再生が記録とティック %llu で違う",
                               static_cast<unsigned long long>(*divergence));

        if (!m_message.empty())
            ImGui::TextWrapped("%s", m_message.c_str());

        if (!m_error.empty())
            ImGui::TextColored({1.0f, 0.4f, 0.4f, 1.0f}, "%s", m_error.c_str());

        BuildWorldControls();
        BuildWorldStepControls();
        BuildWorldSlice();
        BuildWorldCell();
        BuildWorldRecording();
        ImGui::End();
    }

    // --- 記録のファイル(BLAB 版 7。T-1533)---

    std::expected<void, std::string> LabPanel::AddWorldRecordedTables(sim::LabWorldSession& session,
                                                                      const sim::LabRecording& recording) const {
        for (const sim::LabTableContent& content : recording.tables) {
            if (session.HasTable(content.version))
                continue;

            const auto rebuilt = script::RebuildReactionTable(content.bytes, content.version);
            if (!rebuilt)
                return std::unexpected(
                    std::format("記録の表(版 {:016x})を作り直せない: {}", content.version, rebuilt.error()));

            session.AddTable(rebuilt->table, content.version, content.bytes);
        }

        return {};
    }

    std::string LabPanel::DescribeRecordedMachine(const sim::LabRecording& recording) const {
        if (recording.machine.empty())
            return "記録に機械の指紋が無い";

        const auto recorded = save::ParseReplayMachine(recording.machine);
        if (!recorded)
            return std::format("記録の機械の指紋が読めない({})", recorded.error());

        const save::ReplayMachine current = frame::MeasureReplayMachine(m_device.Get());
        if (*recorded == current)
            return "記録と同じ機械(ハッシュのずれは不具合)";

        return std::format("記録した機械と指紋が違う(ハッシュのずれは不具合とは限らない。D-709)。記録: {}",
                           save::DescribeMachine(*recorded));
    }

    void LabPanel::BuildWorldRecording() {
        ImGui::SeparatorText("記録(コマンドの列 + GpuWorld のハッシュの列 + 機械の指紋)");
        std::array<char, 260> path{};
        std::copy_n(m_recordingPath.begin(), std::min(m_recordingPath.size(), path.size() - 1), path.begin());
        if (ImGui::InputText("ファイル", path.data(), path.size()))
            m_recordingPath = path.data();

        if (ImGui::Button("記録を保存")) {
            sim::LabRecording recording = m_worldSession->Recording();
            recording.machine = save::SerializeReplayMachine(frame::MeasureReplayMachine(m_device.Get()));
            const std::vector<std::byte> bytes = sim::SerializeLabRecording(recording);
            std::ofstream file(m_recordingPath, std::ios::binary);
            file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            m_message = file ? std::format("{} ティック・コマンド {} 個を保存した", recording.tickCount,
                                           recording.commands.size())
                             : "保存できない";
        }

        ImGui::SameLine();
        if (ImGui::Button("読んで再生")) {
            m_running = false;
            std::ifstream file(m_recordingPath, std::ios::binary);
            const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
            const auto recording = sim::ParseLabRecording(std::as_bytes(std::span(chars)));
            std::expected<void, std::string> result;
            if (!recording)
                result = std::unexpected(recording.error());
            else if (recording->hashKind != sim::LabHashKind::GpuWorldSummary)
                result = std::unexpected("仮の世界の実験室の記録(CPU のハッシュ)は --new-world なしの実験室で開く");
            else if (!sim::SameLabShape(recording->shape, m_worldSession->Shape()))
                result = std::unexpected("記録の箱の形が今の箱と違う(その大きさで箱を作り直してから読む)");
            else
                result = AddWorldRecordedTables(*m_worldSession, *recording);

            if (result)
                result = m_worldSession->Replay(*recording);

            m_comparison.reset();
            m_message = result ? std::format("{} ティックを再生する。{}", recording->tickCount,
                                             DescribeRecordedMachine(*recording))
                               : result.error();
        }
    }

    sim::LabCellRange LabPanel::WorldPlaceRange() const {
        switch (m_rangeKind) {
            case RangeKind::Cell: return {.low = PositionOf(m_cell), .high = PositionOf(m_cell)};
            case RangeKind::Box: return {.low = PositionOf(m_rangeLow), .high = PositionOf(m_rangeHigh)};
            case RangeKind::Whole: return sim::LabWholeBox(m_worldSession->Shape());
        }

        return sim::LabWholeBox(m_worldSession->Shape());
    }

    // 計器と比べる画面の B に足す条件(新しい世界の箱は細かくしないので範囲のコマンドだけ。T-1543)
    std::optional<sim::Command> LabPanel::ComposedWorldCommand(bool temperatureOnly) const {
        if (!m_worldSession)
            return std::nullopt;

        const auto milliKelvin = static_cast<uint32_t>(m_temperatureKelvin) * 1000u;
        if (temperatureOnly)
            return sim::MakeLabTemperatureRegionCommand(0, 0, WorldPlaceRange(), milliKelvin);

        const std::vector<sim::SpeciesAmount> contents = ComposeMaterial(m_worldSession->Table(), m_rows, milliKelvin);
        if (contents.empty())
            return std::nullopt;

        return sim::MakeLabFillRegionCommand(0, 0, WorldPlaceRange(), contents, milliKelvin);
    }

    void LabPanel::BuildWorldControls() {
        ImGui::SeparatorText("材料(表の全物質から 3 つまで。kPa は 1 セル 0.125 m³ の理想気体の分圧)");
        const char* preview = m_preset < m_materials.size() ? m_materials[m_preset].name.data() : "(読み込む)";
        ImGui::SetNextItemWidth(150.0f);
        if (ImGui::BeginCombo("ひな形", preview)) {
            for (size_t i = 0; i < m_materials.size(); ++i) {
                if (ImGui::Selectable(m_materials[i].name.data(), i == m_preset)) {
                    m_preset = i;
                    LoadPreset(i);
                }
            }

            ImGui::EndCombo();
        }

        ImGui::SetNextItemWidth(150.0f);
        ImGui::InputInt("温度 (K)", &m_temperatureKelvin, 10, 100);
        m_temperatureKelvin = std::clamp(m_temperatureKelvin, 1, MAX_KELVIN);
        const auto milliKelvin = static_cast<uint32_t>(m_temperatureKelvin) * 1000u;
        BuildMaterialRowsUi(m_worldSession->Table(), m_rows, milliKelvin);

        // --- 置く範囲(スライダーの上限はいちばん長い辺・軸ごとに箱の中へ収める)---
        ImGui::SeparatorText("置く(次のティックのコマンド)");
        int rangeKind = static_cast<int>(m_rangeKind);
        ImGui::RadioButton("1 セル", &rangeKind, static_cast<int>(RangeKind::Cell));
        ImGui::SameLine();
        ImGui::RadioButton("直方体", &rangeKind, static_cast<int>(RangeKind::Box));
        ImGui::SameLine();
        ImGui::RadioButton("箱全体", &rangeKind, static_cast<int>(RangeKind::Whole));
        m_rangeKind = static_cast<RangeKind>(rangeKind);

        const std::array<int, 3> edges = BoxEdges(m_worldSession->Shape());
        const int maxCell = std::ranges::max(edges) - 1;
        ImGui::SliderInt3("セル (x, y, z)", m_cell.data(), 0, maxCell);
        if (m_rangeKind == RangeKind::Box) {
            ImGui::SliderInt3("小さい角", m_rangeLow.data(), 0, maxCell);
            ImGui::SliderInt3("大きい角", m_rangeHigh.data(), 0, maxCell);
        }

        for (std::array<int, 3>* cell : {&m_cell, &m_rangeLow, &m_rangeHigh}) {
            for (size_t axis = 0; axis < edges.size(); ++axis)
                cell->at(axis) = std::clamp(cell->at(axis), 0, edges.at(axis) - 1);
        }

        // 細かいセル(細かくできる箱だけ。仮の世界の実験室と同じ選び方。T-1557)
        const bool refinable = m_worldSession->Shape().refineBlocks != 0;
        if (refinable)
            BuildFineCellControls();

        m_fineLevel = refinable ? std::clamp(m_fineLevel, 0, static_cast<int>(lab::LAB_MAX_REFINE_LEVELS)) : 0;
        for (int& offset : m_fineCell)
            offset = std::clamp(offset, 0, (1 << m_fineLevel) - 1);

        const bool fineCell = m_rangeKind == RangeKind::Cell && m_fineLevel > 0;
        const std::vector<sim::SpeciesAmount> contents = ComposeMaterial(m_worldSession->Table(), m_rows, milliKelvin);
        ImGui::BeginDisabled(contents.empty() || m_worldSession->Replaying());
        if (ImGui::Button("置く")) {
            if (fineCell)
                static_cast<void>(m_worldSession->Place(SelectedPosition(), contents, milliKelvin));
            else
                static_cast<void>(m_worldSession->PlaceRegion(WorldPlaceRange(), contents, milliKelvin));
        }

        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(m_worldSession->Replaying());
        if (ImGui::Button("温度だけ")) {
            if (fineCell)
                static_cast<void>(m_worldSession->SetTemperature(SelectedPosition(), milliKelvin));
            else
                static_cast<void>(m_worldSession->SetTemperatureRegion(WorldPlaceRange(), milliKelvin));
        }

        ImGui::EndDisabled();
        BuildWorldRefineControls();
    }

    // 範囲を細かくする(T-1557。細かくできる箱だけ)。細かくしたブロックの数は最後に読み戻した状態から
    void LabPanel::BuildWorldRefineControls() {
        const lab::LabBoxShape shape = m_worldSession->Shape();
        ImGui::BeginDisabled(shape.refineBlocks == 0 || m_worldSession->Replaying());
        for (uint32_t levels = 1; levels <= lab::LAB_MAX_REFINE_LEVELS; ++levels) {
            ImGui::SameLine();
            if (ImGui::Button(std::format("{} 段細かく", levels).c_str()))
                static_cast<void>(m_worldSession->Refine(WorldPlaceRange(), levels));
        }

        ImGui::EndDisabled();
        if (shape.refineBlocks != 0 && m_worldSession->HasState()) {
            ImGui::TextDisabled("細かくしたブロック %u / 枠 %u(S(%llu))",
                                sim::LabRefinedBlockCount(m_worldSession->State()), shape.refineBlocks,
                                static_cast<unsigned long long>(m_worldSession->StateTick()));
        }
    }

    void LabPanel::BuildWorldStepControls() {
        ImGui::SeparatorText("進める(待たない)");
        for (const uint32_t ticks : {1u, 10u, 60u}) {
            if (ImGui::Button(std::format("{} ティック", ticks).c_str()))
                Report(m_worldSession->Step(ticks));

            ImGui::SameLine();
        }

        ImGui::Checkbox("流し続ける", &m_running);
        ImGui::SameLine();
        if (ImGui::Button("最初に戻す")) {
            m_running = false;
            m_comparison.reset();
            Report(m_worldSession->Reset());
        }

        // --- CPU と比べる(D-709: 許容誤差つき。今のティックまで GPU を待ってから)---
        if (ImGui::Button("CPU と比べる")) {
            m_running = false;
            auto comparison = m_worldSession->CompareWithCpu();
            if (comparison)
                m_comparison = *comparison;
            else
                Report(std::unexpected(comparison.error()));
        }

        ImGui::SameLine();
        if (ImGui::Button("記録から別の箱で流し直す")) {
            m_running = false;
            const auto replayed = ReplayWorldInNewSession(m_worldSession->Recording());
            m_message = replayed ? "記録から別の箱で流し直して、ティックごとのハッシュが同じ" : replayed.error();
        }

        if (m_comparison) {
            const ImVec4 color = m_comparison->Inside() ? ImVec4{0.4f, 1.0f, 0.4f, 1.0f}
                                                        : ImVec4{1.0f, 0.4f, 0.4f, 1.0f};
            ImGui::TextColored(color, "%s", DescribeComparison(*m_comparison).c_str());
        }
    }

    // 断面 z の温度(最後に読み戻した GPU の状態。押すとセルを選ぶ)
    void LabPanel::BuildWorldSlice() {
        if (!m_worldSession->HasState())
            return;

        const lab::LabBoxShape shape = m_worldSession->Shape();
        ImGui::SeparatorText(
            std::format("断面 z = {}(色 = GPU の温度・S({}))", m_cell[2], m_worldSession->StateTick()).c_str());

        // 細かくできる箱は箱のセルの中の z も選ぶ(細かくした所は断面の葉。各セルの色は細かい断面の左下の葉。T-1557)
        constexpr int SCALE = static_cast<int>(sim::LAB_FINE_SLICE_SCALE);
        if (shape.refineBlocks != 0) {
            ImGui::SetNextItemWidth(150.0f);
            ImGui::SliderInt("細かい断面(箱のセルの中の z)", &m_fineZ, 0, SCALE - 1);
        }

        m_fineZ = shape.refineBlocks != 0 ? std::clamp(m_fineZ, 0, SCALE - 1) : 0;
        const std::vector<sim::LabSliceCell> slice = sim::LabFineSlice(m_worldSession->State(), m_worldSession->Table(),
                                                                       shape, static_cast<uint32_t>(m_cell[2]),
                                                                       static_cast<uint32_t>(m_fineZ));
        const std::array<int, 3> edges = BoxEdges(shape);
        const float pixels = std::max(
            6.0f, std::min(SLICE_CELL_PIXELS, SLICE_MAX_PIXELS / static_cast<float>(std::max(edges[0], edges[1]))));
        for (int y = edges[1] - 1; y >= 0; --y) {
            for (int x = 0; x < edges[0]; ++x) {
                const int32_t milliKelvin = SliceTemperature(slice, shape, static_cast<uint32_t>(x),
                                                             static_cast<uint32_t>(y));
                const std::string id = std::format("##world{}_{}", x, y);
                if (ImGui::ColorButton(id.c_str(), SliceColor(milliKelvin), ImGuiColorEditFlags_NoTooltip,
                                       {pixels, pixels})) {
                    m_cell[0] = x;
                    m_cell[1] = y;
                }

                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("(%d, %d, %d)  %.1f K", x, y, m_cell[2],
                                      static_cast<double>(milliKelvin) / 1000.0);

                const bool rootEdge = (x + 1) % static_cast<int>(sim::LAB_BOX_EDGE) == 0;
                if (x + 1 < edges[0])
                    ImGui::SameLine(0.0f, rootEdge ? 6.0f : 2.0f);
            }
        }
    }

    // 選んだセルの中身(最後に読み戻した GPU の状態)
    void LabPanel::BuildWorldCell() const {
        if (!m_worldSession->HasState())
            return;

        // 選んだセルを含む葉(細かくした所はその葉。T-1557。細かさを上げずに細かく分かれたセルを選ぶと葉が無い)
        const sim::LabCellPosition selected = SelectedPosition();
        const auto leaf = sim::LabLeafAt(m_worldSession->State(), selected);
        if (!leaf) {
            ImGui::SeparatorText(
                std::format("セル ({}, {}, {}) レベル {}", selected.x, selected.y, selected.z, selected.level).c_str());
            ImGui::TextDisabled("細かく分かれている(細かさを上げて選ぶ)");
            return;
        }

        const reaction::RxCell& cell = leaf->cell;
        const sim::BakedReactionTable& table = m_worldSession->Table();
        ImGui::SeparatorText(std::format("セル ({}, {}, {}) レベル {} の S({})", leaf->position.x, leaf->position.y,
                                         leaf->position.z, leaf->position.level, m_worldSession->StateTick())
                                 .c_str());
        ImGui::Text("エネルギー %lld mJ", static_cast<long long>(cell.energy));
        for (uint32_t i = 0; i < cell.speciesCount; ++i) {
            const uint32_t species = cell.species[i];
            const std::string_view name = species < table.speciesNames.size() ? table.speciesNames[species] : "?";
            ImGui::Text("  %.*s %llu µmol", static_cast<int>(name.size()), name.data(),
                        static_cast<unsigned long long>(cell.amounts[i]));
        }
    }

    // --- 人がいない確認(--auto-lab --new-world)---

    std::expected<void, std::string> LabPanel::ReplayWorldInNewSession(const sim::LabRecording& recorded) {
        auto session = sim::LabWorldSession::Create(m_device.Get(), *m_table, m_tableVersion, recorded.shape);
        if (!session)
            return std::unexpected(session.error());

        auto replayed = AddWorldRecordedTables(*session, recorded);
        if (replayed)
            replayed = session->Replay(recorded);

        if (replayed)
            replayed = session->Finish();

        if (!replayed)
            return replayed;

        if (const auto divergence = session->ReplayDivergence(); divergence)
            return std::unexpected(std::format("記録から別の箱で流し直すとティック {} で違う", *divergence));

        if (session->CompletedTicks() != recorded.tickCount)
            return std::unexpected(
                std::format("流し直したティック {}(記録 {})", session->CompletedTicks(), recorded.tickCount));

        return {};
    }

    // 空気 200 kPa の箱に木を 8 セル・火を付けて流し、CPU と許容の内・隅の窒素がそのまま・記録から別の箱で同じハッシュの列
    std::expected<void, std::string> LabPanel::RunAutoWorldBox(size_t shapeIndex,
                                                               std::span<const sim::SpeciesAmount> wood) {
        m_worldShapeChoice = shapeIndex;
        if (!CreateWorldSession())
            return std::unexpected(m_error);

        sim::LabWorldSession& session = *m_worldSession;
        const sim::BakedReactionTable& table = session.Table();
        const uint32_t center = sim::LAB_BOX_EDGE * session.Shape().rootsX / 2;
        const uint32_t ticks = shapeIndex == 0 ? AUTO_TICKS : AUTO_LARGE_TICKS;
        const uint64_t nitrogen = sim::LabGasMicromoles(AUTO_NITROGEN_PASCAL, AUTO_ROOM_MILLIKELVIN);
        const std::array<sim::SpeciesAmount, 2> atmosphere = {
            sim::SpeciesAmount{.species = table.SpeciesId("oxygen"),
                               .amount = sim::LabGasMicromoles(AUTO_OXYGEN_PASCAL, AUTO_ROOM_MILLIKELVIN)},
            sim::SpeciesAmount{.species = table.SpeciesId("nitrogen"), .amount = nitrogen}};
        static_cast<void>(session.PlaceRegion(sim::LabWholeBox(session.Shape()), atmosphere, AUTO_ROOM_MILLIKELVIN));
        for (uint32_t i = 0; i < 8; ++i) {
            static_cast<void>(session.Place(
                {.x = center - 1 + (i & 1u), .y = center - 1 + ((i >> 1) & 1u), .z = center - 1 + (i >> 2)}, wood,
                AUTO_ROOM_MILLIKELVIN));
        }

        auto result = session.Step(AUTO_IGNITE_TICK);
        static_cast<void>(
            session.SetTemperature({.x = center - 1, .y = center - 1, .z = center - 1}, AUTO_IGNITE_MILLIKELVIN));

        // --- 細かくできる箱は火を付けたティックに木の周りを細かくする(細かくしてから火のコマンドが葉に当たる。T-1557)---
        if (result && session.Shape().refineBlocks != 0) {
            const sim::LabCellRange around = {.low = {.x = center - 2, .y = center - 2, .z = center - 2},
                                              .high = {.x = center + 1, .y = center + 1, .z = center + 1}};
            if (!session.Refine(around, lab::LAB_MAX_REFINE_LEVELS))
                return std::unexpected("細かくする印を置けない");
        }

        // --- 根 1 の箱は火を付けたティックに表も替える(物質の一覧が同じ・木が速く燃える本物の表。T-1533)---
        if (result && shapeIndex == 0) {
            const auto swapped = MakeLabAutoSwappedTable(*m_loaded);
            if (!swapped)
                return std::unexpected(std::format("途中で替える表を作れない({})", swapped.error()));

            result = session.ChangeTable(swapped->table, swapped->tableVersion, swapped->tableBytes);
        }

        if (result)
            result = session.Step(ticks - AUTO_IGNITE_TICK);

        if (!result)
            return result;

        const auto comparison = session.CompareWithCpu();
        if (!comparison)
            return std::unexpected(comparison.error());

        Log(Channel::Sim, Level::Info, "--auto-lab(新しい世界・{}): CPU と比べた: {}", WORLD_BOX_LABELS.at(shapeIndex),
            DescribeComparison(*comparison));
        if (!comparison->Inside())
            return std::unexpected("CPU の参照と許容の外");

        if (session.AssertCount() != 0)
            return std::unexpected(std::format("シェーダーの assert が {} 件", session.AssertCount()));

        if (session.Shape().refineBlocks != 0 && sim::LabRefinedBlockCount(session.State()) == 0)
            return std::unexpected("細かくできる箱に細かくしたブロックが無い");

        // --- 箱の隅(燃えない窒素)は範囲で置いた量のまま(読み戻した GPU の箱)。細かくできる箱は八分の一ごとに細かくなり隅も
        // 細かくなりうるので、隅を含む葉(細かいセルの量の数は同じ濃度なら同じ。T-1557)---
        const uint32_t finest = session.Shape().refineBlocks != 0 ? lab::LAB_MAX_REFINE_LEVELS : 0;
        const auto cornerLeaf = sim::LabLeafAt(session.State(), {.level = finest});
        const reaction::RxCell corner = cornerLeaf ? cornerLeaf->cell : reaction::RxCell{};
        if (AmountOf(corner, atmosphere[1].species) != nitrogen) {
            return std::unexpected(
                std::format("箱全体に置いた窒素が隅のセルに無い(隅 {} µmol・置いた {} µmol・エネルギー {} mJ)",
                            AmountOf(corner, atmosphere[1].species), nitrogen, corner.energy));
        }

        // --- 待たずに頼む読み戻し(断面): 1 ティック進めて頼み、終えると今のティックの状態。火を付けたセルは隅より熱い ---
        if (auto stepped = session.Step(1); !stepped)
            return stepped;

        session.RequestState();
        if (auto finished = session.Finish(); !finished)
            return finished;

        if (!session.HasState() || session.StateTick() != session.CompletedTicks())
            return std::unexpected(std::format("断面の読み戻しが今のティックでない(S({})・終えたティック {})",
                                               session.StateTick(), session.CompletedTicks()));

        const std::vector<sim::LabSliceCell> slice = sim::LabFineSlice(session.State(), table, session.Shape(),
                                                                       center - 1, 0);
        const int32_t hot = SliceTemperature(slice, session.Shape(), center - 1, center - 1);
        const int32_t cold = SliceTemperature(slice, session.Shape(), 0, 0);
        if (hot <= cold)
            return std::unexpected(std::format("断面で火を付けたセル {} mK が隅 {} mK より熱くない", hot, cold));

        // --- 記録をファイルの形(BLAB 版 7)にして読み直し、別の箱で流し直す ---
        sim::LabRecording recording = session.Recording();
        recording.machine = save::SerializeReplayMachine(frame::MeasureReplayMachine(m_device.Get()));
        const auto parsed = sim::ParseLabRecording(sim::SerializeLabRecording(recording));
        if (!parsed || parsed->hashKind != sim::LabHashKind::GpuWorldSummary || parsed->machine != recording.machine ||
            parsed->hashes != recording.hashes)
            return std::unexpected("記録をファイルの形にして読み直すと違う");

        const size_t marks = static_cast<size_t>(std::ranges::count_if(
            parsed->commands, [](const sim::Command& c) { return sim::LabTableVersionOf(c).has_value(); }));
        if (shapeIndex == 0 && (marks != 1 || parsed->tables.size() != 2))
            return std::unexpected(
                std::format("表を替えた印 {} 個・表の中身 {} 個(期待 1・2)", marks, parsed->tables.size()));

        Log(Channel::Sim, Level::Info, "--auto-lab(新しい世界・{}): 記録の機械: {}", WORLD_BOX_LABELS.at(shapeIndex),
            DescribeRecordedMachine(*parsed));

        return ReplayWorldInNewSession(*parsed);
    }

    void LabPanel::RunAutoWorld() {
        m_autoFailed = true;
        if (m_table == nullptr) {
            Log(Channel::Sim, Level::Error, "--auto-lab(新しい世界): 反応表がまだ無い");
            return;
        }

        const std::vector<sim::LabMaterial> materials = sim::MakeLabMaterials(*m_table);
        const sim::LabMaterial* material = sim::FindLabMaterial(materials, "wood");

        // --- 材料の無い表(ブランクの世界): 空の箱を流して CPU と許容の内・記録から別の箱で同じ ---
        if (material == nullptr) {
            std::expected<void, std::string> result;
            if (!CreateWorldSession())
                result = std::unexpected(m_error);

            if (result)
                result = m_worldSession->Step(AUTO_TICKS);

            std::expected<sim::LabWorldComparison, std::string> comparison = std::unexpected(
                std::string("流していない"));
            if (result)
                comparison = m_worldSession->CompareWithCpu();

            if (result && (!comparison || !comparison->Inside()))
                result = std::unexpected(comparison ? DescribeComparison(*comparison) : comparison.error());

            if (result)
                result = ReplayWorldInNewSession(m_worldSession->Recording());

            if (!result) {
                Log(Channel::Sim, Level::Error, "--auto-lab(新しい世界): 空の箱で失敗({})", result.error());
                return;
            }

            Log(Channel::Sim, Level::Info,
                "--auto-lab(新しい世界): 材料の無い表で空の箱を {} ティック流して CPU と許容の内・記録から別の箱で同じ",
                AUTO_TICKS);
            m_autoFailed = false;
            return;
        }

        const std::vector<sim::SpeciesAmount> wood = material->contents;
        for (const size_t shape : {size_t{0}, AUTO_LARGE_SHAPE, AUTO_REFINE_SHAPE}) {
            if (auto box = RunAutoWorldBox(shape, wood); !box) {
                Log(Channel::Sim, Level::Error, "--auto-lab(新しい世界・{}): 失敗({})", WORLD_BOX_LABELS.at(shape),
                    box.error());
                return;
            }
        }

        Log(Channel::Sim, Level::Info,
            "--auto-lab(新しい世界): 木に火を付けた箱(根 1・根 2×2×2・根 1 を細かくした)が CPU "
            "と許容の内・隅の窒素はそのまま・"
            "記録から別の箱で流し直して同じハッシュの列");
        m_worldShapeChoice = 0;
        m_autoFailed = false;
    }

}  // namespace bicameral::editor
