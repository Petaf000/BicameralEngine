// gpu_liquid_levels_bench.cpp — 輪の境目(レベルをまたぐ面)の液体の跳ね返りを GPU で測る(T-1454・W-2 の GPU 版・捨てる試作)。
// shaders/bench/liquid_levels.hlsl をセル・面・柱の一覧(この試験が作る)の上で回す。tools/liquid_implicit_proto/bench.py と同じ測り:
//   縦の断面の水路 96 m(高さ 4 m・奥行き 1 m・奥と手前は壁)に、x < λ/2 の山(0.2 m)を置いて離す。水位計 A 56 m・B 72 m。
//   一様 0.5 m / 一様 1 m / 境目(64 m まで 0.5 m・その先 1 m)の 3 つを流し、跳ね返り = max |A の水位(境目)− A の水位(一様 0.5 m)|
//   ÷ 入った波(A の右向きの成分の最大。(η + q/c)/2)。量(細かい単位の和)が毎ティックビット単位で同じかも確かめる。
// ctest には登録しない。走らせ方: `job.py run -Preset release -Exe gpu_liquid_levels_bench`
#include <algorithm>
#include <bit>
#include <cmath>
#include <expected>
#include <format>
#include <string>
#include <vector>

#include "core/aliases.h"
#include "core/log.h"
#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"

using namespace bicameral;

namespace {

    // --- シェーダーの定数(liquid_levels.hlsl と同じ)---
    constexpr uint32_t GROUP = 256;
    constexpr uint32_t COLUMN_GROUP = 64;
    constexpr uint32_t FULL = 60000;
    constexpr uint32_t NONE = 0xFFFFFFFFu;
    constexpr uint32_t UAV_COUNT = 21;
    constexpr uint32_t ROOT_CONSTANTS = 8;
    constexpr uint32_t PARTIAL_COUNT_CONSTANT = 3;
    constexpr uint32_t REDUCE_MODE_CONSTANT = 7;

    constexpr double GRAVITY = 9.80665;
    constexpr double TICK_SECONDS = 1.0 / 60.0;
    constexpr double PI = 3.14159265358979323846;

    enum class Entry : uint8_t {
        Clear,
        Settle,
        Hydrostatic,
        Predict,
        FaceAssemble,
        CellAssemble,
        Residual,
        Direction,
        Update,
        ColumnPre,
        Reduce,
        Velocity,
        Outflow,
        Apply,
        Count
    };

    constexpr const char* ENTRY_NAMES[] = {"clear",         "settle",   "hydrostatic", "predict", "face_assemble",
                                           "cell_assemble", "residual", "direction",   "update",  "column_pre",
                                           "reduce",        "velocity", "outflow",     "apply"};

    // --- 一覧の型(liquid_levels.hlsl の LlCell・LlFace・LlColumn と同じ並び)---
    struct CellInfo {
        uint32_t column = 0;
        uint32_t coarse = 0;
        float edge = 0;
        float center = 0;
        uint32_t faceFirst = 0;
        uint32_t faceCount = 0;
        uint32_t upFace = NONE;
        uint32_t pad = 0;
    };

    struct FaceInfo {
        uint32_t cellA = 0;
        uint32_t cellB = 0;
        uint32_t axis = 0;
        uint32_t ratio = 1;
        float area = 0;
        float distance = 0;
        float offsetA = 0;
        float offsetB = 0;
        float height = 0;
        uint32_t pad[3] = {};
    };

    struct ColumnInfo {
        uint32_t first = 0;
        uint32_t count = 0;
        float edge = 0;
        uint32_t pad = 0;
    };

    static_assert(sizeof(CellInfo) == 32 && sizeof(FaceInfo) == 48 && sizeof(ColumnInfo) == 16);

    struct Segment {
        double length = 0;
        double edge = 0;
    };

    // --- 水路の一覧を作る(縦の断面・奥行き 1 m・高さ 4 m)---
    struct Mesh {
        std::vector<CellInfo> cells;
        std::vector<FaceInfo> faces;
        std::vector<ColumnInfo> columns;
        std::vector<uint32_t> columnCells;
        std::vector<uint32_t> cellFaces;
        std::vector<double> columnX0;  // 柱の左端
        std::vector<uint32_t> columnZ;
        std::vector<uint32_t> amounts;
    };

    struct SegmentCells {
        uint32_t columns = 0;
        uint32_t rows = 0;
        uint32_t depthCount = 0;
        std::vector<uint32_t> index;  // [ix][iz][iy]

        [[nodiscard]] uint32_t At(uint32_t x, uint32_t z, uint32_t y) const {
            return index[(size_t{x} * depthCount + z) * rows + y];
        }
    };

    void AddFace(Mesh& mesh, FaceInfo face) {
        if (face.axis == 1)
            mesh.cells[face.cellA].upFace = static_cast<uint32_t>(mesh.faces.size());

        mesh.faces.push_back(face);
    }

    SegmentCells AddSegment(Mesh& mesh, const Segment& segment, double x0, double finest) {
        constexpr double HEIGHT = 4.0;
        constexpr double THICKNESS = 1.0;
        const double dx = segment.edge;
        SegmentCells cells{.columns = static_cast<uint32_t>(std::lround(segment.length / dx)),
                           .rows = static_cast<uint32_t>(std::lround(HEIGHT / dx)),
                           .depthCount = static_cast<uint32_t>(std::lround(THICKNESS / dx))};
        for (uint32_t x = 0; x < cells.columns; ++x) {
            for (uint32_t z = 0; z < cells.depthCount; ++z) {
                const auto column = static_cast<uint32_t>(mesh.columns.size());
                mesh.columns.push_back({.first = static_cast<uint32_t>(mesh.columnCells.size()),
                                        .count = cells.rows,
                                        .edge = static_cast<float>(dx)});
                mesh.columnX0.push_back(x0 + x * dx);
                mesh.columnZ.push_back(z);
                for (uint32_t y = 0; y < cells.rows; ++y) {
                    const auto cell = static_cast<uint32_t>(mesh.cells.size());
                    mesh.cells.push_back({.column = column,
                                          .coarse = dx > finest ? 1u : 0u,
                                          .edge = static_cast<float>(dx),
                                          .center = static_cast<float>((y + 0.5) * dx)});
                    mesh.columnCells.push_back(cell);
                    cells.index.push_back(cell);
                }
            }
        }

        const auto area = static_cast<float>(dx * dx);
        const auto edge = static_cast<float>(dx);
        const FaceInfo same{.area = area, .distance = edge, .height = edge};
        for (uint32_t x = 0; x < cells.columns; ++x) {
            for (uint32_t z = 0; z < cells.depthCount; ++z) {
                for (uint32_t y = 0; y < cells.rows; ++y) {
                    FaceInfo face = same;
                    face.cellA = cells.At(x, z, y);
                    if (x + 1 < cells.columns) {
                        face.cellB = cells.At(x + 1, z, y);
                        face.axis = 0;
                        AddFace(mesh, face);
                    }

                    if (y + 1 < cells.rows) {
                        face.cellB = cells.At(x, z, y + 1);
                        face.axis = 1;
                        AddFace(mesh, face);
                    }

                    if (z + 1 < cells.depthCount) {
                        face.cellB = cells.At(x, z + 1, y);
                        face.axis = 2;
                        AddFace(mesh, face);
                    }
                }
            }
        }

        return cells;
    }

    // 左の区間の右端と右の区間の左端をつなぐ(同じ大きさ = ふつうの面・右が 2 倍 = 細かい面ごとにレベルをまたぐ面)
    void JoinSegments(Mesh& mesh, const SegmentCells& left, const Segment& leftSegment, const SegmentCells& right,
                      const Segment& rightSegment) {
        const auto fine = static_cast<float>(leftSegment.edge);
        if (std::abs(rightSegment.edge - leftSegment.edge) < 1e-9) {
            for (uint32_t z = 0; z < left.depthCount; ++z) {
                for (uint32_t y = 0; y < left.rows; ++y)
                    AddFace(mesh, {.cellA = left.At(left.columns - 1, z, y),
                                   .cellB = right.At(0, z, y),
                                   .axis = 0,
                                   .area = fine * fine,
                                   .distance = fine,
                                   .height = fine});
            }

            return;
        }

        const auto coarse = static_cast<float>(rightSegment.edge);
        for (uint32_t z = 0; z < left.depthCount; ++z) {
            for (uint32_t y = 0; y < left.rows; ++y)
                AddFace(mesh, {.cellA = left.At(left.columns - 1, z, y),
                               .cellB = right.At(0, z / 2, y / 2),
                               .axis = 0,
                               .ratio = 8,
                               .area = fine * fine,
                               .distance = (fine + coarse) * 0.5f,
                               .offsetA = 0,
                               .offsetB = static_cast<float>(y % 2) * fine,
                               .height = fine});
        }
    }

    Mesh BuildMesh(const std::vector<Segment>& segments) {
        Mesh mesh;
        double finest = segments.front().edge;
        for (const Segment& segment : segments)
            finest = std::min(finest, segment.edge);

        std::vector<SegmentCells> parts;
        double x0 = 0;
        for (const Segment& segment : segments) {
            parts.push_back(AddSegment(mesh, segment, x0, finest));
            x0 += segment.length;
        }

        for (size_t index = 1; index < parts.size(); ++index)
            JoinSegments(mesh, parts[index - 1], segments[index - 1], parts[index], segments[index]);

        std::vector<std::vector<uint32_t>> perCell(mesh.cells.size());
        for (uint32_t face = 0; face < mesh.faces.size(); ++face) {
            perCell[mesh.faces[face].cellA].push_back(face);
            perCell[mesh.faces[face].cellB].push_back(face);
        }

        for (uint32_t cell = 0; cell < mesh.cells.size(); ++cell) {
            mesh.cells[cell].faceFirst = static_cast<uint32_t>(mesh.cellFaces.size());
            mesh.cells[cell].faceCount = static_cast<uint32_t>(perCell[cell].size());
            mesh.cellFaces.insert(mesh.cellFaces.end(), perCell[cell].begin(), perCell[cell].end());
        }

        return mesh;
    }

    template <typename DepthOf>
    void FillMesh(Mesh& mesh, DepthOf depthOf) {
        mesh.amounts.assign(mesh.cells.size(), 0);
        for (uint32_t column = 0; column < mesh.columns.size(); ++column) {
            const ColumnInfo& info = mesh.columns[column];
            const double height = depthOf(mesh.columnX0[column] + 0.5 * info.edge);
            for (uint32_t row = 0; row < info.count; ++row) {
                const double fill = std::clamp((height - row * info.edge) / info.edge, 0.0, 1.0);
                mesh.amounts[mesh.columnCells[info.first + row]] = static_cast<uint32_t>(std::lround(fill * FULL));
            }
        }
    }

    // --- GPU ---
    struct Context {
        ID3D12Device5* device = nullptr;
        gpu::ImmediateQueue* queue = nullptr;
        ComPtr<ID3D12RootSignature> rootSignature;
        gpu::RootSignatureLayout layout;
        std::vector<ComPtr<ID3D12PipelineState>> pipelines;
        std::vector<ComPtr<ID3D12PipelineState>> otherPipelines;  // 粗いセルの量の持ち方がもう一方の形(入れ替えて使う)
        bool fineCoarse = false;  // 粗いセルの量を細かい単位で持つ(T-1478 の切り分け。liquid_levels_fine_*)
        uint32_t iterations = 8;
        uint32_t segment = 0;
    };

    struct World {
        Mesh mesh;
        ComPtr<ID3D12Resource> buffers[UAV_COUNT];

        [[nodiscard]] uint32_t CellGroups() const {
            return static_cast<uint32_t>((mesh.cells.size() + GROUP - 1) / GROUP);
        }

        [[nodiscard]] uint32_t FaceGroups() const {
            return static_cast<uint32_t>((mesh.faces.size() + GROUP - 1) / GROUP);
        }

        [[nodiscard]] uint32_t ColumnGroups() const {
            return static_cast<uint32_t>((mesh.columns.size() + COLUMN_GROUP - 1) / COLUMN_GROUP);
        }
    };

    // UAV の番号(liquid_levels.hlsl の register と同じ)
    enum Slot : uint32_t {
        CellsSlot,
        FacesSlot,
        ColumnsSlot,
        ColumnCellsSlot,
        CellFacesSlot,
        AmountSlot,
        AmountNextSlot,
        VelocitySlot,
        EtaSlot,
        FaceStateSlot,
        DiagonalSlot,
        PressureSlot,
        ResidualSlot,
        DirectionOldSlot,
        DirectionNewSlot,
        PreconditionedSlot,
        ProductSlot,
        PartialsSlot,
        ScalarsSlot,
        OutflowSlot,
        StatsSlot
    };

    std::expected<Context, std::string> CreateContext(ID3D12Device5* device, gpu::ImmediateQueue& queue) {
        Context context{.device = device, .queue = &queue};
        context.layout = {.uavCount = UAV_COUNT, .rootConstantCount = ROOT_CONSTANTS};
        context.rootSignature = gpu::CreateRootSignature(device, context.layout);
        if (!context.rootSignature)
            return std::unexpected("ルート署名を作れない");

        for (const char* variant : {"bench/liquid_levels_", "bench/liquid_levels_fine_"}) {
            auto& target = std::string_view(variant).ends_with("fine_") ? context.otherPipelines : context.pipelines;
            for (const char* entry : ENTRY_NAMES) {
                const std::string name = std::string(variant) + entry + ".cso";
                const auto bytecode = gpu::LoadShader(name);
                if (!bytecode)
                    return std::unexpected(bytecode.error());

                auto pipeline = gpu::CreateComputePipeline(device, context.rootSignature.Get(), *bytecode);
                if (!pipeline)
                    return std::unexpected("パイプラインを作れない: " + name);

                target.push_back(pipeline);
            }
        }

        return context;
    }

    std::expected<World, std::string> CreateWorld(Context& context, Mesh mesh) {
        World world{.mesh = std::move(mesh)};
        const uint64_t cells = world.mesh.cells.size();
        const uint64_t faces = world.mesh.faces.size();
        const uint64_t bytes[UAV_COUNT] = {cells * 32,
                                           faces * 48,
                                           world.mesh.columns.size() * 16,
                                           world.mesh.columnCells.size() * 4,
                                           world.mesh.cellFaces.size() * 4,
                                           cells * 4,
                                           cells * 4,
                                           faces * 4,
                                           world.mesh.columns.size() * 4,
                                           faces * 16,
                                           cells * 4,
                                           cells * 4,
                                           cells * 4,
                                           cells * 4,
                                           cells * 4,
                                           cells * 4,
                                           cells * 4,
                                           65536 * 4,
                                           256,
                                           cells * 4,
                                           256};
        for (uint32_t slot = 0; slot < UAV_COUNT; ++slot) {
            world.buffers[slot] = gpu::CreateBuffer(context.device, std::max<uint64_t>(bytes[slot], 256),
                                                    gpu::BufferKind::UnorderedAccess);
            if (!world.buffers[slot])
                return std::unexpected("世界のバッファを作れない");
        }

        // 一覧と初めの量を送る
        const std::span<const std::byte> sources[] = {
            std::as_bytes(std::span(world.mesh.cells)),     std::as_bytes(std::span(world.mesh.faces)),
            std::as_bytes(std::span(world.mesh.columns)),   std::as_bytes(std::span(world.mesh.columnCells)),
            std::as_bytes(std::span(world.mesh.cellFaces)), std::as_bytes(std::span(world.mesh.amounts))};
        const Slot targets[] = {CellsSlot, FacesSlot, ColumnsSlot, ColumnCellsSlot, CellFacesSlot, AmountNextSlot};
        std::vector<ComPtr<ID3D12Resource>> uploads;
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return std::unexpected("コマンドリストを始められない");

        for (size_t index = 0; index < std::size(sources); ++index) {
            uploads.push_back(gpu::CreateFilledUpload(context.device, sources[index]));
            if (!uploads.back())
                return std::unexpected("送るバッファを作れない");

            list->CopyBufferRegion(world.buffers[targets[index]].Get(), 0, uploads.back().Get(), 0,
                                   sources[index].size());
        }

        if (!context.queue->ExecuteAndWait())
            return std::unexpected("送れない");

        return world;
    }

    struct Recorder {
        const Context* context = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;

        void Dispatch(Entry entry, uint32_t groups) {
            list->SetPipelineState(context->pipelines[static_cast<uint32_t>(entry)].Get());
            list->Dispatch(groups, 1, 1);

            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

        void Reduce(uint32_t mode, uint32_t partialCount) {
            const uint32_t index = context->layout.RootConstantIndex();
            list->SetComputeRoot32BitConstant(index, mode, REDUCE_MODE_CONSTANT);
            list->SetComputeRoot32BitConstant(index, partialCount, PARTIAL_COUNT_CONSTANT);
            Dispatch(Entry::Reduce, 1);
        }
    };

    void Bind(const Recorder& recorder, const World& world, uint32_t frictionShift) {
        ID3D12GraphicsCommandList* list = recorder.list;
        list->SetComputeRootSignature(recorder.context->rootSignature.Get());
        for (uint32_t slot = 0; slot < UAV_COUNT; ++slot)
            list->SetComputeRootUnorderedAccessView(slot, world.buffers[slot]->GetGPUVirtualAddress());

        const float damp = static_cast<float>(1.0 - std::ldexp(1.0, -static_cast<int>(frictionShift)));
        const uint32_t constants[ROOT_CONSTANTS] = {static_cast<uint32_t>(world.mesh.cells.size()),
                                                    static_cast<uint32_t>(world.mesh.faces.size()),
                                                    static_cast<uint32_t>(world.mesh.columns.size()),
                                                    world.CellGroups(),
                                                    std::bit_cast<uint32_t>(damp),
                                                    recorder.context->segment,
                                                    0,
                                                    0};
        list->SetComputeRoot32BitConstants(recorder.context->layout.RootConstantIndex(), ROOT_CONSTANTS, constants, 0);
    }

    void BindDirections(const Recorder& recorder, const World& world, uint32_t iteration) {
        recorder.list->SetComputeRootUnorderedAccessView(
            DirectionOldSlot,
            world.buffers[iteration % 2 == 0 ? DirectionOldSlot : DirectionNewSlot]->GetGPUVirtualAddress());
        recorder.list->SetComputeRootUnorderedAccessView(
            DirectionNewSlot,
            world.buffers[iteration % 2 == 0 ? DirectionNewSlot : DirectionOldSlot]->GetGPUVirtualAddress());
    }

    void RecordTick(Recorder& recorder, World& world) {
        const uint32_t cellGroups = world.CellGroups();
        const uint32_t columnGroups = world.ColumnGroups();
        const bool column = recorder.context->segment != 0;
        const uint32_t dotCount = column ? columnGroups : cellGroups;
        Bind(recorder, world, 14);

        recorder.Dispatch(Entry::Predict, world.FaceGroups());
        recorder.Dispatch(Entry::FaceAssemble, world.FaceGroups());
        recorder.Dispatch(Entry::CellAssemble, cellGroups);
        BindDirections(recorder, world, 0);
        recorder.Dispatch(Entry::Residual, cellGroups);
        if (column)
            recorder.Dispatch(Entry::ColumnPre, columnGroups);

        recorder.Reduce(0, dotCount);
        for (uint32_t iteration = 0; iteration < recorder.context->iterations; ++iteration) {
            BindDirections(recorder, world, iteration);
            recorder.Dispatch(Entry::Direction, cellGroups);
            recorder.Reduce(1, cellGroups);
            recorder.Dispatch(Entry::Update, cellGroups);
            if (column)
                recorder.Dispatch(Entry::ColumnPre, columnGroups);
            if (iteration + 1 < recorder.context->iterations)
                recorder.Reduce(2, dotCount);
        }

        recorder.Dispatch(Entry::Velocity, world.FaceGroups());
        recorder.Dispatch(Entry::Outflow, cellGroups);
        recorder.Dispatch(Entry::Apply, cellGroups);
        recorder.Dispatch(Entry::Settle, columnGroups);
    }

    bool InitWorld(Context& context, World& world) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        Recorder recorder{.context = &context, .list = list};
        Bind(recorder, world, 14);
        recorder.Dispatch(Entry::Clear, std::max(world.CellGroups(), world.FaceGroups()));
        recorder.Dispatch(Entry::Settle, world.ColumnGroups());
        recorder.Dispatch(Entry::Hydrostatic, world.CellGroups());
        return context.queue->ExecuteAndWait();
    }

    bool RunTick(Context& context, World& world) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        Recorder recorder{.context = &context, .list = list};
        RecordTick(recorder, world);
        return context.queue->ExecuteAndWait();
    }

    struct Snapshot {
        std::vector<uint32_t> amounts;
        std::vector<float> velocity;
        uint32_t lost = 0;
    };

    std::expected<Snapshot, std::string> ReadWorld(const Context& context, const World& world) {
        const uint64_t cells = world.mesh.cells.size();
        const uint64_t faces = world.mesh.faces.size();
        const ComPtr<ID3D12Resource> amountBack = gpu::CreateBuffer(context.device, cells * 4,
                                                                    gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> velocityBack = gpu::CreateBuffer(context.device, faces * 4,
                                                                      gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> statsBack = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::Readback);
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!amountBack || !velocityBack || !statsBack || list == nullptr)
            return std::unexpected("読み戻しを作れない");

        list->CopyBufferRegion(amountBack.Get(), 0, world.buffers[AmountSlot].Get(), 0, cells * 4);
        list->CopyBufferRegion(velocityBack.Get(), 0, world.buffers[VelocitySlot].Get(), 0, faces * 4);
        list->CopyBufferRegion(statsBack.Get(), 0, world.buffers[StatsSlot].Get(), 0, 256);
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("読み戻しに失敗");

        Snapshot snapshot;
        snapshot.amounts.resize(cells);
        snapshot.velocity.resize(faces);
        uint32_t stats[64] = {};
        if (!gpu::ReadBuffer(amountBack.Get(), std::as_writable_bytes(std::span(snapshot.amounts))) ||
            !gpu::ReadBuffer(velocityBack.Get(), std::as_writable_bytes(std::span(snapshot.velocity))) ||
            !gpu::ReadBuffer(statsBack.Get(), std::as_writable_bytes(std::span(stats))))
            return std::unexpected("読み戻せない");

        snapshot.lost = stats[0];
        return snapshot;
    }

    // セルの量の単位の数(粗いセルを細かい単位で持つ形では 8。liquid_levels.hlsl の UnitScale)
    uint32_t UnitScale(bool fineCoarse, const Mesh& mesh, size_t cell) {
        return fineCoarse && mesh.cells[cell].coarse != 0 ? 8u : 1u;
    }

    // 細かい単位の量の和(粗い単位で持つ粗いセルは 8 倍)+ 上から失った量
    uint64_t TotalAmount(bool fineCoarse, const Mesh& mesh, const Snapshot& snapshot) {
        uint64_t total = snapshot.lost;
        for (size_t cell = 0; cell < mesh.cells.size(); ++cell)
            total += uint64_t{snapshot.amounts[cell]} * (mesh.cells[cell].coarse != 0 && !fineCoarse ? 8u : 1u);

        return total;
    }

    // --- 水位計(x を含む・奥の 0 番の柱)---
    struct Gauge {
        uint32_t column = 0;
        std::vector<uint32_t> leftFaces;
    };

    Gauge MakeGauge(const Mesh& mesh, double x) {
        Gauge gauge;
        for (uint32_t column = 0; column < mesh.columns.size(); ++column) {
            if (mesh.columnZ[column] == 0 && mesh.columnX0[column] <= x &&
                x < mesh.columnX0[column] + mesh.columns[column].edge)
                gauge.column = column;
        }

        for (uint32_t face = 0; face < mesh.faces.size(); ++face) {
            const FaceInfo& info = mesh.faces[face];
            if (info.axis == 0 && mesh.cells[info.cellB].column == gauge.column)
                gauge.leftFaces.push_back(face);
        }

        return gauge;
    }

    // 水位(m)と単位幅の流量 q(m²/s。左の面の 速さ × 濡れた高さ = bench.py の q_at)
    std::pair<double, double> ReadGauge(bool fineCoarse, const Mesh& mesh, const Snapshot& snapshot,
                                        const Gauge& gauge) {
        const ColumnInfo& info = mesh.columns[gauge.column];
        double sum = 0;
        for (uint32_t row = 0; row < info.count; ++row) {
            const uint32_t cell = mesh.columnCells[info.first + row];
            sum += static_cast<double>(snapshot.amounts[cell]) / UnitScale(fineCoarse, mesh, cell);
        }

        const auto fillOf = [&](uint32_t cell) {
            return static_cast<double>(snapshot.amounts[cell]) / (double{FULL} * UnitScale(fineCoarse, mesh, cell));
        };
        double flow = 0;
        for (const uint32_t face : gauge.leftFaces) {
            const FaceInfo& faceInfo = mesh.faces[face];
            const double fillA = fillOf(faceInfo.cellA);
            const double fillB = fillOf(faceInfo.cellB);
            flow += snapshot.velocity[face] * std::clamp(0.5 * (fillA + fillB), 0.0, 1.0) * faceInfo.height;
        }

        return {sum * info.edge / FULL, flow};
    }

    struct RunResult {
        std::vector<double> etaA;
        double incoming = 0;
        double transmitted = 0;
        bool conserved = true;
    };

    std::expected<RunResult, std::string> RunChannel(Context& context, const std::vector<Segment>& segments,
                                                     double depth, double wavelength) {
        constexpr double HUMP = 0.2;
        constexpr double BOUNDARY = 64.0;
        constexpr double OFFSET = 8.0;
        const double half = wavelength / 2.0;
        Mesh mesh = BuildMesh(segments);
        FillMesh(mesh,
                 [&](double x) { return depth + (x < half ? HUMP * 0.5 * (1.0 + std::cos(PI * x / half)) : 0.0); });
        for (size_t cell = 0; cell < mesh.cells.size(); ++cell)
            mesh.amounts[cell] *= UnitScale(context.fineCoarse, mesh, cell);

        auto world = CreateWorld(context, std::move(mesh));
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world))
            return std::unexpected("初めの段に失敗");

        const Mesh& built = world->mesh;
        const Gauge gaugeA = MakeGauge(built, BOUNDARY - OFFSET);
        const Gauge gaugeB = MakeGauge(built, BOUNDARY + OFFSET);
        const double speed = std::sqrt(GRAVITY * depth);
        const auto ticks = static_cast<uint32_t>(1.1 * (BOUNDARY + OFFSET + half) / speed / TICK_SECONDS);
        RunResult result;
        uint64_t startTotal = 0;
        for (uint32_t tick = 0; tick <= ticks; ++tick) {
            if (tick > 0 && !RunTick(context, *world))
                return std::unexpected("GPU での実行に失敗");

            auto snapshot = ReadWorld(context, *world);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            const uint64_t total = TotalAmount(context.fineCoarse, built, *snapshot);
            startTotal = tick == 0 ? total : startTotal;
            result.conserved = result.conserved && total == startTotal;
            if (tick == 0)
                continue;

            const auto [heightA, flowA] = ReadGauge(context.fineCoarse, built, *snapshot, gaugeA);
            const auto [heightB, flowB] = ReadGauge(context.fineCoarse, built, *snapshot, gaugeB);
            const double etaA = heightA - depth;
            result.etaA.push_back(etaA);
            result.incoming = std::max(result.incoming, (etaA + flowA / speed) / 2.0);
            result.transmitted = std::max(result.transmitted, (heightB - depth + flowB / speed) / 2.0);
        }

        return result;
    }

    int failureCount = 0;

    std::expected<void, std::string> RunTable(Context& context, bool withFine) {
        struct Solver {
            const char* name;
            uint32_t iterations;
            uint32_t segment;
        };

        constexpr Solver SOLVERS[] = {{"Jacobi", 8, 0}, {"Jacobi", 16, 0}, {"縦 8", 4, 8}, {"縦 8", 8, 8}};
        // --fine(T-1478 の切り分け): 縦 8・8 回と Jacobi 16 回を、粗いセルの量を 8 の倍数で送る形 / 細かい単位で持つ形の両方で
        constexpr Solver FINE_SOLVERS[] = {{"縦 8", 8, 8}, {"Jacobi", 16, 0}, {"縦 8", 32, 8}};
        const std::span<const Solver> solvers = withFine ? std::span<const Solver>(FINE_SOLVERS)
                                                         : std::span<const Solver>(SOLVERS);
        Log(Channel::Gpu, Level::Info,
            "| 前処理・回数 | 深さ | λ | 入った波(一様 0.5 m)| 一様 1 m で残る | 跳ね返り(差)| ÷ 入った波 | ÷ 一様 1 m "
            "| "
            "通った波 境目 / 一様 1 m | 量 |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|---|---|---|");
        for (const Solver& solver : solvers) {
            for (const bool fineCoarse : withFine ? std::vector<bool>{false, true} : std::vector<bool>{false}) {
                if (fineCoarse != context.fineCoarse) {
                    std::swap(context.pipelines, context.otherPipelines);
                    context.fineCoarse = fineCoarse;
                }
                context.iterations = solver.iterations;
                context.segment = solver.segment;
                for (const double depth : {2.0, 2.25, 2.5}) {
                    for (const double wavelength : {4.0, 8.0}) {
                        auto fine = RunChannel(context, {{96.0, 0.5}}, depth, wavelength);
                        auto coarse = RunChannel(context, {{96.0, 1.0}}, depth, wavelength);
                        auto cross = RunChannel(context, {{64.0, 0.5}, {32.0, 1.0}}, depth, wavelength);
                        if (!fine || !coarse || !cross)
                            return std::unexpected(!fine ? fine.error() : (!coarse ? coarse.error() : cross.error()));

                        double difference = 0;
                        for (size_t tick = 0; tick < std::min(fine->etaA.size(), cross->etaA.size()); ++tick)
                            difference = std::max(difference, std::abs(fine->etaA[tick] - cross->etaA[tick]));

                        const bool conserved = fine->conserved && coarse->conserved && cross->conserved;
                        failureCount += conserved ? 0 : 1;
                        Log(Channel::Gpu, Level::Info,
                            "| {} {} 回 | {} | {:.0f} m | {:.1f} mm | {:.1f} mm | {:.2f} mm | **{:.1f} %** | {:.1f} % "
                            "| "
                            "{:.0f} % / {:.0f} % | {} |",
                            std::format("{}{}", solver.name, fineCoarse ? "(細かい単位)" : ""), solver.iterations,
                            depth, wavelength, fine->incoming * 1e3, coarse->incoming * 1e3, difference * 1e3,
                            100.0 * difference / fine->incoming, 100.0 * difference / std::max(coarse->incoming, 1e-9),
                            100.0 * cross->transmitted / fine->incoming, 100.0 * coarse->transmitted / coarse->incoming,
                            conserved ? "厳密" : "ずれ");
                    }
                }
            }
        }

        return {};
    }

    int Run(std::vector<char*> arguments) {
        const bool withFine = std::erase_if(arguments, [](const char* argument) {
                                  return std::string_view(argument) == "--fine";
                              }) != 0;
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_liquid_levels_bench [--warp] [--queue direct|compute] [--fine]");
            return 2;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_levels_bench: {}", device.error());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), options->queueType);
        if (!queue)
            return 1;

        auto context = CreateContext(device->Get(), *queue);
        if (!context) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_levels_bench: {}", context.error());
            return 1;
        }

        if (auto table = RunTable(*context, withFine); !table) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_levels_bench: {}", table.error());
            return 1;
        }

        if (failureCount != 0)
            Log(Channel::Gpu, Level::Error, "gpu_liquid_levels_bench: 量のずれ {} 件", failureCount);

        return failureCount == 0 ? 0 : 1;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
