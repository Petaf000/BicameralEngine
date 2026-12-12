// gpu_cell_same_pass_bench.cpp — C-3(T-1519・design-cells §2.2・§2.3・§7): 温度・気体・液体を GPU の同じパスにまとめた時と
// 別々の時の 1 ティックの時間・パスの数・固定費を測り、2 つの形の結果がビット単位で同じことを確かめる(捨てる試作。ctest に入れない)。
// シェーダーは shaders/bench/cell_same_pass.hlsl(気体と温度 + まとめた入口)と shaders/sim/liquid_pressure.hlsl(液体の本物のパス)。
//
// 形:
//   別々:     気体の面 → 上限 → 当てる(入れ替え)→ 液体の Height … 解き … Velocity → Outflow → Apply → Settle(入れ替え)
//   まとめた: 液体の Height … 解き → 面(液体の L4 + 気体の面)→ 上限(液体の ③ + 気体)→ 当てる(気体と伝導 + 液体の ④)
//             → Settle(入れ替え 1 回)
// 場面: 箱(ページ X × 4 × Z)の中で、堤を抜いた水(左が深い)・壁の柱・水の上の空気・熱い煙の玉。外周は閉じている。
// 確かめ(合わなければ終了コード 1): 2 つの形のページがビット単位で同じ / 液体の総量・煙の総量が同じ(落ちた包み 0)/
// まとめた形を 2 回でビット単位で同じ / 水と煙と熱が動いた。
// 走らせ方: job.py run -Preset release -Exe gpu_cell_same_pass_bench [-- --ticks 120] [--sides 1,11,22]
// 眠る段(T-1535 3 本目・4 本目): 既定は眠る段と起きる段のコードを回し(LQ_FLAG_SLEEP・Sleep・Wake のパス)、全部のページを CP_WAKE_FORCED で起こしたままにする
// (何も眠らない場面の費用)。`--no-sleep` は眠る段を切る(比べ)。
// --lists(T-1547 (b)): まとめた形を、窓のループと同じく枠 4 つのリストで待たずに投げ、1 本に 1 ティックと 2 ティックで
// 1 ティックあたりの GPU の幅(リストの間の空きを含む)・リストの中・記録の CPU・壁時計を比べる([--rounds 7] [--warm 3])。
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <expected>
#include <format>
#include <string>
#include <vector>

#include "common/cell_page_store.hlsli"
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

    // --- シェーダーの定数(liquid_pressure.hlsli・cell_same_pass.hlsl と同じ)---
    constexpr uint32_t PAGE_BYTES = 24576;
    constexpr uint32_t PAGE_CELLS = 512;
    constexpr uint32_t PLANE_A = 0;
    constexpr uint32_t PLANE_B = 4096;
    constexpr uint32_t PLANE_C = 12288;
    constexpr uint32_t FULL = 60000;
    constexpr uint32_t WALL_ID = 1;
    constexpr uint32_t LIQUID_ID = 3;
    constexpr uint32_t SMOKE_ID = 6;
    constexpr uint32_t COLUMN_GROUP = 64;
    constexpr uint32_t UAV_COUNT = 24;
    constexpr uint32_t DISPATCH_ARGS_BYTES = 12;  // 間接の Dispatch の引数(x・y・z)
    constexpr uint64_t BORDER_ARGS_OFFSET = 16;   // listArgs の境の引数(liquid_pressure.hlsli。T-1535 2 本目)
    constexpr uint64_t ALL_ARGS_OFFSET = 32;      // listArgs の起きた全部の一覧の引数(T-1535 3 本目)
    constexpr uint64_t DEPOSIT_ARGS_OFFSET = 48;  // listArgs の起こすページの引数(WakeList が書く。T-1535 4 本目)
    constexpr uint32_t FLAG_SLEEP = 64;           // 眠る段(liquid_pressure.hlsli の LQ_FLAG_SLEEP)
    constexpr uint32_t SIDE_WORDS_PER_PAGE = cell_page::CP_SIDE_WORDS;  // ページの見出し + 密な並び(T-1535)
    constexpr uint32_t LEVEL_HEADER = 4;  // pageOf の頭(レベルごとの表の始まり。liquid_pressure.hlsli の LQ_LEVELS)
    constexpr uint32_t NO_LEVEL = 0xFFFFFFFFu;
    constexpr uint32_t
        ROOT_CONSTANTS = 13;  // 最後 = ティックの番号(液体の時間幅の窓。T-1622。この bench は時間幅の段を回さない = 0)
    constexpr uint32_t REDUCE_MODE_CONSTANT = 7;
    constexpr uint32_t RUN_COLUMNS = 64;
    constexpr uint32_t ITERATIONS = 8;
    constexpr uint32_t MAX_QUERIES = 4096;
    constexpr float WET_DEPTH_METERS = 0.001f;
    constexpr double CELL_METERS = 0.5;
    constexpr uint32_t FRICTION_SHIFT = 14;

    constexpr uint16_t AIR_TEMPERATURE = 4688;    // 293 K(1/16 K)
    constexpr uint16_t WATER_TEMPERATURE = 4608;  // 288 K
    constexpr uint16_t SMOKE_TEMPERATURE = 6400;  // 400 K

    // 液体の本物のパス(liquid_pages_*)。境のコードを持つパスは 内側(*Interior)と 境(*Border)の 2 つの版を並べる
    // (Split が分けた一覧を間接の Dispatch で回す。T-1535 2 本目・ADR-0613)
    enum class Liquid : uint8_t {
        Split,
        Capture,
        Height,
        Resolve,
        PredictInterior,
        PredictBorder,
        AssembleInterior,
        AssembleBorder,
        Residual,
        Direction,
        Update,
        Reduce,
        VelocityInterior,
        VelocityBorder,
        Outflow,
        ApplyInterior,
        ApplyBorder,
        Settle,
        Quiet,
        Sleep,
        WakeList,
        Wake,
        Count
    };

    constexpr const char* LIQUID_NAMES[] = {"split",
                                            "capture",
                                            "height",
                                            "resolve",
                                            "predict_interior",
                                            "predict_border",
                                            "assemble_interior",
                                            "assemble_border",
                                            "residual",
                                            "direction",
                                            "update",
                                            "reduce",
                                            "velocity_interior",
                                            "velocity_border",
                                            "outflow",
                                            "apply_interior",
                                            "apply_border",
                                            "settle",
                                            "quiet",
                                            "sleep",
                                            "wake_list",
                                            "wake"};

    // cell_same_pass の入口(液体の ② ④ を含む Face・Apply は内側と境の 2 つの版)
    enum class Same : uint8_t {
        GasFace,
        GasLimit,
        GasApply,
        FaceInterior,
        FaceBorder,
        Limit,
        ApplyInterior,
        ApplyBorder,
        Settle,
        Count
    };

    constexpr const char* SAME_NAMES[] = {"gas_face", "gas_limit",      "gas_apply",    "face_interior", "face_border",
                                          "limit",    "apply_interior", "apply_border", "settle"};

    enum class Mode : uint8_t { Separate, Merged };

    const char* ModeName(Mode mode) {
        return mode == Mode::Separate ? "別々" : "まとめた";
    }

    // --- 場面 ---
    struct Scene {
        uint32_t pagesX = 2;
        uint32_t pagesY = 4;
        uint32_t pagesZ = 2;

        [[nodiscard]] uint32_t X() const { return pagesX * 8; }
        [[nodiscard]] uint32_t Y() const { return pagesY * 8; }
        [[nodiscard]] uint32_t Z() const { return pagesZ * 8; }
        [[nodiscard]] uint32_t PageCount() const { return pagesX * pagesY * pagesZ; }
        [[nodiscard]] uint64_t CellCount() const { return uint64_t{PageCount()} * PAGE_CELLS; }
        [[nodiscard]] uint32_t ColumnCount() const { return X() * Z(); }
        // ページの位置 → プールの番号(わざと逆順。gpu_liquid_pages_test と同じ)
        [[nodiscard]] uint32_t SlotOf(uint32_t coord) const { return PageCount() - 1 - coord; }
        [[nodiscard]] uint64_t Address(uint32_t x, uint32_t y, uint32_t z, uint32_t plane, uint32_t stride) const {
            const uint32_t coord = (x / 8) + pagesX * ((z / 8) + pagesZ * (y / 8));
            const uint32_t local = ((z % 8) * 8 + (y % 8)) * 8 + (x % 8);
            return uint64_t{SlotOf(coord)} * PAGE_BYTES + plane + uint64_t{local} * stride;
        }
    };

    struct InitCell {
        bool wall = false;
        uint32_t liquid = 0;
        uint32_t smoke = 0;
        uint16_t temperature = AIR_TEMPERATURE;
    };

    InitCell SceneCell(const Scene& scene, uint32_t x, uint32_t y, uint32_t z) {
        InitCell cell;
        const uint32_t pillarX = scene.X() / 2;
        const uint32_t pillarZ = scene.Z() / 4;
        if (scene.X() >= 16 && x + 1 >= pillarX && x <= pillarX && z >= pillarZ && z <= pillarZ + 1) {
            cell.wall = true;
            return cell;
        }

        // 堤を抜いた水: 左の半分は高さの 0.6、右は 0.3
        const double height = (x < scene.X() / 2 ? 0.6 : 0.3) * scene.Y() * CELL_METERS;
        const double fill = std::clamp((height - y * CELL_METERS) / CELL_METERS, 0.0, 1.0);
        cell.liquid = static_cast<uint32_t>(std::lround(fill * FULL));
        if (cell.liquid != 0)
            cell.temperature = WATER_TEMPERATURE;

        // 熱い煙の玉(水の上の空気の中。水の入った所は空きの分だけ)
        const double dx = x + 0.5 - scene.X() * 0.75;
        const double dy = y + 0.5 - scene.Y() * 0.6;
        const double dz = z + 0.5 - scene.Z() * 0.5;
        const double radius = std::max(1.5, scene.Y() / 6.0);
        if (dx * dx + dy * dy + dz * dz < radius * radius && cell.liquid < FULL) {
            cell.smoke = (FULL - cell.liquid) / 2;
            cell.temperature = SMOKE_TEMPERATURE;
        }

        return cell;
    }

    template <typename T>
    void StoreAt(std::vector<std::byte>& bytes, uint64_t offset, T value) {
        std::memcpy(&bytes[offset], &value, sizeof(T));
    }

    template <typename T>
    T LoadAt(const std::vector<std::byte>& bytes, uint64_t offset) {
        T value{};
        std::memcpy(&value, &bytes[offset], sizeof(T));
        return value;
    }

    void StoreCell(std::vector<std::byte>& pages, const Scene& scene, uint32_t x, uint32_t y, uint32_t z,
                   const InitCell& cell) {
        StoreAt<uint16_t>(pages, scene.Address(x, y, z, PLANE_C, 8), cell.temperature);
        if (cell.wall) {
            StoreAt<uint8_t>(pages, scene.Address(x, y, z, PLANE_A, 8), static_cast<uint8_t>(WALL_ID));
            StoreAt<uint16_t>(pages, scene.Address(x, y, z, PLANE_B, 16), static_cast<uint16_t>(FULL));
            return;
        }

        // 枠は ID の昇順(液体 3 → 煙 6)
        uint32_t slot = 0;
        if (cell.liquid != 0) {
            StoreAt<uint8_t>(pages, scene.Address(x, y, z, PLANE_A, 8) + slot, static_cast<uint8_t>(LIQUID_ID));
            StoreAt<uint16_t>(pages, scene.Address(x, y, z, PLANE_B, 16) + uint64_t{slot} * 2,
                              static_cast<uint16_t>(cell.liquid));
            ++slot;
        }

        if (cell.smoke != 0) {
            StoreAt<uint8_t>(pages, scene.Address(x, y, z, PLANE_A, 8) + slot, static_cast<uint8_t>(SMOKE_ID));
            StoreAt<uint16_t>(pages, scene.Address(x, y, z, PLANE_B, 16) + uint64_t{slot} * 2,
                              static_cast<uint16_t>(cell.smoke));
        }
    }

    std::vector<std::byte> BuildPages(const Scene& scene) {
        std::vector<std::byte> pages(uint64_t{scene.PageCount()} * PAGE_BYTES, std::byte{0});
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x)
                    StoreCell(pages, scene, x, y, z, SceneCell(scene, x, y, z));
            }
        }

        return pages;
    }

    // --- GPU の器 ---
    struct Context {
        ID3D12Device5* device = nullptr;
        gpu::ImmediateQueue* queue = nullptr;
        ComPtr<ID3D12RootSignature> rootSignature;
        gpu::RootSignatureLayout layout;
        std::vector<ComPtr<ID3D12PipelineState>> liquid;
        std::vector<ComPtr<ID3D12PipelineState>> same;
        ComPtr<ID3D12CommandSignature> dispatchSignature;  // 内側・境の間接の Dispatch(T-1535 2 本目)
        // 比べ(--unsplit): 内側の版を全部のページで直接 Dispatch(この場面は全部が起きているので正しい。Split は一覧を書くので回す)。
        // 間接の Dispatch と状態の移しの費用だけを測る
        bool unsplit = false;
        bool sleep = true;  // 眠る段のコードを回す(全部を起こしたまま。--no-sleep で切る)
        ComPtr<ID3D12QueryHeap> queryHeap;
        ComPtr<ID3D12Resource> timestampReadback;
        double ticksPerMillisecond = 0;
    };

    std::expected<ComPtr<ID3D12PipelineState>, std::string> LoadPipeline(Context& context, const std::string& name) {
        const auto bytecode = gpu::LoadShader(name);
        if (!bytecode)
            return std::unexpected(bytecode.error());

        auto pipeline = gpu::CreateComputePipeline(context.device, context.rootSignature.Get(), *bytecode);
        if (!pipeline)
            return std::unexpected("パイプラインを作れない: " + name);

        return pipeline;
    }

    std::expected<Context, std::string> CreateContext(ID3D12Device5* device, gpu::ImmediateQueue& queue) {
        Context context{.device = device, .queue = &queue};
        context.layout = {.uavCount = UAV_COUNT, .rootConstantCount = ROOT_CONSTANTS};
        context.rootSignature = gpu::CreateRootSignature(device, context.layout);
        if (!context.rootSignature)
            return std::unexpected("ルート署名を作れない");

        for (const char* entry : LIQUID_NAMES) {
            auto pipeline = LoadPipeline(context, std::string("sim/liquid_pages_") + entry + ".cso");
            if (!pipeline)
                return std::unexpected(pipeline.error());

            context.liquid.push_back(*pipeline);
        }

        for (const char* entry : SAME_NAMES) {
            auto pipeline = LoadPipeline(context, std::string("bench/cell_same_pass_") + entry + ".cso");
            if (!pipeline)
                return std::unexpected(pipeline.error());

            context.same.push_back(*pipeline);
        }

        const D3D12_INDIRECT_ARGUMENT_DESC argument{.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
        const D3D12_COMMAND_SIGNATURE_DESC signature{
            .ByteStride = DISPATCH_ARGS_BYTES, .NumArgumentDescs = 1, .pArgumentDescs = &argument, .NodeMask = 0};
        if (FAILED(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&context.dispatchSignature))))
            return std::unexpected("間接の Dispatch の署名を作れない");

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

    // u0 〜 u22 の並び(liquid_pressure.hlsli の u0 〜 u20 + 気体の上限 u21・気体の状態 u22)
    enum Buffer : uint32_t {
        PagesA,
        PagesB,
        PageOf,
        AwakeList,
        EtaRun,
        Velocity,
        Coefficients,
        Pressure,
        Residual,
        DirectionA,
        DirectionB,
        Preconditioned,
        Product,
        Partials,
        Scalars,
        OutflowTotal,
        AmountNext,
        Stats,
        RunTops,
        PageStore,  // 器の疎なフィールドの置き場の束(液体の u19。T-1544。レベルが 1 つの輪では読まない)
        PageSide,   // ページの見出しと密な並び(液体の u20。T-1535。全部 0 = 全部起きている)
        ListArgs,   // 内側・境・起きた全部の間接の Dispatch の引数(液体の u21。T-1535 2 本目・3 本目)
        GasLimits,
        GasState,
        BufferCount
    };

    struct World {
        Scene scene;
        uint32_t readIndex = 0;
        ComPtr<ID3D12Resource> buffers[BufferCount];
    };

    bool Upload(Context& context, ID3D12Resource* target, std::span<const std::byte> bytes, uint64_t offset = 0) {
        const ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(context.device, bytes);
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!upload || list == nullptr)
            return false;

        list->CopyBufferRegion(target, offset, upload.Get(), 0, bytes.size());
        return context.queue->ExecuteAndWait();
    }

    std::array<uint64_t, BufferCount> BufferSizes(const Scene& scene) {
        const uint64_t cells = scene.CellCount();
        const uint64_t pages = scene.PageCount();
        return {pages * PAGE_BYTES,
                pages * PAGE_BYTES,
                (pages + LEVEL_HEADER) * 4,
                pages * 4 *
                    4,  // 起きた全部の一覧 + 内側・境 + 器の液体のページ + 預かりを配るページ(T-1535 3 本目・4 本目)
                cells * 4,
                cells * 12,
                cells * 16,
                cells * 8,
                cells * 8,
                cells * 8,
                cells * 8,
                cells * 8,
                cells * 8,
                pages * 8,
                256,
                cells * 4,
                cells * 4,
                256,
                pages * RUN_COLUMNS * 2 * 4,
                256,
                pages * SIDE_WORDS_PER_PAGE * 4,
                256,
                cells * 4,
                256};
    }

    std::expected<World, std::string> CreateWorld(Context& context, const Scene& scene) {
        World world{.scene = scene};
        const auto sizes = BufferSizes(scene);
        for (uint32_t index = 0; index < BufferCount; ++index) {
            world.buffers[index] = gpu::CreateBuffer(context.device, std::max<uint64_t>(sizes[index], 256),
                                                     gpu::BufferKind::UnorderedAccess);
            if (!world.buffers[index])
                return std::unexpected("世界のバッファを作れない");
        }

        const std::vector<std::byte> pages = BuildPages(scene);
        // ページの表の頭(T-1536): レベル 0 の表の始まり = LEVEL_HEADER・ほかのレベルは無い
        std::vector<uint32_t> pageOf(LEVEL_HEADER + scene.PageCount(), NO_LEVEL);
        std::vector<uint32_t> awake(scene.PageCount());
        pageOf[0] = LEVEL_HEADER;
        for (uint32_t coord = 0; coord < scene.PageCount(); ++coord) {
            pageOf[LEVEL_HEADER + coord] = scene.SlotOf(coord);
            awake[coord] = coord;
        }

        // 全部起きている・眠る段を回しても起こしたまま(CP_WAKE_FORCED。T-1535 3 本目)
        std::vector<uint32_t> side(uint64_t{scene.PageCount()} * SIDE_WORDS_PER_PAGE, 0);
        for (uint32_t slot = 0; slot < scene.PageCount(); ++slot)
            side[cell_page::CpSideWord(slot, cell_page::CP_H_WAKE)] = cell_page::CP_WAKE_FORCED;

        // 器の液体のページ(Split が起きたページを集める)
        const uint64_t residentOffset = uint64_t{scene.PageCount()} * 2 * 4;
        if (!Upload(context, world.buffers[PagesA].Get(), pages) ||
            !Upload(context, world.buffers[PagesB].Get(), pages) ||
            !Upload(context, world.buffers[PageOf].Get(), std::as_bytes(std::span(pageOf))) ||
            !Upload(context, world.buffers[AwakeList].Get(), std::as_bytes(std::span(awake)), residentOffset) ||
            !Upload(context, world.buffers[PageSide].Get(), std::as_bytes(std::span(side))))
            return std::unexpected("初めの量を送れない");

        return world;
    }

    // --- 記録 ---
    struct Recorder {
        const Context* context = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        uint32_t queries = 0;
        uint32_t dispatches = 0;
        uint32_t pages = 0;  // 全部の一覧のページの数(--unsplit の直接の Dispatch)
        bool timing = false;

        void Stamp() {
            if (timing && queries < MAX_QUERIES)
                list->EndQuery(context->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queries++);
        }

        void Run(ID3D12PipelineState* pipeline, uint32_t groups) {
            list->SetPipelineState(pipeline);
            list->Dispatch(groups, 1, 1);

            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
            ++dispatches;
        }

        void Run(Liquid entry, uint32_t groups) { Run(context->liquid[static_cast<uint32_t>(entry)].Get(), groups); }

        // 起きた全部の一覧を Split が書いた引数で回す(T-1535 3 本目。--unsplit は直接)
        // 起きたページを整える・預かりを配る(T-1535 4 本目。WakeList が書いた数 = 何も眠らなければ 0 グループ)
        void RunDeposits(ID3D12Resource* listArgs) {
            list->SetPipelineState(context->liquid[static_cast<uint32_t>(Liquid::Wake)].Get());
            list->ExecuteIndirect(context->dispatchSignature.Get(), 1, listArgs, DEPOSIT_ARGS_OFFSET, nullptr, 0);

            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
            ++dispatches;
        }

        void RunAll(Liquid entry, ID3D12Resource* listArgs) {
            if (context->unsplit) {
                Run(entry, pages);
                return;
            }

            list->SetPipelineState(context->liquid[static_cast<uint32_t>(entry)].Get());
            list->ExecuteIndirect(context->dispatchSignature.Get(), 1, listArgs, ALL_ARGS_OFFSET, nullptr, 0);

            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
            ++dispatches;
        }
        void Run(Same entry, uint32_t groups) { Run(context->same[static_cast<uint32_t>(entry)].Get(), groups); }

        // 内側の版と境の版を Split が書いた引数で回す。同じパスの 2 つの半分なので間にバリアは要らない
        void Split(ID3D12PipelineState* interior, ID3D12PipelineState* border, ID3D12Resource* listArgs) {
            if (context->unsplit) {
                Run(interior, pages);
                return;
            }

            list->SetPipelineState(interior);
            list->ExecuteIndirect(context->dispatchSignature.Get(), 1, listArgs, 0, nullptr, 0);
            list->SetPipelineState(border);
            list->ExecuteIndirect(context->dispatchSignature.Get(), 1, listArgs, BORDER_ARGS_OFFSET, nullptr, 0);

            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
            dispatches += 2;
        }

        void Split(Liquid interior, ID3D12Resource* listArgs) {
            const auto index = static_cast<uint32_t>(interior);
            Split(context->liquid[index].Get(), context->liquid[index + 1].Get(), listArgs);
        }

        void Split(Same interior, ID3D12Resource* listArgs) {
            const auto index = static_cast<uint32_t>(interior);
            Split(context->same[index].Get(), context->same[index + 1].Get(), listArgs);
        }

        void Constant(uint32_t value, uint32_t index) {
            list->SetComputeRoot32BitConstant(context->layout.RootConstantIndex(), value, index);
        }
    };

    void Bind(const Recorder& recorder, const World& world) {
        ID3D12GraphicsCommandList* list = recorder.list;
        list->SetComputeRootSignature(recorder.context->rootSignature.Get());
        for (uint32_t slot = 0; slot < UAV_COUNT; ++slot) {
            uint32_t buffer = slot;
            if (slot == PagesA)
                buffer = world.readIndex == 0 ? PagesA : PagesB;
            else if (slot == PagesB)
                buffer = world.readIndex == 0 ? PagesB : PagesA;
            list->SetComputeRootUnorderedAccessView(slot, world.buffers[buffer]->GetGPUVirtualAddress());
        }

        const Scene& scene = world.scene;
        const float damp = static_cast<float>(1.0 - std::ldexp(1.0, -static_cast<int>(FRICTION_SHIFT)));
        const uint32_t constants[ROOT_CONSTANTS] = {scene.pagesX,
                                                    scene.pagesY,
                                                    scene.pagesZ,
                                                    scene.PageCount(),
                                                    std::bit_cast<uint32_t>(static_cast<float>(CELL_METERS)),
                                                    std::bit_cast<uint32_t>(damp),
                                                    std::bit_cast<uint32_t>(WET_DEPTH_METERS),
                                                    0,
                                                    scene.PageCount(),
                                                    LIQUID_ID,
                                                    WALL_ID,
                                                    recorder.context->sleep ? FLAG_SLEEP : 0,
                                                    0};
        list->SetComputeRoot32BitConstants(recorder.context->layout.RootConstantIndex(), ROOT_CONSTANTS, constants, 0);
    }

    void BindDirections(const Recorder& recorder, const World& world, uint32_t iteration) {
        const bool even = iteration % 2 == 0;
        recorder.list->SetComputeRootUnorderedAccessView(
            DirectionA, world.buffers[even ? DirectionA : DirectionB]->GetGPUVirtualAddress());
        recorder.list->SetComputeRootUnorderedAccessView(
            DirectionB, world.buffers[even ? DirectionB : DirectionA]->GetGPUVirtualAddress());
    }

    uint32_t ColumnGroups(const Scene& scene) {
        return (scene.ColumnCount() + COLUMN_GROUP - 1) / COLUMN_GROUP;
    }

    // 一覧の引数を間接の引数の状態へ / UAV へ(Split が書く間だけ UAV)
    void TransitionArgs(const Recorder& recorder, const World& world, bool toIndirect) {
        if (recorder.context->unsplit)
            return;

        const D3D12_RESOURCE_STATES uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const D3D12_RESOURCE_STATES indirect = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        const D3D12_RESOURCE_BARRIER barrier = gpu::Transition(
            world.buffers[ListArgs].Get(), toIndirect ? uav : indirect, toIndirect ? indirect : uav);
        recorder.list->ResourceBarrier(1, &barrier);
    }

    void Reduce(Recorder& recorder, uint32_t mode) {
        recorder.Constant(mode, REDUCE_MODE_CONSTANT);
        recorder.Run(Liquid::Reduce, 1);
    }

    // 液体の Height … 解き(gpu_liquid_pages_test の RecordTick と同じ並び)
    void RecordLiquidSolve(Recorder& recorder, const World& world) {
        ID3D12Resource* listArgs = world.buffers[ListArgs].Get();
        // 器の一覧から起きたページを集めて内側と境に分ける(T-1535 2 本目・3 本目。引数を UAV へ戻すのは ④ の後 = RecordTick)
        if (recorder.context->sleep) {
            // 要求のあるページを起こす・預かりを配る(T-1535 4 本目。全部が起きているので 0 グループ)
            recorder.Run(Liquid::WakeList, 1);
            TransitionArgs(recorder, world, true);
            recorder.RunDeposits(listArgs);
            TransitionArgs(recorder, world, false);
        }

        recorder.Run(Liquid::Split, 1);
        TransitionArgs(recorder, world, true);

        recorder.RunAll(Liquid::Height, listArgs);
        recorder.RunAll(Liquid::Resolve, listArgs);
        recorder.Split(Liquid::PredictInterior, listArgs);
        recorder.Split(Liquid::AssembleInterior, listArgs);
        BindDirections(recorder, world, 0);
        recorder.RunAll(Liquid::Residual, listArgs);
        Reduce(recorder, 0);

        for (uint32_t iteration = 0; iteration < ITERATIONS; ++iteration) {
            BindDirections(recorder, world, iteration);
            recorder.RunAll(Liquid::Direction, listArgs);
            Reduce(recorder, 1);
            recorder.RunAll(Liquid::Update, listArgs);
            if (iteration + 1 < ITERATIONS)
                Reduce(recorder, 2);
        }
    }

    // 時刻: [0] 初め [1] 気体のパスの後(まとめた形は [0] と同じ所)[2] 解きの後 [3] 終わり
    constexpr uint32_t STAMPS = 4;

    void RecordTick(Recorder& recorder, World& world, Mode mode) {
        const uint32_t groups = world.scene.PageCount();
        recorder.pages = groups;
        Bind(recorder, world);
        recorder.Stamp();
        if (mode == Mode::Separate) {
            recorder.Run(Same::GasFace, groups);
            recorder.Run(Same::GasLimit, groups);
            recorder.Run(Same::GasApply, groups);
            world.readIndex = 1 - world.readIndex;
            Bind(recorder, world);
        }
        recorder.Stamp();

        RecordLiquidSolve(recorder, world);
        recorder.Stamp();

        ID3D12Resource* listArgs = world.buffers[ListArgs].Get();
        if (mode == Mode::Separate) {
            recorder.Split(Liquid::VelocityInterior, listArgs);
            recorder.RunAll(Liquid::Outflow, listArgs);
            recorder.Split(Liquid::ApplyInterior, listArgs);
            recorder.Run(Liquid::Settle, ColumnGroups(world.scene));
        } else {
            recorder.Split(Same::FaceInterior, listArgs);
            recorder.Run(Same::Limit, groups);
            recorder.Split(Same::ApplyInterior, listArgs);
            recorder.Run(Same::Settle, ColumnGroups(world.scene));
        }
        if (recorder.context->sleep) {
            recorder.RunAll(Liquid::Quiet, listArgs);  // 静かなティックを数える
            recorder.RunAll(Liquid::Sleep, listArgs);  // 静かなページを眠らせる(全部を起こしたまま = 何も眠らない)
        }
        TransitionArgs(recorder, world, false);
        recorder.Stamp();
        world.readIndex = 1 - world.readIndex;
    }

    bool InitWorld(Context& context, World& world) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        // 初めは眠る段を切る(Settle が変わった量を見出しへ置かない)
        const bool sleep = context.sleep;
        context.sleep = false;
        Recorder recorder{.context = &context, .list = list, .pages = world.scene.PageCount()};
        ID3D12Resource* listArgs = world.buffers[ListArgs].Get();
        Bind(recorder, world);
        recorder.Run(Liquid::Split, 1);  // 起きた全部の一覧(T-1535 3 本目)
        TransitionArgs(recorder, world, true);
        recorder.RunAll(Liquid::Capture, listArgs);
        recorder.Run(Liquid::Settle, ColumnGroups(world.scene));
        world.readIndex = 1 - world.readIndex;

        Bind(recorder, world);
        recorder.RunAll(Liquid::Height, listArgs);
        recorder.RunAll(Liquid::Resolve, listArgs);
        TransitionArgs(recorder, world, false);
        context.sleep = sleep;
        return context.queue->ExecuteAndWait();
    }

    struct TickRun {
        std::vector<uint64_t> stamps;
        uint32_t dispatchesPerTick = 0;
    };

    std::expected<TickRun, std::string> RunTicks(Context& context, World& world, Mode mode, uint32_t ticks,
                                                 bool timing) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return std::unexpected("コマンドリストを始められない");

        Recorder recorder{.context = &context, .list = list, .timing = timing};
        for (uint32_t tick = 0; tick < ticks; ++tick)
            RecordTick(recorder, world, mode);

        if (timing)
            list->ResolveQueryData(context.queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, recorder.queries,
                                   context.timestampReadback.Get(), 0);
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("GPU での実行に失敗");

        TickRun run;
        run.dispatchesPerTick = ticks == 0 ? 0 : recorder.dispatches / ticks;
        run.stamps.resize(recorder.queries);
        if (timing && !gpu::ReadBuffer(context.timestampReadback.Get(), std::as_writable_bytes(std::span(run.stamps))))
            return std::unexpected("タイムスタンプを読み戻せない");

        return run;
    }

    // --- 読み戻し ---
    struct Snapshot {
        std::vector<std::byte> pages;
        uint32_t liquidLost = 0;
        uint32_t liquidNoSlot = 0;
        uint32_t gasTicks = 0;
        uint32_t gasDropped = 0;
    };

    std::expected<Snapshot, std::string> ReadWorld(const Context& context, const World& world) {
        const uint64_t pageBytes = uint64_t{world.scene.PageCount()} * PAGE_BYTES;
        const ComPtr<ID3D12Resource> pagesBack = gpu::CreateBuffer(context.device, pageBytes,
                                                                   gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> statsBack = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> gasBack = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::Readback);
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!pagesBack || !statsBack || !gasBack || list == nullptr)
            return std::unexpected("読み戻しを作れない");

        list->CopyBufferRegion(pagesBack.Get(), 0, world.buffers[world.readIndex == 0 ? PagesA : PagesB].Get(), 0,
                               pageBytes);
        list->CopyBufferRegion(statsBack.Get(), 0, world.buffers[Stats].Get(), 0, 256);
        list->CopyBufferRegion(gasBack.Get(), 0, world.buffers[GasState].Get(), 0, 256);
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("読み戻しに失敗");

        Snapshot snapshot;
        snapshot.pages.resize(pageBytes);
        uint32_t stats[64] = {};
        uint32_t gas[64] = {};
        if (!gpu::ReadBuffer(pagesBack.Get(), snapshot.pages) ||
            !gpu::ReadBuffer(statsBack.Get(), std::as_writable_bytes(std::span(stats))) ||
            !gpu::ReadBuffer(gasBack.Get(), std::as_writable_bytes(std::span(gas))))
            return std::unexpected("読み戻せない");

        snapshot.liquidLost = stats[0];
        snapshot.liquidNoSlot = stats[1];
        snapshot.gasTicks = gas[0];
        snapshot.gasDropped = gas[1];
        return snapshot;
    }

    // 物質 id の量の和(全部のセル)
    uint64_t TotalOf(const Scene& scene, const std::vector<std::byte>& pages, uint32_t id) {
        uint64_t total = 0;
        for (uint64_t cell = 0; cell < scene.CellCount(); ++cell) {
            const uint64_t page = cell / PAGE_CELLS;
            const uint64_t local = cell % PAGE_CELLS;
            const auto ids = LoadAt<uint64_t>(pages, page * PAGE_BYTES + PLANE_A + local * 8);
            for (uint32_t slot = 0; slot < 8; ++slot) {
                if (((ids >> (slot * 8)) & 0xFF) == id)
                    total += LoadAt<uint16_t>(pages, page * PAGE_BYTES + PLANE_B + local * 16 + slot * 2);
            }
        }

        return total;
    }

    // 面ごとに違うセルの数(A B C D E)
    std::array<uint64_t, 5> DifferingCells(const Scene& scene, const std::vector<std::byte>& a,
                                           const std::vector<std::byte>& b) {
        constexpr uint32_t PLANE_OFFSETS[5] = {0, 4096, 12288, 16384, 20480};
        constexpr uint32_t PLANE_STRIDES[5] = {8, 16, 8, 8, 8};
        std::array<uint64_t, 5> counts{};
        for (uint64_t page = 0; page < scene.PageCount(); ++page) {
            for (uint32_t local = 0; local < PAGE_CELLS; ++local) {
                for (uint32_t plane = 0; plane < 5; ++plane) {
                    const uint64_t offset = page * PAGE_BYTES + PLANE_OFFSETS[plane] +
                                            uint64_t{local} * PLANE_STRIDES[plane];
                    if (std::memcmp(&a[offset], &b[offset], PLANE_STRIDES[plane]) != 0)
                        ++counts[plane];
                }
            }
        }

        return counts;
    }

    // --- 確かめ ---
    int failureCount = 0;

    void Expect(bool condition, std::string_view text) {
        Log(Channel::Gpu, condition ? Level::Info : Level::Error, "{} {}", condition ? "OK  " : "FAILED", text);
        if (!condition)
            ++failureCount;
    }

    std::expected<Snapshot, std::string> Simulate(Context& context, const Scene& scene, Mode mode, uint32_t ticks) {
        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world))
            return std::unexpected("初めのパスに失敗");
        if (auto run = RunTicks(context, *world, mode, ticks, false); !run)
            return std::unexpected(run.error());

        return ReadWorld(context, *world);
    }

    void ExpectConserved(const Scene& scene, const std::vector<std::byte>& initial, const Snapshot& snapshot, Mode mode,
                         uint32_t ticks) {
        const uint64_t liquidStart = TotalOf(scene, initial, LIQUID_ID);
        const uint64_t smokeStart = TotalOf(scene, initial, SMOKE_ID);
        const uint64_t liquid = TotalOf(scene, snapshot.pages, LIQUID_ID) + snapshot.liquidLost;
        const uint64_t smoke = TotalOf(scene, snapshot.pages, SMOKE_ID);
        Expect(liquid == liquidStart && snapshot.liquidNoSlot == 0,
               std::format("{}: 液体の総量 {} = 初め {}(柱の上から失った {}・枠が無い {})", ModeName(mode), liquid,
                           liquidStart, snapshot.liquidLost, snapshot.liquidNoSlot));
        Expect(smoke == smokeStart && snapshot.gasDropped == 0,
               std::format("{}: 煙の総量 {} = 初め {}(落ちた包み {})", ModeName(mode), smoke, smokeStart,
                           snapshot.gasDropped));
        Expect(snapshot.gasTicks == ticks,
               std::format("{}: 気体のティック {} = {}", ModeName(mode), snapshot.gasTicks, ticks));
    }

    std::expected<void, std::string> CheckSame(Context& context, uint32_t ticks) {
        const Scene scene{.pagesX = 4, .pagesY = 4, .pagesZ = 4};
        const std::vector<std::byte> initial = BuildPages(scene);
        auto separate = Simulate(context, scene, Mode::Separate, ticks);
        if (!separate)
            return std::unexpected(separate.error());
        auto merged = Simulate(context, scene, Mode::Merged, ticks);
        if (!merged)
            return std::unexpected(merged.error());
        auto again = Simulate(context, scene, Mode::Merged, ticks);
        if (!again)
            return std::unexpected(again.error());

        const auto differ = DifferingCells(scene, separate->pages, merged->pages);
        Expect(rng::all_of(differ, [](uint64_t count) { return count == 0; }),
               std::format("{} ティック: 別々とまとめたのページがビット単位で同じ(違うセル A {} B {} C {} D {} E {})",
                           ticks, differ[0], differ[1], differ[2], differ[3], differ[4]));
        Expect(merged->pages == again->pages, "まとめた形を 2 回でビット単位で同じ");
        ExpectConserved(scene, initial, *separate, Mode::Separate, ticks);
        ExpectConserved(scene, initial, *merged, Mode::Merged, ticks);

        const auto moved = DifferingCells(scene, initial, merged->pages);
        Expect(moved[1] > 100 && moved[2] > 100 && moved[3] > 100,
               std::format("水と煙と熱が動いた(初めと違うセル A {} B {} C {} D {} E {})", moved[0], moved[1], moved[2],
                           moved[3], moved[4]));
        return {};
    }

    // --- 測り ---
    double Median(std::vector<double> values) {
        rng::sort(values);
        return values.empty() ? 0.0 : values[values.size() / 2];
    }

    std::expected<void, std::string> Measure(Context& context, uint32_t side, Mode mode) {
        const Scene scene{.pagesX = side, .pagesY = side == 1 ? 1u : 4u, .pagesZ = side};
        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world))
            return std::unexpected("初めのパスに失敗");
        if (auto warm = RunTicks(context, *world, mode, 10, false); !warm)
            return std::unexpected(warm.error());

        constexpr uint32_t TICKS = 60;
        auto run = RunTicks(context, *world, mode, TICKS, true);
        if (!run)
            return std::unexpected(run.error());

        std::vector<double> parts[STAMPS];
        for (uint32_t tick = 0; tick < TICKS && (tick + 1) * STAMPS <= run->stamps.size(); ++tick) {
            const uint64_t* at = run->stamps.data() + uint64_t{tick} * STAMPS;
            for (uint32_t part = 0; part + 1 < STAMPS; ++part)
                parts[part].push_back(static_cast<double>(at[part + 1] - at[part]) / context.ticksPerMillisecond);
            parts[STAMPS - 1].push_back(static_cast<double>(at[STAMPS - 1] - at[0]) / context.ticksPerMillisecond);
        }

        const double total = Median(parts[STAMPS - 1]);
        Log(Channel::Gpu, Level::Info, "| {} | {}×{}×{} | {} | {} | {:.3f} | {:.2f} | {:.3f} | {:.3f} | {:.3f} |",
            ModeName(mode), scene.pagesX, scene.pagesY, scene.pagesZ, scene.CellCount(), run->dispatchesPerTick, total,
            total * 1e6 / static_cast<double>(scene.CellCount()), Median(parts[0]), Median(parts[1]), Median(parts[2]));
        return {};
    }

    // --- 2 ティックを 1 本のリストに(T-1547 (b))---
    // 1 ティックの中のパスはどれも前のパスの結果を読む(Height は前のティックの Settle の後のページ・解きは前の反復)ので、
    // 2 ティックの同じパスを 1 回の Dispatch にはできない(パスの数とバリアは減らない)。減るのはリストの固定費だけで、それを測る。
    // リストの始めと終わりにだけタイムスタンプを打つ(ティックの中には打たない)。
    constexpr uint32_t LIST_SLOTS = 4;

    struct ListRing {
        std::array<ComPtr<ID3D12CommandAllocator>, LIST_SLOTS> allocators;
        std::array<ComPtr<ID3D12GraphicsCommandList>, LIST_SLOTS> lists;
        ComPtr<ID3D12Fence> fence;
        uint64_t fenceValue = 0;
    };

    std::expected<ListRing, std::string> CreateListRing(ID3D12Device5* device, D3D12_COMMAND_LIST_TYPE type) {
        ListRing ring;
        for (uint32_t slot = 0; slot < LIST_SLOTS; ++slot) {
            if (FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&ring.allocators[slot]))) ||
                FAILED(device->CreateCommandList(0, type, ring.allocators[slot].Get(), nullptr,
                                                 IID_PPV_ARGS(&ring.lists[slot]))) ||
                FAILED(ring.lists[slot]->Close()))
                return std::unexpected("リストを作れない");
        }

        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ring.fence))))
            return std::unexpected("フェンスを作れない");

        return ring;
    }

    void WaitFence(ID3D12Fence* fence, uint64_t value) {
        if (fence->GetCompletedValue() < value)
            static_cast<void>(fence->SetEventOnCompletion(value, nullptr));  // nullptr = 終わるまで待つ
    }

    double MillisecondsSince(chr::steady_clock::time_point start) {
        return chr::duration<double, std::milli>(chr::steady_clock::now() - start).count();
    }

    // 1 ティックあたりの ms
    struct ListSample {
        double spanMs = 0;    // 最初のリストの始め〜最後のリストの終わり(GPU。リストの間の空きを含む)
        double insideMs = 0;  // リストの中の和(GPU)
        double recordMs = 0;  // 記録の CPU
        double wallMs = 0;    // 最初の記録〜最後のフェンス
    };

    std::expected<ListSample, std::string> RunLists(Context& context, ListRing& ring, World& world, uint32_t ticks,
                                                    uint32_t ticksPerList) {
        const uint32_t listCount = ticks / ticksPerList;
        if (listCount * 2 > MAX_QUERIES)
            return std::unexpected("リストが多すぎる");

        ID3D12CommandQueue* queue = context.queue->Native();
        const uint64_t base = ring.fenceValue;
        double recordMs = 0;
        const auto wallStart = chr::steady_clock::now();
        for (uint32_t index = 0; index < listCount; ++index) {
            const uint32_t slot = index % LIST_SLOTS;
            if (index >= LIST_SLOTS)
                WaitFence(ring.fence.Get(), base + index - LIST_SLOTS + 1);

            const auto recordStart = chr::steady_clock::now();
            ID3D12GraphicsCommandList* list = ring.lists[slot].Get();
            if (FAILED(ring.allocators[slot]->Reset()) || FAILED(list->Reset(ring.allocators[slot].Get(), nullptr)))
                return std::unexpected("リストを記録し直せない");

            list->EndQuery(context.queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index * 2);
            Recorder recorder{.context = &context, .list = list};
            for (uint32_t tick = 0; tick < ticksPerList; ++tick)
                RecordTick(recorder, world, Mode::Merged);

            list->EndQuery(context.queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, (index * 2) + 1);
            list->ResolveQueryData(context.queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index * 2, 2,
                                   context.timestampReadback.Get(), uint64_t{index} * 16);
            if (FAILED(list->Close()))
                return std::unexpected("リストを閉じられない");

            recordMs += MillisecondsSince(recordStart);
            ID3D12CommandList* lists[] = {list};
            queue->ExecuteCommandLists(1, lists);
            if (FAILED(queue->Signal(ring.fence.Get(), base + index + 1)))
                return std::unexpected("フェンスを打てない");
        }

        ring.fenceValue = base + listCount;
        WaitFence(ring.fence.Get(), ring.fenceValue);
        const double wallMs = MillisecondsSince(wallStart);

        std::vector<uint64_t> stamps(size_t{listCount} * 2);
        if (!gpu::ReadBuffer(context.timestampReadback.Get(), std::as_writable_bytes(std::span(stamps))))
            return std::unexpected("タイムスタンプを読み戻せない");

        uint64_t inside = 0;
        for (uint32_t index = 0; index < listCount; ++index)
            inside += stamps[(index * 2) + 1] - stamps[index * 2];

        const double perTick = context.ticksPerMillisecond * ticks;
        return ListSample{.spanMs = static_cast<double>(stamps.back() - stamps.front()) / perTick,
                          .insideMs = static_cast<double>(inside) / perTick,
                          .recordMs = recordMs / ticks,
                          .wallMs = wallMs / ticks};
    }

    ListSample MedianOf(const std::vector<ListSample>& samples) {
        const auto pick = [&](double ListSample::* field) {
            std::vector<double> values;
            for (const ListSample& sample : samples)
                values.push_back(sample.*field);
            return Median(values);
        };

        return {.spanMs = pick(&ListSample::spanMs),
                .insideMs = pick(&ListSample::insideMs),
                .recordMs = pick(&ListSample::recordMs),
                .wallMs = pick(&ListSample::wallMs)};
    }

    std::expected<void, std::string> MeasureLists(Context& context, ListRing& ring, uint32_t side, uint32_t warm,
                                                  uint32_t rounds) {
        const Scene scene{.pagesX = side, .pagesY = side == 1 ? 1u : 4u, .pagesZ = side};
        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world))
            return std::unexpected("初めのパスに失敗");

        constexpr uint32_t LIST_TICKS = 120;
        constexpr std::array<uint32_t, 2> TICKS_PER_LIST = {1, 2};
        std::array<std::vector<ListSample>, TICKS_PER_LIST.size()> samples;
        for (uint32_t round = 0; round < warm + rounds; ++round) {
            for (size_t index = 0; index < TICKS_PER_LIST.size(); ++index) {
                auto sample = RunLists(context, ring, *world, LIST_TICKS, TICKS_PER_LIST[index]);
                if (!sample)
                    return std::unexpected(sample.error());

                if (round >= warm)
                    samples[index].push_back(*sample);
            }
        }

        std::array<ListSample, TICKS_PER_LIST.size()> medians;
        for (size_t index = 0; index < TICKS_PER_LIST.size(); ++index) {
            medians[index] = MedianOf(samples[index]);
            const ListSample& m = medians[index];
            Log(Channel::Gpu, Level::Info, "| {}×{}×{} | {} | {} | {:.4f} | {:.4f} | {:.4f} | {:.4f} |", scene.pagesX,
                scene.pagesY, scene.pagesZ, scene.CellCount(), TICKS_PER_LIST[index], m.spanMs, m.insideMs, m.recordMs,
                m.wallMs);
        }

        Log(Channel::Gpu, Level::Info,
            "ページ {}×{}×{}: 2 ティックを 1 本にまとめた減り(1 ティックあたり)GPU の幅 {:.4f} ms・リストの中 {:.4f} "
            "ms・"
            "記録の CPU {:.4f} ms・壁時計 {:.4f} ms(温め {} 回の後 {} 回の中央値)",
            scene.pagesX, scene.pagesY, scene.pagesZ, medians[0].spanMs - medians[1].spanMs,
            medians[0].insideMs - medians[1].insideMs, medians[0].recordMs - medians[1].recordMs,
            medians[0].wallMs - medians[1].wallMs, warm, rounds);
        return {};
    }

    struct Arguments {
        uint32_t ticks = 120;
        std::vector<uint32_t> sides = {1, 11, 22};
        bool lists = false;    // T-1547 (b)
        bool unsplit = false;  // 比べ: 一覧を分けない(Context::unsplit)
        bool noSleep = false;  // 比べ: 眠る段を切る(Context::sleep)
        uint32_t warm = 3;
        uint32_t rounds = 7;
        D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_DIRECT;  // gpu_test_options の --queue
    };

    std::vector<uint32_t> ParseList(const std::string& text) {
        std::vector<uint32_t> values;
        size_t begin = 0;
        while (begin < text.size()) {
            const size_t end = std::min(text.find(',', begin), text.size());
            values.push_back(static_cast<uint32_t>(std::stoul(text.substr(begin, end - begin))));
            begin = end + 1;
        }

        return values;
    }

    Arguments TakeArguments(std::vector<char*>& arguments) {
        Arguments taken;
        std::vector<char*> rest;
        for (size_t index = 0; index < arguments.size(); ++index) {
            const std::string_view name = arguments[index];
            const bool hasValue = index + 1 < arguments.size();
            if (name == "--ticks" && hasValue)
                taken.ticks = static_cast<uint32_t>(std::stoul(arguments[++index]));
            else if (name == "--sides" && hasValue)
                taken.sides = ParseList(arguments[++index]);
            else if (name == "--lists")
                taken.lists = true;
            else if (name == "--unsplit")
                taken.unsplit = true;
            else if (name == "--no-sleep")
                taken.noSleep = true;
            else if (name == "--warm" && hasValue)
                taken.warm = static_cast<uint32_t>(std::stoul(arguments[++index]));
            else if (name == "--rounds" && hasValue)
                taken.rounds = static_cast<uint32_t>(std::stoul(arguments[++index]));
            else
                rest.push_back(arguments[index]);
        }

        arguments = rest;
        return taken;
    }

    std::expected<void, std::string> RunAll(Context& context, const Arguments& arguments) {
        if (auto same = CheckSame(context, arguments.ticks); !same)
            return same;

        if (arguments.lists) {
            auto ring = CreateListRing(context.device, arguments.listType);
            if (!ring)
                return std::unexpected(ring.error());

            Log(Channel::Gpu, Level::Info,
                "| ページ | セル | ティック / リスト | GPU の幅 ms / ティック | リストの中 ms | 記録の CPU ms | 壁時計 "
                "ms |");
            Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|");
            for (const uint32_t side : arguments.sides) {
                if (auto measured = MeasureLists(context, *ring, side, arguments.warm, arguments.rounds); !measured)
                    return measured;
            }

            return {};
        }

        Log(Channel::Gpu, Level::Info,
            "| 形 | ページ | セル | Dispatch / ティック | ms / ティック(中央値)| ns / セル | 気体のパス ms | "
            "液体の解き ms | ② ③ ④ + Settle ms |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|---|---|");
        for (const uint32_t side : arguments.sides) {
            for (const Mode mode : {Mode::Separate, Mode::Merged, Mode::Separate, Mode::Merged}) {
                if (auto measured = Measure(context, side, mode); !measured)
                    return measured;
            }
        }

        return {};
    }

    int Run(std::vector<char*> arguments) {
        Arguments taken = TakeArguments(arguments);
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_cell_same_pass_bench [--warp] [--queue direct|compute] [--no-gbv] [--ticks N] [--sides "
                "1,11,22] [--lists] [--warm 3] [--rounds 7] [--unsplit] [--no-sleep]");
            return 2;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_same_pass_bench: {}", device.error());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), options->queueType);
        if (!queue)
            return 1;

        taken.listType = options->queueType;
        auto context = CreateContext(device->Get(), *queue);
        if (!context) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_same_pass_bench: {}", context.error());
            return 1;
        }

        context->unsplit = taken.unsplit;
        context->sleep = !taken.noSleep;

        if (auto all = RunAll(*context, taken); !all) {
            Log(Channel::Gpu, Level::Error, "gpu_cell_same_pass_bench: {}", all.error());
            return 1;
        }

        if (failureCount != 0)
            Log(Channel::Gpu, Level::Error, "gpu_cell_same_pass_bench: 確かめ {} 件が合わない", failureCount);

        return failureCount == 0 ? 0 : 1;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
