// gpu_liquid_pressure_bench.cpp — 液体のセルだけの陰解法の圧力(C3)の GPU の捨てる試作で、1 ティックのコスト(ns/液体のセル)を測る
// (T-1453・ADR-0563・D-728)。shaders/bench/liquid_pressure.hlsl の段を一様な 3 次元の格子で回し、タイムスタンプで段ごとの時間を取る。
// 解きの数の形は 2 つ: 32bit の浮動小数点(D-728 の (c)。主)と 64bit の整数(比べの (b))。量はどちらも整数(1.0 = 60000)。
//
// 先に確かめる(合わなければ終了コード 1):
//   - 液体の総量(量の和 + 柱の上から失った量)が、毎回の読み戻しで初めとビット単位で同じ
//   - 同じ場面を 2 回流して、量・面の速さ・P がビット単位で同じ(同じ機械で同じ結果。D-709)
//   - 池が静まる(段のある水が 30 秒で柱の差 2 % 以内。tools/liquid_implicit_proto/pond.py の settle と同じ形)
//   - 定在波の周期 ÷ 理論が ±10 % 以内(縦の断面。lip_tests.py と同じ形)。柱の高さの列は --out の CSV に書き、
//     tools/liquid_implicit_proto/gpu_compare.py が CPU の参照(lip.py)と並べる
// ctest には登録しない(計測が主)。走らせ方: `job.py run -Preset release -Exe gpu_liquid_pressure_bench -- --out <フォルダ>`
//   [--iters 8] [--sizes 40 56 80 128 176] [--skip-check] [--check-only] [--skip-int]
//   [--deep](T-1454: 深い水 16〜64 セルの解きの収束の表だけ)[--column](T-1454: 時間の測りを柱の縦の前処理で)
#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstring>
#include <expected>
#include <format>
#include <fstream>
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

    // --- シェーダーの定数(liquid_pressure.hlsl と同じ)---
    constexpr uint32_t GROUP = 256;
    constexpr uint32_t COLUMN_GROUP = 64;
    constexpr uint32_t FULL = 60000;
    constexpr uint32_t UAV_COUNT = 15;
    constexpr uint32_t ROOT_CONSTANTS = 8;
    constexpr uint32_t REDUCE_MODE_CONSTANT = 7;
    constexpr uint32_t MAX_QUERIES = 1024;
    constexpr uint32_t MAX_PARTIALS = 65536;

    constexpr double GRAVITY = 9.80665;
    constexpr double TICK_SECONDS = 1.0 / 60.0;
    constexpr double PI = 3.14159265358979323846;

    enum class Entry : uint8_t {
        Clear,
        Settle,
        Hydrostatic,
        Predict,
        Assemble,
        Residual,
        Direction,
        Update,
        Reduce,
        Velocity,
        Outflow,
        Apply,
        ColumnPre,
        UpdatePage,
        Count
    };

    constexpr const char* ENTRY_NAMES[] = {"clear",    "settle",    "hydrostatic", "predict", "assemble",
                                           "residual", "direction", "update",      "reduce",  "velocity",
                                           "outflow",  "apply",     "column_pre", "update_page"};

    enum class Solve : uint8_t { Float32, Int64 };

    const char* SolveName(Solve solve) {
        return solve == Solve::Float32 ? "32bit 浮動小数点(c)" : "64bit 整数(b)";
    }

    struct Context {
        ID3D12Device5* device = nullptr;
        gpu::ImmediateQueue* queue = nullptr;
        ComPtr<ID3D12RootSignature> rootSignature;
        gpu::RootSignatureLayout layout;
        std::vector<ComPtr<ID3D12PipelineState>> pipelines[2];
        ComPtr<ID3D12QueryHeap> queryHeap;
        ComPtr<ID3D12Resource> timestampReadback;
        double ticksPerMillisecond = 0;
        uint32_t iterations = 8;
        bool column = false;          // 柱ごとの縦の前処理(T-1454)。false = Jacobi
        uint32_t columnSegment = 0;   // 縦の前処理の区切り: 0 = 柱の全部・8 = 頁ごと
        bool page = false;            // 頁の縦 8 セルの前処理を更新の段の中で(LpUpdatePage。column と一緒に立てる)
        bool recordResidual = false;  // 最後の r·z を記録する(収束の測り。時間の測りでは切る)
    };

    // --- 場面(CPU が初めの量を作る)---
    struct Scene {
        uint32_t nx = 16;
        uint32_t ny = 8;
        uint32_t nz = 1;
        double dx = 0.5;
        uint32_t frictionShift = 14;
        std::vector<uint32_t> amounts;

        [[nodiscard]] uint64_t CellCount() const { return uint64_t{nx} * ny * nz; }
        [[nodiscard]] uint32_t ColumnCount() const { return nx * nz; }
        [[nodiscard]] uint64_t Index(uint32_t x, uint32_t y, uint32_t z) const {
            return x + uint64_t{nx} * (z + uint64_t{nz} * y);
        }
    };

    // 柱ごとの水の高さ(m)から量を置く(lip.py の set_depth と同じ: 満ち具合 = clamp((h − 下端) ÷ dx, 0, 1))
    template <typename DepthOf>
    void FillScene(Scene& scene, DepthOf depthOf) {
        scene.amounts.assign(scene.CellCount(), 0);
        for (uint32_t z = 0; z < scene.nz; ++z) {
            for (uint32_t x = 0; x < scene.nx; ++x) {
                const double height = depthOf((x + 0.5) * scene.dx, (z + 0.5) * scene.dx);
                for (uint32_t y = 0; y < scene.ny; ++y) {
                    const double fill = std::clamp((height - y * scene.dx) / scene.dx, 0.0, 1.0);
                    scene.amounts[scene.Index(x, y, z)] = static_cast<uint32_t>(std::lround(fill * FULL));
                }
            }
        }
    }

    struct World {
        Scene scene;
        uint32_t readIndex = 0;
        ComPtr<ID3D12Resource> amount;
        ComPtr<ID3D12Resource> amountNext;
        ComPtr<ID3D12Resource> velocity;
        ComPtr<ID3D12Resource> columnEta;
        ComPtr<ID3D12Resource> coefficients;
        ComPtr<ID3D12Resource> pressure;
        ComPtr<ID3D12Resource> residual;
        ComPtr<ID3D12Resource> directions[2];
        ComPtr<ID3D12Resource> preconditioned;
        ComPtr<ID3D12Resource> product;
        ComPtr<ID3D12Resource> partials;
        ComPtr<ID3D12Resource> scalars;
        ComPtr<ID3D12Resource> outflowTotal;
        ComPtr<ID3D12Resource> stats;

        [[nodiscard]] uint32_t CellGroups() const {
            return static_cast<uint32_t>((scene.CellCount() + GROUP - 1) / GROUP);
        }
    };

    std::expected<Context, std::string> CreateContext(ID3D12Device5* device, gpu::ImmediateQueue& queue) {
        Context context{.device = device, .queue = &queue};
        context.layout = {.uavCount = UAV_COUNT, .rootConstantCount = ROOT_CONSTANTS};
        context.rootSignature = gpu::CreateRootSignature(device, context.layout);
        if (!context.rootSignature)
            return std::unexpected("ルート署名を作れない");

        for (uint32_t variant = 0; variant < 2; ++variant) {
            for (const char* entry : ENTRY_NAMES) {
                const std::string name = std::string("bench/liquid_pressure_") + (variant == 0 ? "" : "int_") + entry +
                                         ".cso";
                const auto bytecode = gpu::LoadShader(name);
                if (!bytecode)
                    return std::unexpected(bytecode.error());

                auto pipeline = gpu::CreateComputePipeline(device, context.rootSignature.Get(), *bytecode);
                if (!pipeline)
                    return std::unexpected("パイプラインを作れない: " + name);

                context.pipelines[variant].push_back(pipeline);
            }
        }

        context.timestampReadback = gpu::CreateBuffer(device, uint64_t{MAX_QUERIES} * 8, gpu::BufferKind::Readback);
        const D3D12_QUERY_HEAP_DESC heapDesc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = MAX_QUERIES};
        if (!context.timestampReadback || FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&context.queryHeap))))
            return std::unexpected("クエリのヒープを作れない");

        uint64_t frequency = 0;
        if (FAILED(queue.Native()->GetTimestampFrequency(&frequency)))
            return std::unexpected("タイムスタンプの周波数を得られない");

        context.ticksPerMillisecond = static_cast<double>(frequency) / 1000.0;
        return context;
    }

    std::expected<World, std::string> CreateWorld(const Context& context, Scene scene) {
        World world{.scene = std::move(scene)};
        const uint64_t cells = world.scene.CellCount();
        const auto make = [&](uint64_t bytes) {
            return gpu::CreateBuffer(context.device, std::max<uint64_t>(bytes, 256), gpu::BufferKind::UnorderedAccess);
        };

        world.amount = make(cells * 4);
        world.amountNext = make(cells * 4);
        world.velocity = make(cells * 12);
        world.columnEta = make(uint64_t{world.scene.ColumnCount()} * 4);
        world.coefficients = make(cells * 16);
        world.pressure = make(cells * 8);
        world.residual = make(cells * 8);
        world.directions[0] = make(cells * 8);
        world.directions[1] = make(cells * 8);
        world.preconditioned = make(cells * 8);
        world.product = make(cells * 8);
        world.partials = make(uint64_t{MAX_PARTIALS} * 8);
        world.scalars = make(256);
        world.outflowTotal = make(cells * 4);
        world.stats = make(256);
        const ID3D12Resource* const buffers[] = {
            world.amount.Get(),        world.amountNext.Get(),     world.velocity.Get(), world.columnEta.Get(),
            world.coefficients.Get(),  world.pressure.Get(),       world.residual.Get(), world.directions[0].Get(),
            world.directions[1].Get(), world.preconditioned.Get(), world.product.Get(),  world.partials.Get(),
            world.scalars.Get(),       world.outflowTotal.Get(),   world.stats.Get()};
        if (rng::any_of(buffers, [](const ID3D12Resource* buffer) { return buffer == nullptr; }))
            return std::unexpected("世界のバッファを作れない");

        if (world.CellGroups() > MAX_PARTIALS)
            return std::unexpected("格子が大きすぎる");

        return world;
    }

    // --- 記録 ---
    struct Recorder {
        const Context* context = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        Solve solve = Solve::Float32;
        uint32_t queries = 0;
        bool timing = false;

        void Stamp() {
            if (timing && queries < MAX_QUERIES)
                list->EndQuery(context->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queries++);
        }

        void Dispatch(Entry entry, uint32_t groups) {
            const auto variant = static_cast<uint32_t>(solve);
            list->SetPipelineState(context->pipelines[variant][static_cast<uint32_t>(entry)].Get());
            list->Dispatch(groups, 1, 1);

            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }
    };

    void BindDirections(const Recorder& recorder, const World& world, uint32_t iteration) {
        recorder.list->SetComputeRootUnorderedAccessView(7, world.directions[iteration % 2]->GetGPUVirtualAddress());
        recorder.list->SetComputeRootUnorderedAccessView(8,
                                                         world.directions[(iteration + 1) % 2]->GetGPUVirtualAddress());
    }

    void Bind(const Recorder& recorder, const World& world) {
        ID3D12GraphicsCommandList* list = recorder.list;
        list->SetComputeRootSignature(recorder.context->rootSignature.Get());
        ID3D12Resource* const buffers[UAV_COUNT] = {
            world.amount.Get(),        world.amountNext.Get(),     world.velocity.Get(), world.columnEta.Get(),
            world.coefficients.Get(),  world.pressure.Get(),       world.residual.Get(), world.directions[0].Get(),
            world.directions[1].Get(), world.preconditioned.Get(), world.product.Get(),  world.partials.Get(),
            world.scalars.Get(),       world.outflowTotal.Get(),   world.stats.Get()};
        for (uint32_t slot = 0; slot < UAV_COUNT; ++slot)
            list->SetComputeRootUnorderedAccessView(slot, buffers[slot]->GetGPUVirtualAddress());

        const Scene& scene = world.scene;
        const float damp = static_cast<float>(1.0 - std::ldexp(1.0, -static_cast<int>(scene.frictionShift)));
        const uint32_t constants[ROOT_CONSTANTS] = {scene.nx,
                                                    scene.ny,
                                                    scene.nz,
                                                    static_cast<uint32_t>(scene.CellCount()),
                                                    std::bit_cast<uint32_t>(static_cast<float>(scene.dx)),
                                                    std::bit_cast<uint32_t>(damp),
                                                    world.CellGroups(),
                                                    0};
        list->SetComputeRoot32BitConstants(recorder.context->layout.RootConstantIndex(), ROOT_CONSTANTS, constants, 0);
    }

    constexpr uint32_t PARTIAL_COUNT_CONSTANT = 6;

    void Reduce(Recorder& recorder, uint32_t mode, uint32_t partialCount) {
        recorder.list->SetComputeRoot32BitConstant(recorder.context->layout.RootConstantIndex(), mode,
                                                   REDUCE_MODE_CONSTANT);
        recorder.list->SetComputeRoot32BitConstant(recorder.context->layout.RootConstantIndex(), partialCount,
                                                   PARTIAL_COUNT_CONSTANT);
        recorder.Dispatch(Entry::Reduce, 1);
    }

    // 段の区切り(時刻を取る所): 予測 + 組み立て / 残差 / 共役勾配 / 面の速さ / 移し + オーバーフロー
    constexpr uint32_t STAGES = 5;
    constexpr const char* STAGE_NAMES[STAGES] = {"組み立て", "残差", "解き", "速さ", "移し"};

    void RecordTick(Recorder& recorder, World& world) {
        const uint32_t groups = world.CellGroups();
        const uint32_t columnGroups = (world.scene.ColumnCount() + COLUMN_GROUP - 1) / COLUMN_GROUP;
        Bind(recorder, world);
        recorder.Stamp();

        recorder.Dispatch(Entry::Predict, groups);
        recorder.Dispatch(Entry::Assemble, groups);
        recorder.Stamp();

        // 前処理: Jacobi は残差・更新の段の中・柱ごとの縦は別の段(内積は柱のグループで集める)
        const bool column = recorder.context->column;
        const bool page = recorder.context->page;
        const uint32_t pageGroups = ((world.scene.nx + 31) / 32) * world.scene.nz * ((world.scene.ny + 7) / 8);
        const uint32_t dotCount = page ? pageGroups : (column ? columnGroups : groups);
        BindDirections(recorder, world, 0);
        recorder.Dispatch(Entry::Residual, groups);
        if (column) {
            recorder.list->SetComputeRoot32BitConstant(recorder.context->layout.RootConstantIndex(),
                                                       recorder.context->columnSegment, REDUCE_MODE_CONSTANT);
            recorder.Dispatch(Entry::ColumnPre, columnGroups);
        }

        Reduce(recorder, 0, column ? columnGroups : groups);
        recorder.Stamp();

        for (uint32_t iteration = 0; iteration < recorder.context->iterations; ++iteration) {
            BindDirections(recorder, world, iteration);
            recorder.Dispatch(Entry::Direction, groups);
            Reduce(recorder, 1, groups);
            if (page)
                recorder.Dispatch(Entry::UpdatePage, pageGroups);
            else
                recorder.Dispatch(Entry::Update, groups);

            if (column && !page) {
                recorder.list->SetComputeRoot32BitConstant(recorder.context->layout.RootConstantIndex(),
                                                           recorder.context->columnSegment, REDUCE_MODE_CONSTANT);
                recorder.Dispatch(Entry::ColumnPre, columnGroups);
            }

            if (iteration + 1 < recorder.context->iterations)
                Reduce(recorder, 2, dotCount);
            else if (recorder.context->recordResidual)
                Reduce(recorder, 3, dotCount);
        }

        recorder.Stamp();

        recorder.Dispatch(Entry::Velocity, groups);
        recorder.Stamp();

        recorder.Dispatch(Entry::Outflow, groups);
        recorder.Dispatch(Entry::Apply, groups);
        recorder.Dispatch(Entry::Settle, columnGroups);
        recorder.Stamp();
    }

    bool InitWorld(Context& context, World& world, Solve solve) {
        const ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(context.device,
                                                                      std::as_bytes(std::span(world.scene.amounts)));
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!upload || list == nullptr)
            return false;

        list->CopyBufferRegion(world.amountNext.Get(), 0, upload.Get(), 0, world.scene.CellCount() * 4);
        if (!context.queue->ExecuteAndWait())
            return false;

        list = context.queue->Begin();
        if (list == nullptr)
            return false;

        Recorder recorder{.context = &context, .list = list, .solve = solve};
        Bind(recorder, world);
        recorder.Dispatch(Entry::Clear, world.CellGroups());
        recorder.Dispatch(Entry::Settle, (world.scene.ColumnCount() + COLUMN_GROUP - 1) / COLUMN_GROUP);
        recorder.Dispatch(Entry::Hydrostatic, world.CellGroups());

        return context.queue->ExecuteAndWait();
    }

    std::expected<std::vector<uint64_t>, std::string> RunTicks(Context& context, World& world, Solve solve,
                                                               uint32_t ticks, bool timing) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return std::unexpected("コマンドリストを始められない");

        Recorder recorder{.context = &context, .list = list, .solve = solve, .timing = timing};
        for (uint32_t tick = 0; tick < ticks; ++tick)
            RecordTick(recorder, world);

        if (timing)
            list->ResolveQueryData(context.queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, recorder.queries,
                                   context.timestampReadback.Get(), 0);
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("GPU での実行に失敗");

        std::vector<uint64_t> stamps(recorder.queries);
        if (timing && !gpu::ReadBuffer(context.timestampReadback.Get(), std::as_writable_bytes(std::span(stamps))))
            return std::unexpected("タイムスタンプを読み戻せない");

        return stamps;
    }

    // --- 読み戻し ---
    struct Snapshot {
        std::vector<uint32_t> amounts;
        std::vector<uint32_t> velocity;
        std::vector<uint64_t> pressure;
        uint32_t lost = 0;
        float dotStart = 0;  // 最後のティックの初めの r·z(LpReduce の記録)
        float dotEnd = 0;    // 最後のティックの解きの後の r·z(recordResidual の時だけ)
    };

    std::expected<Snapshot, std::string> ReadWorld(const Context& context, const World& world, bool everything) {
        const uint64_t cells = world.scene.CellCount();
        const ComPtr<ID3D12Resource> amountBack = gpu::CreateBuffer(context.device, cells * 4,
                                                                    gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> statsBack = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> scalarsBack = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::Readback);
        ComPtr<ID3D12Resource> velocityBack;
        ComPtr<ID3D12Resource> pressureBack;
        if (everything) {
            velocityBack = gpu::CreateBuffer(context.device, cells * 12, gpu::BufferKind::Readback);
            pressureBack = gpu::CreateBuffer(context.device, cells * 8, gpu::BufferKind::Readback);
        }

        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!amountBack || !statsBack || !scalarsBack || list == nullptr ||
            (everything && (!velocityBack || !pressureBack)))
            return std::unexpected("読み戻しを作れない");

        list->CopyBufferRegion(amountBack.Get(), 0, world.amount.Get(), 0, cells * 4);
        list->CopyBufferRegion(statsBack.Get(), 0, world.stats.Get(), 0, 256);
        list->CopyBufferRegion(scalarsBack.Get(), 0, world.scalars.Get(), 0, 256);
        if (everything) {
            list->CopyBufferRegion(velocityBack.Get(), 0, world.velocity.Get(), 0, cells * 12);
            list->CopyBufferRegion(pressureBack.Get(), 0, world.pressure.Get(), 0, cells * 8);
        }

        if (!context.queue->ExecuteAndWait())
            return std::unexpected("読み戻しに失敗");

        Snapshot snapshot;
        snapshot.amounts.resize(cells);
        uint32_t stats[64] = {};
        uint32_t scalars[64] = {};
        bool read = gpu::ReadBuffer(amountBack.Get(), std::as_writable_bytes(std::span(snapshot.amounts))) &&
                    gpu::ReadBuffer(statsBack.Get(), std::as_writable_bytes(std::span(stats))) &&
                    gpu::ReadBuffer(scalarsBack.Get(), std::as_writable_bytes(std::span(scalars)));
        if (everything) {
            snapshot.velocity.resize(cells * 3);
            snapshot.pressure.resize(cells);
            read = read && gpu::ReadBuffer(velocityBack.Get(), std::as_writable_bytes(std::span(snapshot.velocity))) &&
                   gpu::ReadBuffer(pressureBack.Get(), std::as_writable_bytes(std::span(snapshot.pressure)));
        }

        if (!read)
            return std::unexpected("読み戻せない");

        snapshot.lost = stats[0];
        snapshot.dotStart = std::bit_cast<float>(scalars[4]);
        snapshot.dotEnd = std::bit_cast<float>(scalars[5]);
        return snapshot;
    }

    uint64_t TotalAmount(const Snapshot& snapshot) {
        uint64_t total = snapshot.lost;
        for (const uint32_t amount : snapshot.amounts)
            total += amount & 0x7FFFFFFFu;

        return total;
    }

    std::vector<uint64_t> ColumnSums(const Scene& scene, const std::vector<uint32_t>& amounts) {
        std::vector<uint64_t> sums(scene.ColumnCount(), 0);
        for (uint32_t y = 0; y < scene.ny; ++y) {
            for (uint32_t z = 0; z < scene.nz; ++z) {
                for (uint32_t x = 0; x < scene.nx; ++x)
                    sums[x + scene.nx * z] += amounts[scene.Index(x, y, z)] & 0x7FFFFFFFu;
            }
        }

        return sums;
    }

    // 未知数(液体のセル)の数: シェーダーの IsUnknown と同じ決まり
    uint64_t LiquidCells(const Scene& scene, const std::vector<uint32_t>& amounts) {
        const std::vector<uint64_t> sums = ColumnSums(scene, amounts);
        uint64_t count = 0;
        for (uint32_t y = 0; y < scene.ny; ++y) {
            const float center = (static_cast<float>(y) + 0.5f) * static_cast<float>(scene.dx);
            for (uint32_t z = 0; z < scene.nz; ++z) {
                for (uint32_t x = 0; x < scene.nx; ++x) {
                    const float eta = static_cast<float>(sums[x + scene.nx * z]) *
                                      (static_cast<float>(scene.dx) / static_cast<float>(FULL));
                    count += (amounts[scene.Index(x, y, z)] != 0 && eta - center > 0.0f) ? 1 : 0;
                }
            }
        }

        return count;
    }

    // --- 確かめ ---
    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        Log(Channel::Gpu, condition ? Level::Info : Level::Error, "{} {}", condition ? "OK  " : "FAILED", text);
        if (!condition)
            ++failureCount;
    }

    double TheoryPeriod(double wavelength, double depth) {
        const double k = 2.0 * PI / wavelength;
        return 2.0 * PI / std::sqrt(GRAVITY * k * std::tanh(k * depth));
    }

    // 定在波(縦の断面・lip_tests.py の run_mode と同じ形)。柱の高さの列を CSV に書き、上向きの 0 交差から周期 ÷ 理論を出す
    std::expected<void, std::string> CheckStandingWave(Context& context, Solve solve, const fs::path& out) {
        constexpr double DX = 0.5;
        constexpr double WAVELENGTH = 8.0;
        constexpr double DEPTH = 2.25;
        constexpr double AMPLITUDE = 0.05;
        Scene scene{.nx = 16, .ny = 8, .nz = 1, .dx = DX, .frictionShift = 14};
        const double k = 2.0 * PI / WAVELENGTH;
        FillScene(scene, [&](double x, double) { return DEPTH + AMPLITUDE * std::cos(k * x); });

        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");

        const double period = TheoryPeriod(WAVELENGTH, DEPTH);
        const auto ticks = static_cast<uint32_t>(8.0 * period / TICK_SECONDS);
        const std::string label = solve == Solve::Float32 ? "float" : "int";
        std::ofstream csv(out / std::format("wave_{}.csv", label));
        double basisNorm = 0;
        for (uint32_t x = 0; x < scene.nx; ++x)
            basisNorm += std::pow(std::cos(k * (x + 0.5) * DX), 2);

        std::vector<double> modal;
        uint64_t startTotal = 0;
        bool conserved = true;
        for (uint32_t tick = 0; tick <= ticks; ++tick) {
            if (tick > 0) {
                if (auto run = RunTicks(context, *world, solve, 1, false); !run)
                    return std::unexpected(run.error());
            }

            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            const uint64_t total = TotalAmount(*snapshot);
            startTotal = tick == 0 ? total : startTotal;
            conserved = conserved && total == startTotal;

            const std::vector<uint64_t> sums = ColumnSums(scene, snapshot->amounts);
            double projection = 0;
            csv << tick;
            for (uint32_t x = 0; x < scene.nx; ++x) {
                const double eta = static_cast<double>(sums[x]) * DX / FULL;
                projection += (eta - DEPTH) * std::cos(k * (x + 0.5) * DX);
                csv << ',' << std::format("{:.7f}", eta);
            }

            csv << '\n';
            modal.push_back(projection / basisNorm);
        }

        std::vector<double> upCrossings;
        for (size_t index = 1; index < modal.size(); ++index) {
            if (modal[index - 1] < 0 && modal[index] >= 0)
                upCrossings.push_back(static_cast<double>(index - 1) +
                                      modal[index - 1] / (modal[index - 1] - modal[index]));
        }

        const double measured = upCrossings.size() >= 2 ? (upCrossings.back() - upCrossings.front()) /
                                                              static_cast<double>(upCrossings.size() - 1) * TICK_SECONDS
                                                        : 0.0;
        const double ratio = measured / period;
        Expect(conserved,
               std::format("{}: 定在波 {} ティックの液体の総量が毎ティックビット単位で同じ", SolveName(solve), ticks));
        Expect(
            std::abs(ratio - 1.0) < 0.1,
            std::format("{}: 定在波(0.5 m・深さ 2.25 m・λ 8 m)の周期 ÷ 理論 {:.3f}(±10 %)", SolveName(solve), ratio));
        return {};
    }

    // 池が静まる(pond.py settle と同じ: 16 m・左 2 m / 右 1 m・摩擦の段 7・30 秒)
    std::expected<void, std::string> CheckPond(Context& context, Solve solve, const fs::path& out) {
        Scene scene{.nx = 32, .ny = 8, .nz = 1, .dx = 0.5, .frictionShift = 7};
        FillScene(scene, [](double x, double) { return x < 8.0 ? 2.0 : 1.0; });

        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");

        auto first = ReadWorld(context, *world, false);
        if (!first)
            return std::unexpected(first.error());

        const uint64_t startTotal = TotalAmount(*first);
        const std::string label = solve == Solve::Float32 ? "float" : "int";
        std::ofstream csv(out / std::format("pond_{}.csv", label));
        bool conserved = true;
        std::vector<uint64_t> sums;
        // 初めの 1 秒は毎ティック、その後は毎秒(1 列目 = ティック)
        for (uint32_t tick = 1; tick <= 1800; tick += tick < 60 ? 1 : 60) {
            if (auto run = RunTicks(context, *world, solve, tick <= 60 ? 1 : 60, false); !run)
                return std::unexpected(run.error());

            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            conserved = conserved && TotalAmount(*snapshot) == startTotal;
            sums = ColumnSums(scene, snapshot->amounts);
            csv << tick;
            for (const uint64_t sum : sums)
                csv << ',' << std::format("{:.7f}", static_cast<double>(sum) * scene.dx / FULL);

            csv << '\n';
        }

        const auto [low, high] = rng::minmax_element(sums);
        double mean = 0;
        for (const uint64_t sum : sums)
            mean += static_cast<double>(sum) / static_cast<double>(sums.size());

        const double spread = static_cast<double>(*high - *low) / mean * 100.0;
        Expect(conserved, std::format("{}: 池の液体の総量が 30 秒の毎秒ビット単位で同じ", SolveName(solve)));
        Expect(spread < 2.0,
               std::format("{}: 池が静まる(30 秒後の柱の水の差 {:.3f} %・線 2 %)", SolveName(solve), spread));
        return {};
    }

    uint32_t deepLayers = 16;  // --layers(T-1454: 深い水柱の時間)

    Scene CostScene(uint32_t columns, bool shallow) {
        // 深い: 縦 16 層(8 m)に深さ 6.25 m(液体 12〜13 層)/ 浅い: 縦 6 層に深さ 2.25 m(4〜5 層)。3 次元の波で全体が動く
        // --layers n で深い方を縦 n 層・深さ n × 0.5 − 1.75 m に(T-1454)
        Scene scene{.nx = columns, .ny = shallow ? 6u : deepLayers, .nz = columns, .dx = 0.5, .frictionShift = 14};
        const double depth = shallow ? 2.25 : deepLayers * 0.5 - 1.75;
        const double k = 2.0 * PI / 8.0;
        FillScene(scene, [&](double x, double z) { return depth + 0.2 * std::cos(k * x) * std::cos(k * z); });
        return scene;
    }

    // 同じ場面を 2 回流してビット単位で同じか(量・面の速さ・P)・総量
    std::expected<void, std::string> CheckRepeat(Context& context, Solve solve) {
        Snapshot runs[2];
        for (Snapshot& run : runs) {
            auto world = CreateWorld(context, CostScene(32, false));
            if (!world)
                return std::unexpected(world.error());
            if (!InitWorld(context, *world, solve))
                return std::unexpected("初めの段に失敗");

            auto start = ReadWorld(context, *world, false);
            if (auto ticks = RunTicks(context, *world, solve, 120, false); !ticks)
                return std::unexpected(ticks.error());

            auto end = ReadWorld(context, *world, true);
            if (!start || !end)
                return std::unexpected("読み戻せない");

            Expect(TotalAmount(*start) == TotalAmount(*end),
                   std::format("{}: 3 次元の波(32×32×16)120 ティックの液体の総量がビット単位で同じ", SolveName(solve)));
            run = std::move(*end);
        }

        Expect(runs[0].amounts == runs[1].amounts && runs[0].velocity == runs[1].velocity &&
                   runs[0].pressure == runs[1].pressure,
               std::format("{}: 2 回流して量・面の速さ・P がビット単位で同じ", SolveName(solve)));
        return {};
    }

    // --- 深い水の収束(T-1454)---
    // 縦の断面の定在波(λ 16 m・0.5 m のセル)を縦 16〜64 セルの深さで、解きの回数と前処理を変えて流す。deep.py と同じ物差し:
    // 周期 ÷ 理論・1 周期で残る・射影の外(最後の 1 周期の水面の、波の形の外の揺れの RMS ÷ 振れ幅)。加えて解きの後の残差
    // √(r·z 後 ÷ r·z 前)の平均と最大(毎ティック)。
    struct DeepResult {
        double ratio = 0;
        double decay = 0;
        double others = 0;
        double residualMean = 0;
        double residualMax = 0;
        bool conserved = true;
    };

    std::expected<DeepResult, std::string> RunDeep(Context& context, Solve solve, uint32_t depthCells) {
        constexpr double DX = 0.5;
        constexpr double WAVELENGTH = 16.0;
        constexpr double AMPLITUDE = 0.05;
        const double depth = (static_cast<double>(depthCells) - 0.5) * DX;
        Scene scene{.nx = 32, .ny = depthCells + 4, .nz = 1, .dx = DX, .frictionShift = 14};
        const double k = 2.0 * PI / WAVELENGTH;
        FillScene(scene, [&](double x, double) { return depth + AMPLITUDE * std::cos(k * x); });

        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");

        const double period = TheoryPeriod(WAVELENGTH, depth);
        const auto ticks = static_cast<uint32_t>(8.0 * period / TICK_SECONDS);
        const auto lastPeriod = static_cast<uint32_t>(period / TICK_SECONDS);
        std::vector<double> basis(scene.nx);
        double basisNorm = 0;
        for (uint32_t x = 0; x < scene.nx; ++x) {
            basis[x] = std::cos(k * (x + 0.5) * DX);
            basisNorm += basis[x] * basis[x];
        }

        DeepResult result;
        std::vector<double> modal;
        double othersSum = 0;
        uint32_t othersCount = 0;
        double residualSum = 0;
        uint32_t residualCount = 0;
        uint64_t startTotal = 0;
        for (uint32_t tick = 0; tick <= ticks; ++tick) {
            if (tick > 0) {
                if (auto run = RunTicks(context, *world, solve, 1, false); !run)
                    return std::unexpected(run.error());
            }

            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            const uint64_t total = TotalAmount(*snapshot);
            startTotal = tick == 0 ? total : startTotal;
            result.conserved = result.conserved && total == startTotal;
            if (tick > 0 && snapshot->dotStart > 0) {
                const double residual = std::sqrt(std::max(0.0, static_cast<double>(snapshot->dotEnd)) /
                                                  static_cast<double>(snapshot->dotStart));
                residualSum += residual;
                result.residualMax = std::max(result.residualMax, residual);
                ++residualCount;
            }

            const std::vector<uint64_t> sums = ColumnSums(scene, snapshot->amounts);
            std::vector<double> eta(scene.nx);
            double projection = 0;
            for (uint32_t x = 0; x < scene.nx; ++x) {
                eta[x] = static_cast<double>(sums[x]) * DX / FULL - depth;
                projection += eta[x] * basis[x];
            }

            const double amplitude = projection / basisNorm;
            modal.push_back(amplitude);
            if (tick > 0 && tick + lastPeriod >= ticks) {
                double squares = 0;
                for (uint32_t x = 0; x < scene.nx; ++x)
                    squares += std::pow(eta[x] - amplitude * basis[x], 2);

                othersSum += squares / scene.nx;
                ++othersCount;
            }
        }

        std::vector<double> upCrossings;
        for (size_t index = 1; index < modal.size(); ++index) {
            if (modal[index - 1] < 0 && modal[index] >= 0)
                upCrossings.push_back(static_cast<double>(index - 1) +
                                      modal[index - 1] / (modal[index - 1] - modal[index]));
        }

        std::vector<double> peaks;
        for (size_t index = 1; index < upCrossings.size(); ++index) {
            double peak = 0;
            for (auto tick = static_cast<size_t>(upCrossings[index - 1]);
                 tick <= static_cast<size_t>(upCrossings[index]) && tick < modal.size(); ++tick)
                peak = std::max(peak, std::abs(modal[tick]));

            peaks.push_back(peak);
        }

        if (upCrossings.size() >= 2)
            result.ratio = (upCrossings.back() - upCrossings.front()) / static_cast<double>(upCrossings.size() - 1) *
                           TICK_SECONDS / period;
        if (peaks.size() >= 2)
            result.decay = std::pow(peaks.back() / peaks.front(), 1.0 / static_cast<double>(peaks.size() - 1));

        result.others = othersCount == 0 ? 0.0 : std::sqrt(othersSum / othersCount) / AMPLITUDE;
        result.residualMean = residualCount == 0 ? 0.0 : residualSum / residualCount;
        return result;
    }

    std::expected<void, std::string> RunDeepTable(Context& context, const std::vector<Solve>& solves) {
        Log(Channel::Gpu, Level::Info,
            "| 解きの数の形 | 縦のセル(深さ) | 前処理 | 解きの回数 | 周期 ÷ 理論 | 1 周期で残る | 射影の外 | 残差 平均 "
            "/ 最大 | 量 |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|---|---|");
        context.recordResidual = true;
        for (const Solve solve : solves) {
            for (const uint32_t depthCells : {16u, 32u, 64u}) {
                for (const uint32_t mode : {0u, 1u, 2u}) {
                    const bool column = mode != 0;
                    for (const uint32_t iterations : {4u, 8u, 16u, 64u}) {
                        if (solve == Solve::Int64 && (column || iterations == 4 || iterations == 64))
                            continue;
                        if (mode == 2 && iterations == 64)
                            continue;

                        context.column = column;
                        context.columnSegment = mode == 2 ? 8 : 0;
                        context.page = mode == 2;
                        context.iterations = iterations;
                        auto result = RunDeep(context, solve, depthCells);
                        if (!result)
                            return std::unexpected(result.error());

                        Log(Channel::Gpu, Level::Info,
                            "| {} | {}({:.2f} m)| {} | {} | {:.3f} | {:.3f} | {:.3f} | {:.2e} / {:.2e} | {} |",
                            SolveName(solve), depthCells, (depthCells - 0.5) * 0.5,
                            mode == 0 ? "Jacobi" : (mode == 1 ? "柱の縦" : "頁の縦 8"), iterations, result->ratio,
                            result->decay, result->others, result->residualMean, result->residualMax,
                            result->conserved ? "厳密" : "ずれ");
                        Expect(result->conserved, std::format("{}: 深い水 {} セル・{} 回の液体の総量が毎ティック同じ",
                                                              SolveName(solve), depthCells, iterations));
                    }
                }
            }
        }

        context.recordResidual = false;
        context.column = false;
        context.page = false;
        context.columnSegment = 0;
        return {};
    }

    // --- 測る ---
    double Median(std::vector<double> values) {
        rng::sort(values);
        return values.empty() ? 0.0 : values[values.size() / 2];
    }

    std::expected<void, std::string> Measure(Context& context, uint32_t columns, bool shallow, Solve solve) {
        constexpr uint32_t WARM_TICKS = 10;
        constexpr uint32_t MEASURED_TICKS = 30;
        auto world = CreateWorld(context, CostScene(columns, shallow));
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");
        if (auto warm = RunTicks(context, *world, solve, WARM_TICKS, false); !warm)
            return std::unexpected(warm.error());

        auto stamps = RunTicks(context, *world, solve, MEASURED_TICKS, true);
        if (!stamps)
            return std::unexpected(stamps.error());

        auto snapshot = ReadWorld(context, *world, false);
        if (!snapshot)
            return std::unexpected(snapshot.error());

        const uint32_t perTick = STAGES + 1;
        std::vector<double> tickTimes;
        std::vector<std::vector<double>> stageTimes(STAGES);
        for (uint32_t tick = 0; tick < MEASURED_TICKS; ++tick) {
            const uint64_t* tickStamps = stamps->data() + size_t{tick} * perTick;
            tickTimes.push_back(static_cast<double>(tickStamps[STAGES] - tickStamps[0]) / context.ticksPerMillisecond);
            for (uint32_t stage = 0; stage < STAGES; ++stage)
                stageTimes[stage].push_back(static_cast<double>(tickStamps[stage + 1] - tickStamps[stage]) /
                                            context.ticksPerMillisecond);
        }

        const Scene& scene = world->scene;
        const double tickMs = Median(tickTimes);
        const double liquid = static_cast<double>(LiquidCells(scene, snapshot->amounts));
        std::string breakdown;
        for (uint32_t stage = 0; stage < STAGES; ++stage)
            breakdown += std::format("{}{} {:.3f}", stage == 0 ? "" : " / ", STAGE_NAMES[stage],
                                     Median(stageTimes[stage]));

        Log(Channel::Gpu, Level::Info,
            "| {}{} | {} | {}×{}×{} | {:.1f} 万 | {:.1f} 万 | {} | {:.3f} | **{:.2f}** | {} |", SolveName(solve),
            context.page ? "・頁の縦 8 の前処理" : (context.column ? "・柱の縦の前処理" : ""), shallow ? "浅い" : "深い", scene.nx, scene.ny, scene.nz,
            static_cast<double>(scene.CellCount()) / 1.0e4, liquid / 1.0e4, context.iterations, tickMs,
            tickMs * 1.0e6 / liquid, breakdown);
        return {};
    }

    struct BenchArguments {
        std::vector<uint32_t> sizes = {40, 56, 80, 128, 176};
        fs::path out = "t1453_out";
        uint32_t iterations = 8;
        bool skipCheck = false;
        bool checkOnly = false;
        bool skipInt = false;
        bool deep = false;    // 深い水の収束の表(T-1454)だけ
        bool column = false;  // 時間の測りを柱の縦の前処理で
        bool page = false;    // 時間の測りを頁の縦 8 の前処理で(更新の段の中)
    };

    BenchArguments TakeBenchArguments(std::vector<char*>& arguments) {
        BenchArguments bench;
        for (size_t index = 1; index < arguments.size();) {
            const std::string_view name = arguments[index];
            size_t used = 0;
            if (name == "--out" && index + 1 < arguments.size()) {
                bench.out = arguments[index + 1];
                used = 2;
            } else if (name == "--iters" && index + 1 < arguments.size()) {
                bench.iterations = std::clamp<uint32_t>((uint32_t)std::stoul(arguments[index + 1]), 1, 64);
                used = 2;
            } else if (name == "--sizes") {
                bench.sizes.clear();
                used = 1;
                while (index + used < arguments.size() &&
                       std::isdigit(static_cast<unsigned char>(arguments[index + used][0]))) {
                    bench.sizes.push_back(std::clamp<uint32_t>((uint32_t)std::stoul(arguments[index + used]), 4, 400));
                    ++used;
                }
            } else if (name == "--layers" && index + 1 < arguments.size()) {
                deepLayers = std::clamp<uint32_t>((uint32_t)std::stoul(arguments[index + 1]), 8, 128);
                used = 2;
            } else if (name == "--page") {
                bench.page = true;
                used = 1;
            } else if (name == "--deep" || name == "--column") {
                (name == "--deep" ? bench.deep : bench.column) = true;
                used = 1;
            } else if (name == "--skip-check" || name == "--check-only" || name == "--skip-int") {
                (name == "--skip-check" ? bench.skipCheck
                                        : (name == "--check-only" ? bench.checkOnly : bench.skipInt)) = true;
                used = 1;
            }

            if (used == 0) {
                ++index;
                continue;
            }

            arguments.erase(arguments.begin() + (std::ptrdiff_t)index,
                            arguments.begin() + (std::ptrdiff_t)(index + used));
        }

        return bench;
    }

    std::expected<void, std::string> RunAll(Context& context, const BenchArguments& bench) {
        std::error_code error;
        fs::create_directories(bench.out, error);
        std::vector<Solve> solves = {Solve::Float32};
        if (!bench.skipInt)
            solves.push_back(Solve::Int64);

        if (bench.deep)
            return RunDeepTable(context, solves);

        if (!bench.skipCheck) {
            for (const Solve solve : solves) {
                if (auto wave = CheckStandingWave(context, solve, bench.out); !wave)
                    return wave;
                if (auto pond = CheckPond(context, solve, bench.out); !pond)
                    return pond;
                if (auto repeat = CheckRepeat(context, solve); !repeat)
                    return repeat;
            }
        }

        if (bench.checkOnly)
            return {};

        Log(Channel::Gpu, Level::Info,
            "| 解きの数の形 | 水 | 格子 | セル | 液体のセル | 解きの回数 | ms/ティック(中央値) | ns/液体のセル | "
            "段ごとの "
            "ms |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|---|---|");
        for (const Solve solve : solves) {
            for (const uint32_t size : bench.sizes) {
                if (auto measured = Measure(context, size, false, solve); !measured)
                    return measured;
            }
        }

        for (const uint32_t size : bench.sizes) {
            if (auto measured = Measure(context, size, true, Solve::Float32); !measured)
                return measured;
        }

        return {};
    }

    int Run(std::vector<char*> arguments) {
        const BenchArguments bench = TakeBenchArguments(arguments);
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_liquid_pressure_bench [--warp] [--queue direct|compute] [--out <フォルダ>] [--iters n] "
                "[--sizes n...] [--skip-check] [--check-only] [--skip-int] [--deep] [--column]");
            return 2;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pressure_bench: {}", device.error());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), options->queueType);
        if (!queue)
            return 1;

        auto context = CreateContext(device->Get(), *queue);
        if (!context) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pressure_bench: {}", context.error());
            return 1;
        }

        context->iterations = bench.iterations;
        context->column = bench.column || bench.page;
        context->page = bench.page;
        context->columnSegment = bench.page ? 8 : 0;
        if (auto all = RunAll(*context, bench); !all) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pressure_bench: {}", all.error());
            return 1;
        }

        if (failureCount != 0)
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pressure_bench: 確かめ {} 件が合わない", failureCount);

        return failureCount == 0 ? 0 : 1;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
