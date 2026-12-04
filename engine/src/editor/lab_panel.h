// lab_panel.h — エディタの「実験室」のパネル(14 §2・T-0142・ADR-0037)。小さな箱(sim/lab_box。8³ セル・4 m 角・300 K の空気)に
// 物質と温度を置いて反応を試し、GPU と CPU リファレンスを刻みごとに並べて比べる。食い違ったら最初の刻みとセルを出す。
// 材料は表の全物質から 3 つまで組み、量は mol・g・kPa(1 セルの理想気体の分圧)で、置く範囲は 1 セル・直方体・箱全体(T-0220・D-449)。
//
// データの流れ:
//   パネルの操作(置く・温度・刻む・戻す)→ sim::LabSession(置く操作はコマンド。箱のセルを CPU から書かない。D-107)
//   → 読み戻した GPU の箱と CPU リファレンスの箱 → パネルに断面の温度・選んだセルの成分を並べて出す。
//   記録の保存・読み込み(コマンドの列 + ハッシュの列 + 使った表の中身。sim::SerializeLabRecording)→ 再生で同じ実験を流し直す。
//   記録の表をこの箱が持っていなければ、中身から作り直して(script::RebuildReactionTable)足す(別の起動の記録。T-0217)。
// 箱は仮の世界(ProbeSim)とは別の世界で、自分の compute キューで 1 刻みずつ待って進める(エディタの道具。ADR-0001)。
// GPU の箱は「箱を作る」を押した時に作る(debug では多重解像度のパイプラインの作成に時間がかかるので、使わない時は作らない)。
// 反応表は世界と同じ表(フレームのループが毎フレーム UseTable で渡す。T-0172・T-0194)。ホットリロードで世界の表が替わったら、
// 次の刻みから箱も新しい表で続ける(sim::LabSession::ChangeTable。T-0218・ADR-0055)。「最新の表で初めから」は今までの操作を
// 初めの箱から新しい表で同じ刻みまで流し直す(RerunWithLatestTable。T-0194 の案 A)。
// 新しい世界(--new-world)では、箱は世界と同じ sim::GpuWorld の箱の形(sim::LabWorldSession。R-12・T-1532)で、待たずに進め、
// CPU とはボタン「CPU と比べる」で許容誤差つきで比べる(editor/lab_world_panel.cpp)。計器と比べる画面は editor/gauge_world_panel.cpp(T-1543)。
// 細かくする・根が立方体に並ばない箱はまだ(T-1557・T-1558)。
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "editor/material_rows.h"
#include "gpu/com_ptr.h"
#include "script/reaction_table_loader.h"
#include "sim/lab_session.h"
#include "sim/lab_world_session.h"

namespace bicameral::editor {

    // --auto-lab で途中に替える表(世界の表の木の燃焼の活性化エネルギーを下げた本物の表。物質の一覧は同じ)。新しい世界の側も使う
    [[nodiscard]] std::expected<script::LoadedReactionTable, std::string> MakeLabAutoSwappedTable(
        const script::LoadedReactionTable& world);

    enum class RangeKind : uint8_t {
        Cell,
        Box,
        Whole,
    };

    class LabPanel {
    public:
        explicit LabPanel(ID3D12Device* device);

        // 世界が今使っている反応表(版が変わった時だけ箱の表を替える。中身〔tableBytes〕は記録に残す)。Build の前に呼ぶ
        void UseTable(std::shared_ptr<const script::LoadedReactionTable> loaded);

        // ImGui のフレームの中で呼ぶ
        void Build();

        // 新しい世界の実験室にする(--new-world。R-12・T-1532)。箱を作る前に呼ぶ
        void UseNewWorld(bool newWorld) { m_newWorld = newWorld; }

        // --- 人がいない確認(--auto-lab): 最初の Build で、木を置いて火を付ける実験 → 記録 → 再生を流して確かめる ---
        void StartAuto() { m_autoPending = true; }
        [[nodiscard]] bool AutoFailed() const { return m_autoFailed; }

        // --- 計器と比べる画面(editor/gauge_panel。T-0221)から使う ---
        [[nodiscard]] sim::LabSession* Session() { return m_session ? &*m_session : nullptr; }
        [[nodiscard]] bool EnsureSession() { return m_session.has_value() || CreateSession(); }
        [[nodiscard]] const std::vector<sim::LabMaterial>& Materials() const { return m_materials; }
        // 新しい世界の側(--new-world。T-1543): 計器と比べる画面はこちらの箱を見る
        [[nodiscard]] bool UsesNewWorld() const { return m_newWorld; }
        [[nodiscard]] sim::LabWorldSession* WorldSession() { return m_worldSession ? &*m_worldSession : nullptr; }
        [[nodiscard]] bool EnsureWorldSession() { return m_worldSession.has_value() || CreateWorldSession(); }
        // 比べる画面が箱を流し直した(CPU と比べた結果は古い)
        void ForgetWorldComparison() { m_comparison.reset(); }

        // 今このパネルで組んだ「置く」(temperatureOnly なら「温度だけ」)を 1 つのコマンドに(刻みと番号は使う側が決める)。
        // 材料が空の「置く」は無し
        [[nodiscard]] std::optional<sim::Command> ComposedCommand(bool temperatureOnly) const;

    private:
        bool CreateSession();
        void RunAuto();
        [[nodiscard]] std::expected<void, std::string> RunAutoEmptyBox();
        [[nodiscard]] std::expected<void, std::string> RunAutoLargeBox(std::span<const sim::SpeciesAmount> wood);
        [[nodiscard]] std::expected<void, std::string> RunAutoRefinedBox(std::span<const sim::SpeciesAmount> wood);
        [[nodiscard]] std::expected<void, std::string> ReplayInNewSession(const sim::LabRecording& recorded,
                                                                          bool expectMissingTables);

        void BuildControls();
        void BuildMaterialRows(uint32_t milliKelvin);
        void BuildStepControls();
        void UseDefaults(const sim::MaterialTemplates& templates);
        void LoadPreset(size_t index);
        [[nodiscard]] std::vector<sim::SpeciesAmount> ComposedContents(uint32_t temperatureMilliKelvin) const;
        [[nodiscard]] sim::LabCellRange PlaceRange() const;
        void BuildStatus();
        void BuildShapeChoice();
        void ClampCells();
        void BuildSlice();
        void BuildSliceCell(std::span<const sim::LabSliceCell> slice, int x, int y, float pixels);
        void BuildFineCellControls();
        [[nodiscard]] sim::LabCellPosition SelectedPosition() const;
        void BuildCell() const;
        void BuildRecording();
        void Report(const std::expected<void, std::string>& result);

        // --- 新しい世界の実験室(editor/lab_world_panel.cpp。R-12・T-1532)---
        bool CreateWorldSession();
        void BuildWorld();
        void BuildWorldControls();
        void BuildWorldRefineControls();  // 範囲を細かくする(T-1557)
        void BuildWorldStepControls();
        void BuildWorldSlice();
        void BuildWorldCell() const;
        [[nodiscard]] sim::LabCellRange WorldPlaceRange() const;
        [[nodiscard]] std::optional<sim::Command> ComposedWorldCommand(bool temperatureOnly) const;
        void RunAutoWorld();
        [[nodiscard]] std::expected<void, std::string> RunAutoWorldBox(size_t shapeIndex,
                                                                       std::span<const sim::SpeciesAmount> wood);
        [[nodiscard]] std::expected<void, std::string> ReplayWorldInNewSession(const sim::LabRecording& recorded);
        void BuildWorldRecording();
        // 記録の表の中身から、箱が持たない表を作り直して足す(別の起動の記録)
        [[nodiscard]] std::expected<void, std::string> AddWorldRecordedTables(sim::LabWorldSession& session,
                                                                              const sim::LabRecording& recording) const;
        // 記録の機械の指紋を今の機械と比べた 1 行(違えば「ずれは不具合とは限らない」)
        [[nodiscard]] std::string DescribeRecordedMachine(const sim::LabRecording& recording) const;

        ComPtr<ID3D12Device5> m_device;
        std::shared_ptr<const script::LoadedReactionTable> m_loaded;  // 世界と同じ表と中身(UseTable)
        std::shared_ptr<const sim::BakedReactionTable> m_table;       // その表(m_loaded の中を指す)
        uint64_t m_tableVersion = 0;
        uint32_t m_tableChanges = 0;  // 箱の表を替えた回数(表示用)
        std::optional<sim::LabSession> m_session;
        std::vector<sim::LabMaterial> m_materials;
        std::string m_error;    // 最後の失敗(GPU・ファイル)
        std::string m_message;  // 最後の操作の結果

        // --- 操作の状態(View。世界に入らない)---
        size_t m_shapeChoice = 0;  // 箱の大きさ(lab_panel.cpp の BOX_SHAPES の添字。T-0173)
        std::array<int, 3> m_cell = {3, 3, 3};
        // 選んだ細かいセル(T-0350): 段の数(0 = 箱のセル)と箱のセル m_cell の中の座標、断面の細かい z(箱のセルの中の 0〜3)
        int m_fineLevel = 0;
        std::array<int, 3> m_fineCell = {0, 0, 0};
        int m_fineZ = 0;
        size_t m_preset = 0;  // ひな形(m_materials の添字。初めはパッケージの place_material)
        MaterialRows m_rows{};
        RangeKind m_rangeKind = RangeKind::Cell;
        std::array<int, 3> m_rangeLow = {0, 0, 0};
        std::array<int, 3> m_rangeHigh = {7, 7, 7};
        int m_temperatureKelvin = 300;
        bool m_running = false;  // 毎フレーム 1 刻み
        std::string m_recordingPath = "lab_recording.blab";

        bool m_autoPending = false;
        bool m_autoFailed = false;

        // --- 新しい世界(T-1532)---
        bool m_newWorld = false;
        size_t m_worldShapeChoice = 0;  // lab_world_panel.cpp の WORLD_BOX_SHAPES の添字
        std::optional<sim::LabWorldSession> m_worldSession;
        std::optional<sim::LabWorldComparison> m_comparison;  // 最後に「CPU と比べる」を押した結果
    };

}  // namespace bicameral::editor
