// debug_view_controller.cpp — デバッグ表示の操作。考え方は debug_view_controller.h。
#include "render/debug_view_controller.h"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

#include "core/log.h"

namespace bicameral::render {
    namespace {

        constexpr uint32_t SLICE_FAST_STEP = 8;  // Shift を押しながら断面を動かす幅

        std::string_view ModeName(DebugViewMode mode) {
            switch (mode) {
                case DebugViewMode::Volume: return "ボリューム";
                case DebugViewMode::MaximumProjection: return "最大値の投影";
                case DebugViewMode::Slice: return "断面";
            }

            return "?";
        }

        constexpr std::array<char, 3> AXIS_NAMES = {'x', 'y', 'z'};

        std::array<float, 4> ToFloat4(Vector3 vector) {
            return {vector.x, vector.y, vector.z, 0.0f};
        }

        // 最初のカメラの注視点は見る体積の真ん中(N = 64 なら前の既定の (32, 32, 32)。見る体積が箱そのもの〔N = 32〕の世界でも箱を見る。T-1501)
        OrbitCameraState CenteredOnGrid(OrbitCameraState camera, uint32_t gridSize) {
            const float middle = static_cast<float>(gridSize) / 2.0f;
            camera.target = {middle, middle, middle};
            return camera;
        }

    }  // namespace

    DebugViewController::DebugViewController(uint32_t gridSize, const DebugViewSettings& settings,
                                             const OrbitCameraState& camera)
        : m_gridSize(gridSize), m_settings(settings), m_camera(CenteredOnGrid(camera, gridSize)) {
        m_settings.sliceAxis = std::min(m_settings.sliceAxis, 2u);
        // 見る体積の外の断面は真ん中へ(既定の 32 は N = 64 の真ん中。N = 32 なら 16。T-1501)
        if (m_settings.slicePosition >= gridSize)
            m_settings.slicePosition = gridSize / 2;
    }

    std::vector<CellCoordinate> DebugViewController::HandleInput(std::span<const InputEvent> events, uint32_t width,
                                                                 uint32_t height) {
        std::vector<CellCoordinate> pokes;
        for (const InputEvent& event : events) {
            if (event.kind == InputKind::KeyDown)
                HandleKey(event);
            else if (event.kind == InputKind::Wheel)
                m_camera.Zoom(event.wheelSteps);
            else
                HandlePointer(event, width, height, pokes);
        }

        return pokes;
    }

    // --- ポインタ ---

    void DebugViewController::HandlePointer(const InputEvent& event, uint32_t width, uint32_t height,
                                            std::vector<CellCoordinate>& pokes) {
        const bool down = event.kind == InputKind::ButtonDown;
        if (event.kind == InputKind::PointerMove) {
            const auto deltaX = static_cast<float>(event.x - m_lastX);
            const auto deltaY = static_cast<float>(event.y - m_lastY);
            if (m_rotating)
                m_camera.Orbit(deltaX, deltaY);

            if (m_panning)
                m_camera.Pan(deltaX, deltaY, height);

            if (m_leftHeld)
                AddDragCell(event, width, height);
        } else if (event.button == PointerButton::Right)
            m_rotating = down;
        else if (event.button == PointerButton::Middle)
            m_panning = down;
        else if (down) {
            // 左クリック: 画素の中心を通る光線が断面に当たったセルをつつく。Shift なら光線のまま物を押す(当たる物は GPU が決める)
            const CameraRay ray = RayThroughPixel(m_camera.Basis(width, height), static_cast<float>(event.x) + 0.5f,
                                                  static_cast<float>(event.y) + 0.5f, width, height);
            if (event.shift)
                m_pushRays.push_back(ray);

            const auto cell = PickCell(ray);
            if (cell && !event.shift)
                pokes.push_back(*cell);

            m_leftHeld = !event.shift;
        } else if (m_leftHeld) {  // 左ボタンを離した
            m_leftHeld = false;
            m_drag.released = true;
        }

        m_lastX = event.x;
        m_lastY = event.y;
        m_pointerSeen = true;
    }

    std::optional<CameraRay> DebugViewController::CursorRay(uint32_t width, uint32_t height) const {
        if (!m_pointerSeen || m_rotating || m_panning)
            return std::nullopt;

        return RayThroughPixel(m_camera.Basis(width, height), static_cast<float>(m_lastX) + 0.5f,
                               static_cast<float>(m_lastY) + 0.5f, width, height);
    }

    std::optional<CellCoordinate> DebugViewController::CursorCell(uint32_t width, uint32_t height) const {
        const auto ray = CursorRay(width, height);
        if (!ray)
            return std::nullopt;

        return PickCell(*ray);
    }

    // 拾い方があればそれ(筆の「面に沿って」。T-0332)、拾えなければ断面のセル
    std::optional<CellCoordinate> DebugViewController::PickCell(const CameraRay& ray) const {
        if (m_cellPicker) {
            if (const auto picked = m_cellPicker(ray))
                return picked;
        }

        return PickSliceCell(ray, m_settings.sliceAxis, m_settings.slicePosition, m_gridSize);
    }

    // 左ボタンを押したまま動いた所の断面のセル(続けて同じセルは足さない)
    void DebugViewController::AddDragCell(const InputEvent& event, uint32_t width, uint32_t height) {
        const CameraRay ray = RayThroughPixel(m_camera.Basis(width, height), static_cast<float>(event.x) + 0.5f,
                                              static_cast<float>(event.y) + 0.5f, width, height);
        const auto cell = PickCell(ray);
        if (cell && (m_drag.cells.empty() || m_drag.cells.back() != *cell))
            m_drag.cells.push_back(*cell);
    }

    PointerDrag DebugViewController::TakeDrag() {
        return std::exchange(m_drag, {});
    }

    // --- キー ---

    void DebugViewController::HandleKey(const InputEvent& event) {
        const DebugViewSettings before = m_settings;
        const uint32_t step = event.shift ? SLICE_FAST_STEP : 1;
        switch (event.key) {
            case '1': m_settings.mode = DebugViewMode::Volume; break;
            case '2': m_settings.mode = DebugViewMode::MaximumProjection; break;
            case '3': m_settings.mode = DebugViewMode::Slice; break;
            case 'X': m_settings.sliceAxis = 0; break;
            case 'Y': m_settings.sliceAxis = 1; break;
            case 'Z': m_settings.sliceAxis = 2; break;
            case 'Q': m_settings.slicePosition -= std::min(step, m_settings.slicePosition); break;
            case 'E': m_settings.slicePosition = std::min(m_settings.slicePosition + step, m_gridSize - 1); break;
            case 'B': m_settings.showActiveBlocks = !m_settings.showActiveBlocks; break;
            case 'L': m_settings.logarithmic = !m_settings.logarithmic; break;
            case 'C':
                m_settings.quantity = static_cast<DebugViewQuantity>((static_cast<uint32_t>(m_settings.quantity) + 1) %
                                                                     DEBUG_VIEW_QUANTITY_COUNT);
                break;
            case 'O':
                m_camera.ToggleProjection();
                Log(Channel::Render, Level::Info, "カメラ: {}", m_camera.State().orthographic ? "平行投影" : "透視");
                return;
            case 'R':
                m_camera.Reset();
                Log(Channel::Render, Level::Info, "カメラを戻した");
                return;
            case 'T': m_traceRequested = true; return;
            default: return;
        }

        const bool changed = before.mode != m_settings.mode || before.sliceAxis != m_settings.sliceAxis ||
                             before.slicePosition != m_settings.slicePosition ||
                             before.showActiveBlocks != m_settings.showActiveBlocks ||
                             before.logarithmic != m_settings.logarithmic || before.quantity != m_settings.quantity;

        if (changed)
            Log(Channel::Render, Level::Info, "表示: {}", Describe());
    }

    bool DebugViewController::TakeTraceRequest() {
        const bool requested = m_traceRequested;
        m_traceRequested = false;

        return requested;
    }

    std::vector<CameraRay> DebugViewController::TakePushRays() {
        return std::exchange(m_pushRays, {});
    }

    // --- 描画へ ---

    DebugViewConstants DebugViewController::Constants(uint32_t extractionIndex, uint32_t width, uint32_t height) const {
        const CameraBasis basis = m_camera.Basis(width, height);
        uint32_t flags = 0;
        if (m_settings.showActiveBlocks)
            flags |= VIEW_FLAG_ACTIVE_BLOCKS;

        if (m_settings.logarithmic)
            flags |= VIEW_FLAG_LOGARITHMIC;

        flags |= static_cast<uint32_t>(m_settings.quantity) << VIEW_QUANTITY_SHIFT;
        std::array<float, 4> spans{};
        for (uint32_t slot = 0; slot < m_scales.size(); ++slot) {
            spans[slot] = m_scales[slot].spanMicromoles;
            flags |= m_scales[slot].depletion ? 1u << (VIEW_DEPLETION_SHIFT + slot) : 0u;
        }

        return {.extractionIndex = extractionIndex,
                .width = width,
                .height = height,
                .flags = flags,
                .mode = static_cast<uint32_t>(m_settings.mode),
                .sliceAxis = m_settings.sliceAxis,
                .slicePosition = m_settings.slicePosition,
                .orthographic = basis.orthographic ? 1u : 0u,
                .position = ToFloat4(basis.position),
                .forward = ToFloat4(basis.forward),
                .right = ToFloat4(basis.right),
                .up = ToFloat4(basis.up),
                .speciesSpans = spans};
    }

    void DebugViewController::UseSpeciesScales(uint64_t tableVersion,
                                               const std::array<DebugViewSpeciesScale, 3>& scales) {
        m_scales = scales;
        m_scalesVersion = tableVersion;
    }

    std::string DebugViewController::Describe() const {
        const auto quantity = static_cast<uint32_t>(m_settings.quantity);
        std::string quantityName = "温度";
        if (quantity > 0) {
            const std::string& label = m_scales[quantity - 1].label;
            quantityName = label.empty() ? std::format("物質の枠 {}(なし)", quantity) : label;
        }

        return std::format("{}  断面 {} = {}  活性なブロック {}  色 {}({})", ModeName(m_settings.mode),
                           AXIS_NAMES[m_settings.sliceAxis], m_settings.slicePosition,
                           m_settings.showActiveBlocks ? "あり" : "なし", quantityName,
                           m_settings.logarithmic ? "対数" : "線形");
    }

    bool ParseDebugViewMode(std::string_view name, DebugViewMode& mode) {
        if (name == "volume")
            mode = DebugViewMode::Volume;
        else if (name == "mip")
            mode = DebugViewMode::MaximumProjection;
        else if (name == "slice")
            mode = DebugViewMode::Slice;
        else
            return false;

        return true;
    }

}  // namespace bicameral::render
