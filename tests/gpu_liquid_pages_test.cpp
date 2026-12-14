// gpu_liquid_pages_test.cpp — 液体の陰解法の圧力(C3)をセルのページの上で回す試験と測り(T-1476・T-1454・D-728・ADR-0567)。
// shaders/sim/liquid_pressure.hlsl の入口を、一様な輪 1 つ・スリープなしのページ(8³・48 B)で回す。ページのプールの番号と
// ウェイクしている一覧の順はわざと位置の順と変えてある(部分和をページの番号の位置に置く決まりが一覧の順に依らないことを見る)。
//
// 確かめる(合わなければ終了コード 1。ctest の gpu_liquid_pages):
//   - ページの面の並び: 面 C の液体の P の暖めた始まり(f16)が登録の計算(SfPlaceOnPage)で C の 2 B 目(LQ_WARM_OFFSET)
//   - 定在波(0.5 m・深さ 2.25 m・λ 8 m)の周期 ÷ 理論 ±10 %・毎ティックの液体の総量がビット単位で同じ
//   - 面の速さを f16(面 E)で持つ時と f32 で持つ時で、周期と 1 周期で残る振れが ±1 % 以内
//   - 池(16 m・左 2 m / 右 1 m)が 30 秒で柱の差 2 % 以内に静まる・総量
//   - 深い水(縦 64 セル・λ 16 m)の射影の外 ≤ 0.02(T-1454 表 1 の物差し)
//   - 3 次元の波を 2 回流して量・面の速さ・P がビット単位で同じ・一覧の順を変えても同じ(D-709)
//   - T-1477: 堤を抜く解析解(Ritter・Stoker。前の位置 ÷ 解析解 2・3 秒で ±10 %・形の誤差 3 秒 ≤ 0.15)・局所の水面 η_run の場面
//     (滝・張り出しの下の水路・宙の塊が池に落ちる。総量・幕が宙で止まらない・水面の差)。移流なし・1 ティック遅れの η と並べて記録
//   - T-1536: ページの表のレベル(右半分をレベル 1 で)。壁で分けた 2 レベルの量がレベルごとに厳密・レベルをまたぐ面を
//     細かい側と粗い側の両方から同じ数だけ見つける
//   - T-1544: レベルをまたぐ面を式に入れた。2 レベルの静水(粗いレベルが右 / 左)が止まったまま(面の速さ < 1e-4 m/s)・
//     量(細かい単位 = 細かいセル + 粗いセル × 8 + 端数)が毎秒厳密・η_run が両方のレベルで CPU の参照と合う・水位の差が境目を流れても厳密
// 測り(--channel。T-1545): W-2 の水路をページの上で(上流 0.5 m・下流 1 m)。境目の跳ね返り ÷ 入った波を gpu_liquid_levels_bench --fine の
//   細かい単位の行(T-1478)と並べる。合格は打ち切りの線 5 % の内・量が毎ティック厳密・入った波が bench と ±0.5 mm(±0.5 点は記録)
// 測り(--measure): 液体 約 39 万セル(22×2×22 ページ)の ms/ティック(中央値 30 ティック)。--int で解きの数の形 (b) も。
// 端末をまたいで(--crossdevice。T-1620・D-755・ADR-0638): 堤を抜く場面(Ritter・Stoker)を本物の GPU と WARP で回し、
//   液体の総量が差 0・前の位置の差 ≤ 0.5 m・3 秒の水面の差 ≤ 1 cm・形の誤差の差 ≤ 0.01 か(ctest の gpu_crossdevice_liquid)
// 走らせ方: `job.py test -Filter gpu_liquid_pages` / `job.py run -Preset release -Exe gpu_liquid_pages_test -- --measure [--int]`
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <expected>
#include <format>
#include <numeric>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "common/state_field.hlsli"
#include "core/aliases.h"
#include "core/log.h"
#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"
#include "sim/cell_page_store.h"

using namespace bicameral;

namespace {

    // --- シェーダーの定数(liquid_pressure.hlsli と同じ)---
    constexpr uint32_t PAGE_BYTES = 24576;
    constexpr uint32_t PAGE_CELLS = 512;
    constexpr uint32_t PLANE_A = 0;
    constexpr uint32_t PLANE_B = 4096;
    constexpr uint32_t PLANE_C = 12288;
    constexpr uint32_t PLANE_E = 20480;
    constexpr uint32_t WARM_OFFSET = 2;
    constexpr uint32_t FULL = 60000;
    constexpr uint32_t LIQUID_ID = 3;
    constexpr uint32_t WALL_ID = 1;
    constexpr uint32_t COLUMN_GROUP = 64;
    constexpr uint32_t UAV_COUNT = 22;
    constexpr uint32_t DISPATCH_ARGS_BYTES = 12;  // 間接の Dispatch の引数(x・y・z)
    constexpr uint64_t BORDER_ARGS_OFFSET = 16;   // listArgs の境の引数(liquid_pressure.hlsli。T-1535 2 本目)
    constexpr uint64_t ALL_ARGS_OFFSET = 32;      // listArgs の起きた全部の一覧の引数(T-1535 3 本目)
    constexpr uint64_t DEPOSIT_ARGS_OFFSET = 48;  // listArgs の起こすページの引数(WakeList が書く。T-1535 4 本目)
    constexpr uint32_t LEVEL_HEADER = 4;  // pageOf の頭(レベルごとの表の始まり。liquid_pressure.hlsli の LQ_LEVELS)
    constexpr uint32_t LEVEL_SHIFT = 30;  // awakeList の値 = 位置 | レベル << 30
    constexpr uint32_t NO_PAGE = 0xFFFFFFFFu;
    constexpr uint32_t ROOT_CONSTANTS = 13;  // 最後 = ティックの番号(時間幅の窓。T-1622)
    constexpr uint32_t VELOCITY_BYTES = 20;  // セルの +x・+y・+z の f32 × 3 + − 側の境目の面の f32 × 2(T-1544)
    constexpr uint32_t REDUCE_MODE_CONSTANT = 7;
    constexpr uint32_t FLAGS_CONSTANT = 11;
    constexpr uint32_t FLAG_VELOCITY_F32 = 1;
    constexpr uint32_t FLAG_HEIGHT_LAGGED = 2;      // η_run のページの上端を前のティックの値で(比べ)
    constexpr uint32_t FLAG_NO_CARRY = 4;           // 運動量の移流なし(比べ = T-1476 の形)
    constexpr uint32_t FLAG_NO_VERTICAL_CARRY = 8;  // 縦の面の運動量の移流なし(比べ = T-1477 の形)
    constexpr uint32_t FLAG_FALL_WHOLE_FACE = 16;   // 支えの無い水の下向きの移しを面いっぱいで(比べ = T-1477 の形)
    constexpr uint32_t FLAG_OVERFLOW_JUMP = 32;     // オーバーフローが壁を飛び越える(比べ = T-1506 までの形)
    constexpr uint32_t FLAG_SLEEP = 64;             // 眠る段を使う(静かの判定・Sleep。T-1535 3 本目)
    constexpr uint32_t FLAG_MULTIRATE = 2048;       // 時間幅を場所で変える(T-1622・ADR-0632。LQ_FLAG_MULTIRATE)
    constexpr uint32_t FLAG_STEP_EXTRA_SHIFT = 12;  // 比べだけ: 目標の時間幅(k)に足す数(bit 12〜13)
    constexpr uint32_t
        FLAG_REFINE_SHIFT = 14;  // 比べだけ: 速い流れで細かくする閾値(0 = 既定・1 = しない・2 = 1.0・3 = 0.25)
    constexpr uint32_t FLAG_NO_REFINE = 1u << FLAG_REFINE_SHIFT;
    constexpr uint32_t FLAG_PHASE_ONE = 65536;  // 比べだけ: 位相の種を全部 0 に(位相の組の境目なし。LQ_FLAG_PHASE_ONE)
    constexpr uint32_t
        FLAG_NO_NEUMANN = 131072;  // 比べだけ: 長い側の境目の Neumann を切る(T-1623 の形。LQ_FLAG_NO_NEUMANN)
    // 比べだけ: 位相の種の並び(T-1664。LQ_FLAG_PHASE_PATTERN_SHIFT。1 = 境目 1 つ・2 = 組ごとに 0 と 1・3 = 組ごとに 0 と 2)
    constexpr uint32_t FLAG_PHASE_PATTERN_SHIFT = 18;
    constexpr uint32_t RUN_COLUMNS = 64;  // ページの柱の数(runTops の 1 ページ分)
    constexpr uint32_t ITERATIONS = 8;
    constexpr uint32_t MAX_QUERIES = 1024;
    constexpr float WET_DEPTH_METERS = 0.001f;  // 濡れの線(T-1464 の仮。液体の表の値)

    constexpr double GRAVITY = 9.80665;
    constexpr double TICK_SECONDS = 1.0 / 60.0;
    constexpr double PI = 3.14159265358979323846;

    // 境のコードを持つパスは 内側(*Interior)と 境(*Border)の 2 つの版を並べて置く(Split が分けた一覧を間接の Dispatch で回す。
    // T-1535 2 本目・ADR-0613)。Recorder::Split は *Interior の次を境の版として回す
    enum class Entry : uint8_t {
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

    constexpr const char* ENTRY_NAMES[] = {"split",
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

    enum class Solve : uint8_t { Float32, Int64 };

    const char* SolveName(Solve solve) {
        return solve == Solve::Float32 ? "(c) 32bit" : "(b) 64bit 整数";
    }

    // --- ページの面の並び: 面 C の液体の P の暖めた始まりの置き場を登録から計算する(司令塔の一旦の決定 2026-12-03)---
    bool LayoutMatches() {
        using namespace bicameral::state_field;
        constexpr uint32_t truth = SF_FLAG_HASHED | SF_FLAG_PAGE_PLANE;
        const SfFieldDesc fields[] = {
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U8, SF_PHASE_NONE, SF_SCALE_SAME, truth, 8),  // A 物質 ID
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_VOLUME, truth | SF_FLAG_CONSERVED,
                            8),                                                                   // B 量
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1),  // C 温度
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth,
                            1),  // C 液体の P の暖めた始まり
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 2),  // C 余り
            SfMakeFieldDesc(SF_PLACE_FACE, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 3),  // D 気体の面の速さ
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1),  // D 圧のずれ
            SfMakeFieldDesc(SF_PLACE_FACE, SF_TYPE_F16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 3),  // E 液体の面の速さ
            SfMakeFieldDesc(SF_PLACE_CELL, SF_TYPE_U16, SF_PHASE_NONE, SF_SCALE_SAME, truth, 1),  // E 印
        };
        constexpr uint32_t WARM_FIELD = 3;
        constexpr uint32_t E_FIELD = 7;

        SfPlaneCursor cursor = SfMakePlaneCursor();
        bool same = true;
        for (uint32_t index = 0; index < std::size(fields); ++index) {
            const SfPlaneSlot slot = SfPlaneSlotOf(cursor, fields[index]);
            same = same && SfDescValid(fields[index]);
            if (index == WARM_FIELD)
                same = same && slot.pageOffsetBytes == PLANE_C && slot.cellOffsetBytes == WARM_OFFSET;
            if (index == E_FIELD)
                same = same && slot.pageOffsetBytes == PLANE_E && slot.cellOffsetBytes == 0;

            cursor = SfPlaceOnPage(cursor, fields[index]);
        }

        return same && SfPlanePageBytes(cursor) == PAGE_BYTES;
    }

    // --- 場面(輪のページの数・柱ごとの水の高さから量)---
    struct Scene {
        uint32_t pagesX = 2;
        uint32_t pagesY = 1;
        uint32_t pagesZ = 1;
        double dx = 0.5;
        uint32_t frictionShift = 14;
        uint32_t listStride = 1;        // ウェイクしている一覧の並べ方(位置の順を何個飛びで回るか。互いに素な数)
        std::vector<uint32_t> amounts;  // 量(x + X (z + Z y))
        std::vector<uint8_t> walls;     // 壁(空 = 壁なし。同じ並び)
        std::vector<uint8_t> asleep;    // T-1535: スリープしたレベル 0 のページ(ページの位置。空 = 全部起きている)

        // --- レベル 1(T-1536): 0 = 1 レベル。偶数 n なら、レベル 0 のページ x ≥ n は無く、レベル 1 のページ x ≥ n/2 が覆う ---
        uint32_t coarseFromPageX = 0;
        bool coarseLeft = false;  // T-1544: 粗いレベルを左に(レベル 0 のページ x ≥ n・レベル 1 のページ x < n/2)
        std::vector<uint32_t> coarseAmounts;  // レベル 1 のセルの量(CoarseIndex。粗い単位 = 満ち 60000)

        [[nodiscard]] uint32_t X() const { return pagesX * 8; }
        [[nodiscard]] uint32_t Y() const { return pagesY * 8; }
        [[nodiscard]] uint32_t Z() const { return pagesZ * 8; }
        [[nodiscard]] uint32_t PageCount() const { return pagesX * pagesY * pagesZ; }
        [[nodiscard]] uint32_t Levels() const { return coarseFromPageX == 0 ? 1 : 2; }
        [[nodiscard]] uint32_t CoarseX() const { return (pagesX + 1) / 2; }
        [[nodiscard]] uint32_t CoarseY() const { return (pagesY + 1) / 2; }
        [[nodiscard]] uint32_t CoarseZ() const { return (pagesZ + 1) / 2; }
        // レベル 1 の表の大きさ(1 レベルなら 0)。プールの番号はレベル 0 の全部の後に、表の位置の順で取る(無いページも番号は空ける)
        [[nodiscard]] uint32_t CoarsePageCount() const { return Levels() == 1 ? 0 : CoarseX() * CoarseY() * CoarseZ(); }
        [[nodiscard]] uint32_t PoolPages() const { return PageCount() + CoarsePageCount(); }
        [[nodiscard]] uint64_t CellCount() const { return uint64_t{PoolPages()} * PAGE_CELLS; }
        [[nodiscard]] uint32_t ColumnCount() const {
            return X() * Z() + (Levels() == 1 ? 0 : CoarseX() * 8 * CoarseZ() * 8);
        }
        [[nodiscard]] bool FinePresent(uint32_t coord) const {
            return coarseFromPageX == 0 || ((coord % pagesX < coarseFromPageX) != coarseLeft);
        }
        [[nodiscard]] bool CoarsePresent(uint32_t coarseCoord) const {
            return Levels() == 2 && (((coarseCoord % CoarseX()) * 2 >= coarseFromPageX) != coarseLeft);
        }
        [[nodiscard]] bool Asleep(uint32_t coord) const { return coord < asleep.size() && asleep[coord] != 0; }
        // 器の液体のページの数(スリープしたページも。起きている数は GPU の Split が数える。T-1535 3 本目)
        [[nodiscard]] uint32_t ResidentCount() const {
            uint32_t count = 0;
            for (uint32_t coord = 0; coord < PageCount(); ++coord)
                count += FinePresent(coord) ? 1 : 0;
            for (uint32_t coord = 0; coord < CoarsePageCount(); ++coord)
                count += CoarsePresent(coord) ? 1 : 0;

            return count;
        }
        [[nodiscard]] uint64_t CoarseIndex(uint32_t x, uint32_t y, uint32_t z) const {
            return x + uint64_t{CoarseX() * 8} * (z + uint64_t{CoarseZ() * 8} * y);
        }
        [[nodiscard]] uint64_t CoarseAddress(uint32_t x, uint32_t y, uint32_t z, uint32_t plane,
                                             uint32_t stride) const {
            const uint32_t coord = (x / 8) + CoarseX() * ((z / 8) + CoarseZ() * (y / 8));
            const uint32_t local = ((z % 8) * 8 + (y % 8)) * 8 + (x % 8);
            return uint64_t{PageCount() + coord} * PAGE_BYTES + plane + uint64_t{local} * stride;
        }
        [[nodiscard]] uint64_t Index(uint32_t x, uint32_t y, uint32_t z) const {
            return x + uint64_t{X()} * (z + uint64_t{Z()} * y);
        }
        // ページの位置 → プールの番号(わざと逆順)
        [[nodiscard]] uint32_t SlotOf(uint32_t coord) const { return PageCount() - 1 - coord; }
        [[nodiscard]] uint64_t Address(uint32_t x, uint32_t y, uint32_t z, uint32_t plane, uint32_t stride) const {
            const uint32_t coord = (x / 8) + pagesX * ((z / 8) + pagesZ * (y / 8));
            const uint32_t local = ((z % 8) * 8 + (y % 8)) * 8 + (x % 8);
            return uint64_t{SlotOf(coord)} * PAGE_BYTES + plane + uint64_t{local} * stride;
        }
    };

    template <typename DepthOf>
    void FillScene(Scene& scene, DepthOf depthOf) {
        scene.amounts.assign(uint64_t{scene.X()} * scene.Y() * scene.Z(), 0);
        for (uint32_t z = 0; z < scene.Z(); ++z) {
            for (uint32_t x = 0; x < scene.X(); ++x) {
                const double height = depthOf((x + 0.5) * scene.dx, (z + 0.5) * scene.dx);
                for (uint32_t y = 0; y < scene.Y(); ++y) {
                    const double fill = std::clamp((height - y * scene.dx) / scene.dx, 0.0, 1.0);
                    scene.amounts[scene.Index(x, y, z)] = static_cast<uint32_t>(std::lround(fill * FULL));
                }
            }
        }
    }

    std::vector<std::byte> BuildPages(const Scene& scene) {
        std::vector<std::byte> pages(uint64_t{scene.PoolPages()} * PAGE_BYTES, std::byte{0});
        for (uint64_t index = 0; index < scene.coarseAmounts.size(); ++index) {
            const uint32_t amount = scene.coarseAmounts[index];
            const uint32_t sideX = scene.CoarseX() * 8;
            const uint32_t sideZ = scene.CoarseZ() * 8;
            const auto x = static_cast<uint32_t>(index % sideX);
            const auto z = static_cast<uint32_t>((index / sideX) % sideZ);
            const auto y = static_cast<uint32_t>(index / (uint64_t{sideX} * sideZ));
            if (amount == 0)
                continue;

            std::memcpy(&pages[scene.CoarseAddress(x, y, z, PLANE_A, 8)], &LIQUID_ID, 4);
            std::memcpy(&pages[scene.CoarseAddress(x, y, z, PLANE_B, 16)], &amount, 4);
        }

        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    const uint32_t amount = scene.amounts[scene.Index(x, y, z)];
                    if (!scene.walls.empty() && scene.walls[scene.Index(x, y, z)] != 0) {
                        std::memcpy(&pages[scene.Address(x, y, z, PLANE_A, 8)], &WALL_ID, 4);
                        continue;
                    }

                    if (amount == 0)
                        continue;

                    std::memcpy(&pages[scene.Address(x, y, z, PLANE_A, 8)], &LIQUID_ID, 4);
                    std::memcpy(&pages[scene.Address(x, y, z, PLANE_B, 16)], &amount, 4);
                }
            }
        }

        return pages;
    }

    struct Context {
        ID3D12Device5* device = nullptr;
        gpu::ImmediateQueue* queue = nullptr;
        ComPtr<ID3D12RootSignature> rootSignature;
        gpu::RootSignatureLayout layout;
        std::vector<ComPtr<ID3D12PipelineState>> pipelines[2];
        ComPtr<ID3D12CommandSignature> dispatchSignature;  // 内側・境の間接の Dispatch(T-1535 2 本目)
        ComPtr<ID3D12QueryHeap> queryHeap;
        ComPtr<ID3D12Resource> timestampReadback;
        double ticksPerMillisecond = 0;
        uint32_t flags = 0;
        bool recordResidual = false;
    };

    struct World {
        Scene scene;
        std::optional<sim::CellPageStore> store;  // 器の疎なフィールド(B-1・B-2。T-1544)の CPU の像
        ComPtr<ID3D12Resource> pageStore;
        ComPtr<ID3D12Resource> pageSide;  // ページの見出しと密な並び(スリープの印・預かり・ウェイクの要求。T-1535)
        uint32_t readIndex = 0;
        ComPtr<ID3D12Resource> pages[2];
        ComPtr<ID3D12Resource> pageOf;
        // 起きた全部の一覧 + 内側・境(Split が書く)+ 器の液体のページ + 預かりを配るページ(プールの大きさ × 4。T-1535 3 本目・4 本目)
        ComPtr<ID3D12Resource> awakeList;
        ComPtr<ID3D12Resource> listArgs;  // 内側・境・起きた全部の間接の Dispatch の引数(Split が書く)
        ComPtr<ID3D12Resource> etaRun;
        ComPtr<ID3D12Resource> velocity;
        ComPtr<ID3D12Resource> coefficients;
        ComPtr<ID3D12Resource> pressure;
        ComPtr<ID3D12Resource> residual;
        ComPtr<ID3D12Resource> directions[2];
        ComPtr<ID3D12Resource> preconditioned;
        ComPtr<ID3D12Resource> product;
        ComPtr<ID3D12Resource> partials;
        ComPtr<ID3D12Resource> scalars;
        ComPtr<ID3D12Resource> outflowTotal;
        ComPtr<ID3D12Resource> amountNext;
        ComPtr<ID3D12Resource> stats;
        ComPtr<ID3D12Resource> runTops;
        uint32_t tick = 0;  // ティックの番号(時間幅の窓の位置。T-1622)
    };

    std::expected<Context, std::string> CreateContext(ID3D12Device5* device, gpu::ImmediateQueue& queue) {
        Context context{.device = device, .queue = &queue};
        context.layout = {.uavCount = UAV_COUNT, .rootConstantCount = ROOT_CONSTANTS};
        context.rootSignature = gpu::CreateRootSignature(device, context.layout);
        if (!context.rootSignature)
            return std::unexpected("ルート署名を作れない");

        for (uint32_t variant = 0; variant < 2; ++variant) {
            for (const char* entry : ENTRY_NAMES) {
                const std::string name = std::string("sim/liquid_pages_") + (variant == 0 ? "" : "int_") + entry +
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

    // 頭(レベルごとの表の始まり)+ レベル 0 の表 + レベル 1 の表(T-1536)
    std::vector<uint32_t> PageOfTable(const Scene& scene) {
        std::vector<uint32_t> table(LEVEL_HEADER + scene.PageCount() + scene.CoarsePageCount(), NO_PAGE);
        table[0] = LEVEL_HEADER;
        for (uint32_t coord = 0; coord < scene.PageCount(); ++coord)
            table[LEVEL_HEADER + coord] = scene.FinePresent(coord) ? scene.SlotOf(coord) : NO_PAGE;
        if (scene.Levels() == 1)
            return table;

        table[1] = LEVEL_HEADER + scene.PageCount();
        for (uint32_t coord = 0; coord < scene.CoarsePageCount(); ++coord)
            table[table[1] + coord] = scene.CoarsePresent(coord) ? scene.PageCount() + coord : NO_PAGE;

        return table;
    }

    // 器の液体のページの一覧(スリープしたページも。Split が起きたページを集める。T-1535 3 本目)
    std::vector<uint32_t> ResidentListOf(const Scene& scene) {
        std::vector<uint32_t> list;
        for (uint32_t index = 0; index < scene.PageCount(); ++index) {
            const auto coord = static_cast<uint32_t>((uint64_t{index} * scene.listStride) % scene.PageCount());
            if (scene.FinePresent(coord))
                list.push_back(coord);
        }

        for (uint32_t coord = 0; coord < scene.CoarsePageCount(); ++coord) {
            if (scene.CoarsePresent(coord))
                list.push_back(coord | (1u << LEVEL_SHIFT));
        }

        return list;
    }

    // 器の疎なフィールド(T-1544): B-1 = 細かい隣(x の向き)を持つ粗いページ・B-2 = − 側(x)に粗い隣を持つ細かいページ。
    // 初めに 1 回取る(取る・返すは器の段 = 輪が動く W-5 まで初めだけ)。場面は x の向きだけでレベルが分かれる
    sim::CellPageStore BuildStore(const Scene& scene) {
        using namespace bicameral::cell_page;
        const uint32_t pool = scene.PoolPages();
        sim::CellPageStore store({.poolPages = pool, .fieldCapacity = {scene.CoarsePageCount(), scene.PageCount()}});
        if (scene.Levels() == 1)
            return store;

        std::vector<uint32_t> requests(pool, 0);
        for (uint32_t coord = 0; coord < scene.PageCount(); ++coord) {
            if (scene.FinePresent(coord) && coord % scene.pagesX != 0 && !scene.FinePresent(coord - 1))
                requests[scene.SlotOf(coord)] |= 1u << (CPS_REQUEST_TAKE_SHIFT + CPS_FIELD_MINUS_FACE_SPEED);
        }

        for (uint32_t coarse = 0; coarse < scene.CoarsePageCount(); ++coarse) {
            if (!scene.CoarsePresent(coarse))
                continue;

            const uint32_t cx = coarse % scene.CoarseX();
            const uint32_t cz = (coarse / scene.CoarseX()) % scene.CoarseZ();
            const uint32_t cy = coarse / (scene.CoarseX() * scene.CoarseZ());
            bool fineNeighbor = false;
            for (const int64_t fx : {int64_t{cx} * 2 - 1, int64_t{cx} * 2 + 2}) {
                for (uint32_t fy = cy * 2; fy < std::min(cy * 2 + 2, scene.pagesY); ++fy) {
                    for (uint32_t fz = cz * 2; fz < std::min(cz * 2 + 2, scene.pagesZ); ++fz) {
                        if (fx < 0 || fx >= scene.pagesX)
                            continue;

                        const auto coord = static_cast<uint32_t>(fx) + scene.pagesX * (fz + scene.pagesZ * fy);
                        fineNeighbor = fineNeighbor || scene.FinePresent(coord);
                    }
                }
            }

            if (fineNeighbor)
                requests[scene.PageCount() + coarse] |= 1u << (CPS_REQUEST_TAKE_SHIFT + CPS_FIELD_BOUNDARY_FRACTION);
        }

        store.Step(requests);
        return store;
    }

    bool Upload(Context& context, ID3D12Resource* target, std::span<const std::byte> bytes, uint64_t offset = 0) {
        const ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(context.device, bytes);
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!upload || list == nullptr)
            return false;

        list->CopyBufferRegion(target, offset, upload.Get(), 0, bytes.size());
        return context.queue->ExecuteAndWait();
    }

    std::expected<World, std::string> CreateWorld(Context& context, Scene scene) {
        World world{.scene = std::move(scene)};
        const uint64_t cells = world.scene.CellCount();
        const auto make = [&](uint64_t bytes) {
            return gpu::CreateBuffer(context.device, std::max<uint64_t>(bytes, 256), gpu::BufferKind::UnorderedAccess);
        };

        world.pages[0] = make(uint64_t{world.scene.PoolPages()} * PAGE_BYTES);
        world.pages[1] = make(uint64_t{world.scene.PoolPages()} * PAGE_BYTES);
        world.pageOf = make((uint64_t{LEVEL_HEADER} + world.scene.PoolPages()) * 4);
        world.awakeList = make(uint64_t{world.scene.PoolPages()} * 4 * 4);
        world.listArgs = make(256);
        world.etaRun = make(cells * 4);
        world.velocity = make(cells * VELOCITY_BYTES);
        world.coefficients = make(cells * 16);
        world.pressure = make(cells * 8);
        world.residual = make(cells * 8);
        world.directions[0] = make(cells * 8);
        world.directions[1] = make(cells * 8);
        world.preconditioned = make(cells * 8);
        world.product = make(cells * 8);
        world.partials = make(uint64_t{world.scene.PoolPages()} * 8);
        world.scalars = make(256);
        world.outflowTotal = make(cells * 4);
        world.amountNext = make(cells * 4);
        world.stats = make(256);
        world.runTops = make(uint64_t{world.scene.PoolPages()} * RUN_COLUMNS * 2 * 4);
        const ID3D12Resource* const buffers[] = {
            world.pages[0].Get(),   world.pages[1].Get(),      world.pageOf.Get(),        world.awakeList.Get(),
            world.etaRun.Get(),     world.velocity.Get(),      world.coefficients.Get(),  world.pressure.Get(),
            world.residual.Get(),   world.directions[0].Get(), world.directions[1].Get(), world.preconditioned.Get(),
            world.product.Get(),    world.partials.Get(),      world.scalars.Get(),       world.outflowTotal.Get(),
            world.amountNext.Get(), world.stats.Get(),         world.runTops.Get(),       world.listArgs.Get()};
        if (rng::any_of(buffers, [](const ID3D12Resource* buffer) { return buffer == nullptr; }))
            return std::unexpected("世界のバッファを作れない");

        world.store.emplace(BuildStore(world.scene));
        const std::vector<uint32_t>& bundle = world.store->BundleImage();
        world.pageStore = make(bundle.size() * 4);
        if (!world.pageStore || !Upload(context, world.pageStore.Get(), std::as_bytes(std::span(bundle))))
            return std::unexpected("器の置き場を作れない");

        const std::vector<uint32_t>& side = world.store->SideImage();
        world.pageSide = make(side.size() * 4);
        if (!world.pageSide || !Upload(context, world.pageSide.Get(), std::as_bytes(std::span(side))))
            return std::unexpected("ページの見出しを作れない");

        const std::vector<std::byte> pages = BuildPages(world.scene);
        const std::vector<uint32_t> pageOf = PageOfTable(world.scene);
        const std::vector<uint32_t> resident = ResidentListOf(world.scene);
        const uint64_t residentOffset = uint64_t{world.scene.PoolPages()} * 2 * 4;
        if (!Upload(context, world.pages[0].Get(), pages) || !Upload(context, world.pages[1].Get(), pages) ||
            !Upload(context, world.pageOf.Get(), std::as_bytes(std::span(pageOf))) ||
            !Upload(context, world.awakeList.Get(), std::as_bytes(std::span(resident)), residentOffset))
            return std::unexpected("初めの量を送れない");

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

        // 起きた全部の一覧(預かりを配る一覧は offset = DEPOSIT_ARGS_OFFSET)を Split が書いた引数で回す(T-1535 3 本目・4 本目)
        void DispatchAll(Entry entry, ID3D12Resource* listArgs, uint64_t offset = ALL_ARGS_OFFSET) {
            const auto variant = static_cast<uint32_t>(solve);
            list->SetPipelineState(context->pipelines[variant][static_cast<uint32_t>(entry)].Get());
            list->ExecuteIndirect(context->dispatchSignature.Get(), 1, listArgs, offset, nullptr, 0);

            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

        // 内側の版と境の版(interior の次)を Split が書いた引数で回す。同じパスの 2 つの半分なので間にバリアは要らない
        void Split(Entry interior, ID3D12Resource* listArgs) {
            const auto variant = static_cast<uint32_t>(solve);
            const auto index = static_cast<uint32_t>(interior);
            list->SetPipelineState(context->pipelines[variant][index].Get());
            list->ExecuteIndirect(context->dispatchSignature.Get(), 1, listArgs, 0, nullptr, 0);
            list->SetPipelineState(context->pipelines[variant][index + 1].Get());
            list->ExecuteIndirect(context->dispatchSignature.Get(), 1, listArgs, BORDER_ARGS_OFFSET, nullptr, 0);

            const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
            list->ResourceBarrier(1, &barrier);
        }

        void Constant(uint32_t value, uint32_t index) {
            list->SetComputeRoot32BitConstant(context->layout.RootConstantIndex(), value, index);
        }
    };

    // 一覧の引数を間接の引数の状態へ / UAV へ(Split が書く間だけ UAV)
    void TransitionArgs(const Recorder& recorder, const World& world, bool toIndirect) {
        const D3D12_RESOURCE_STATES uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const D3D12_RESOURCE_STATES indirect = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        const D3D12_RESOURCE_BARRIER barrier = gpu::Transition(world.listArgs.Get(), toIndirect ? uav : indirect,
                                                               toIndirect ? indirect : uav);
        recorder.list->ResourceBarrier(1, &barrier);
    }

    void BindDirections(const Recorder& recorder, const World& world, uint32_t iteration) {
        recorder.list->SetComputeRootUnorderedAccessView(9, world.directions[iteration % 2]->GetGPUVirtualAddress());
        recorder.list->SetComputeRootUnorderedAccessView(10,
                                                         world.directions[(iteration + 1) % 2]->GetGPUVirtualAddress());
    }

    void Bind(const Recorder& recorder, const World& world) {
        ID3D12GraphicsCommandList* list = recorder.list;
        list->SetComputeRootSignature(recorder.context->rootSignature.Get());
        ID3D12Resource* const buffers[UAV_COUNT] = {world.pages[world.readIndex].Get(),
                                                    world.pages[1 - world.readIndex].Get(),
                                                    world.pageOf.Get(),
                                                    world.awakeList.Get(),
                                                    world.etaRun.Get(),
                                                    world.velocity.Get(),
                                                    world.coefficients.Get(),
                                                    world.pressure.Get(),
                                                    world.residual.Get(),
                                                    world.directions[0].Get(),
                                                    world.directions[1].Get(),
                                                    world.preconditioned.Get(),
                                                    world.product.Get(),
                                                    world.partials.Get(),
                                                    world.scalars.Get(),
                                                    world.outflowTotal.Get(),
                                                    world.amountNext.Get(),
                                                    world.stats.Get(),
                                                    world.runTops.Get(),
                                                    world.pageStore.Get(),
                                                    world.pageSide.Get(),
                                                    world.listArgs.Get()};
        for (uint32_t slot = 0; slot < UAV_COUNT; ++slot)
            list->SetComputeRootUnorderedAccessView(slot, buffers[slot]->GetGPUVirtualAddress());

        const Scene& scene = world.scene;
        const float damp = static_cast<float>(1.0 - std::ldexp(1.0, -static_cast<int>(scene.frictionShift)));
        const uint32_t constants[ROOT_CONSTANTS] = {scene.pagesX,
                                                    scene.pagesY,
                                                    scene.pagesZ,
                                                    scene.ResidentCount(),
                                                    std::bit_cast<uint32_t>(static_cast<float>(scene.dx)),
                                                    std::bit_cast<uint32_t>(damp),
                                                    std::bit_cast<uint32_t>(WET_DEPTH_METERS),
                                                    0,
                                                    scene.PoolPages(),
                                                    LIQUID_ID,
                                                    WALL_ID,
                                                    recorder.context->flags,
                                                    world.tick};
        list->SetComputeRoot32BitConstants(recorder.context->layout.RootConstantIndex(), ROOT_CONSTANTS, constants, 0);
    }

    uint32_t ColumnGroups(const World& world) {
        return (world.scene.ColumnCount() + COLUMN_GROUP - 1) / COLUMN_GROUP;
    }

    void Reduce(Recorder& recorder, uint32_t mode) {
        recorder.Constant(mode, REDUCE_MODE_CONSTANT);
        recorder.Dispatch(Entry::Reduce, 1);
    }

    // 段の区切り(時刻): 予測 + 組み立て + 残差 / 解き / 面の速さ / 移し + オーバーフロー
    constexpr uint32_t STAGES = 4;
    constexpr const char* STAGE_NAMES[STAGES] = {"組み立て", "解き", "速さ", "移し"};

    void RecordTick(Recorder& recorder, World& world) {
        ID3D12Resource* const args = world.listArgs.Get();
        Bind(recorder, world);
        recorder.Stamp();

        // 器の一覧から起きたページを集めて内側と境に分ける(T-1535 2 本目・3 本目。全部の一覧のパスも間接の Dispatch で)
        // 時間幅を場所で変える時も眠る段の道具を使う(窓の決め = WakeList・進む待っていたページ = Wake・凍らせる = Sleep。T-1622)
        const bool frozenPages = (recorder.context->flags & (FLAG_SLEEP | FLAG_MULTIRATE)) != 0;
        if (frozenPages) {
            // 要求のあるページを起こし、面 E を戻して預かりを配る(T-1535 4 本目)
            recorder.Dispatch(Entry::WakeList, 1);
            TransitionArgs(recorder, world, true);
            recorder.DispatchAll(Entry::Wake, args, DEPOSIT_ARGS_OFFSET);
            TransitionArgs(recorder, world, false);
        }

        recorder.Dispatch(Entry::Split, 1);
        TransitionArgs(recorder, world, true);

        recorder.DispatchAll(Entry::Height, args);
        recorder.DispatchAll(Entry::Resolve, args);
        recorder.Split(Entry::PredictInterior, args);
        recorder.Split(Entry::AssembleInterior, args);
        BindDirections(recorder, world, 0);
        recorder.DispatchAll(Entry::Residual, args);
        Reduce(recorder, 0);
        recorder.Stamp();

        for (uint32_t iteration = 0; iteration < ITERATIONS; ++iteration) {
            BindDirections(recorder, world, iteration);
            recorder.DispatchAll(Entry::Direction, args);
            Reduce(recorder, 1);
            recorder.DispatchAll(Entry::Update, args);
            if (iteration + 1 < ITERATIONS)
                Reduce(recorder, 2);
            else if (recorder.context->recordResidual)
                Reduce(recorder, 3);
        }

        recorder.Stamp();
        recorder.Split(Entry::VelocityInterior, args);
        recorder.Stamp();

        recorder.DispatchAll(Entry::Outflow, args);
        recorder.Split(Entry::ApplyInterior, args);
        recorder.Dispatch(Entry::Settle, ColumnGroups(world));
        if ((recorder.context->flags & FLAG_SLEEP) != 0)
            recorder.DispatchAll(Entry::Quiet, args);  // 静かなティックを数える(T-1535 3 本目)
        if (frozenPages)
            recorder.DispatchAll(Entry::Sleep,
                                 args);  // 隣も静かなページを眠らせる(T-1535 5 本目・ADR-0637)・待つページを凍らせる
        TransitionArgs(recorder, world, false);
        recorder.Stamp();
        world.readIndex = 1 - world.readIndex;
        ++world.tick;
    }

    bool InitWorld(Context& context, World& world, Solve solve) {
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        // 初めは眠る段を回さない(Settle が変わった量を見出しへ置かない = 最初のティックの判定に混ざらない)
        const uint32_t flags = context.flags;
        context.flags &= ~FLAG_SLEEP;
        Recorder recorder{.context = &context, .list = list, .solve = solve};
        ID3D12Resource* const args = world.listArgs.Get();
        Bind(recorder, world);
        recorder.Dispatch(Entry::Split, 1);  // 起きた全部の一覧(T-1535 3 本目)
        TransitionArgs(recorder, world, true);
        recorder.DispatchAll(Entry::Capture, args);
        recorder.Dispatch(Entry::Settle, ColumnGroups(world));
        world.readIndex = 1 - world.readIndex;

        // 1 ティック遅れの η の比べの時も、初めの下端の値は同じティックで辿って置く(前のティックが無いので)
        context.flags &= ~FLAG_HEIGHT_LAGGED;
        Bind(recorder, world);
        recorder.DispatchAll(Entry::Height, args);
        recorder.DispatchAll(Entry::Resolve, args);
        TransitionArgs(recorder, world, false);
        context.flags = flags;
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
        std::vector<uint32_t> amounts;   // 世界のセルの順(Scene::Index)
        std::vector<std::byte> pages;    // 読みのページ(全部)
        std::vector<uint64_t> pressure;  // スクラッチ(everything の時)
        std::vector<float> etaRun;       // 局所の水面(everything の時・セルの番号の順。最後の段の初めの値)
        uint32_t lost = 0;
        uint32_t noSlot = 0;
        uint32_t fastFaces = 0;               // |v| dt / dx > 1 の面(初めからの累計)
        uint32_t wallJump = 0;                // 壁を飛び越えたオーバーフロー(量。初めからの累計)
        uint32_t boundaryFromFine = 0;        // レベルをまたぐ開き得る面を細かい側から見つけた数(累計。T-1536)
        uint32_t boundaryFromCoarse = 0;      // 同じく粗い側から(細かい面 4 つずつ)
        std::vector<uint32_t> coarseAmounts;  // レベル 1 のセルの量(Scene::CoarseIndex)
        std::vector<uint32_t> bundle;         // 器の置き場の束(2 レベルの時。T-1544)
        uint64_t fractionTotal = 0;           // 粗いセルの端数の和(細かい単位。B-1)
        uint32_t missingFields = 0;           // 器のフィールドが無く閉じた境目の面(累計。stats[6])
        float dotStart = 0;
        float dotEnd = 0;
    };

    template <typename T>
    T LoadAt(const std::vector<std::byte>& bytes, uint64_t offset) {
        T value{};
        std::memcpy(&value, &bytes[offset], sizeof(T));
        return value;
    }

    uint32_t LiquidAt(const Scene& scene, const std::vector<std::byte>& pages, uint32_t x, uint32_t y, uint32_t z) {
        const uint64_t ids = LoadAt<uint64_t>(pages, scene.Address(x, y, z, PLANE_A, 8));
        for (uint32_t slot = 0; slot < 8; ++slot) {
            if (((ids >> (slot * 8)) & 0xFF) == LIQUID_ID)
                return LoadAt<uint16_t>(pages, scene.Address(x, y, z, PLANE_B, 16) + slot * 2);
        }

        return 0;
    }

    // 器の像を読み戻した束で作り直す(フィールドの語を引くため)
    sim::CellPageStore StoreOf(const World& world, const std::vector<uint32_t>& bundle) {
        sim::CellPageStore store = *world.store;
        store.LoadImages(store.SideImage(), bundle);
        return store;
    }

    // 液体の枠の番号(無ければ 0。シェーダーの LiquidSlot)
    uint32_t LiquidSlotOf(uint64_t ids) {
        uint32_t slot = 0;
        for (uint32_t k = 0; k < 8; ++k) {
            if (((ids >> (k * 8)) & 0xFF) == LIQUID_ID)
                slot = k;
        }

        return slot;
    }

    // 粗いセルの端数の和(細かい単位。B-1 = セル × 8 枠 × u16 の液体の枠)
    uint64_t FractionTotal(const World& world, const Snapshot& snapshot) {
        using namespace bicameral::cell_page;
        const Scene& scene = world.scene;
        const sim::CellPageStore store = StoreOf(world, snapshot.bundle);
        uint64_t total = 0;
        for (uint32_t coarse = 0; coarse < scene.CoarsePageCount(); ++coarse) {
            const uint32_t slot = scene.PageCount() + coarse;
            if (store.FieldPage(CPS_FIELD_BOUNDARY_FRACTION, slot) == CPS_NO_PAGE)
                continue;

            for (uint32_t local = 0; local < PAGE_CELLS; ++local) {
                const uint64_t ids = LoadAt<uint64_t>(snapshot.pages,
                                                      uint64_t{slot} * PAGE_BYTES + PLANE_A + local * 8);
                const uint32_t liquidSlot = LiquidSlotOf(ids);
                const uint32_t word = store.FieldWord(CPS_FIELD_BOUNDARY_FRACTION, slot, local * 4 + liquidSlot / 2);
                total += (word >> ((liquidSlot & 1) * 16)) & 0xFFFFu;
            }
        }

        return total;
    }

    std::expected<Snapshot, std::string> ReadWorld(const Context& context, const World& world, bool everything) {
        const Scene& scene = world.scene;
        const uint64_t pageBytes = uint64_t{scene.PoolPages()} * PAGE_BYTES;
        const ComPtr<ID3D12Resource> pagesBack = gpu::CreateBuffer(context.device, pageBytes,
                                                                   gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> statsBack = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> scalarsBack = gpu::CreateBuffer(context.device, 256, gpu::BufferKind::Readback);
        const ComPtr<ID3D12Resource> pressureBack = everything
                                                        ? gpu::CreateBuffer(context.device, scene.CellCount() * 8,
                                                                            gpu::BufferKind::Readback)
                                                        : ComPtr<ID3D12Resource>{};
        const ComPtr<ID3D12Resource> etaBack = everything ? gpu::CreateBuffer(context.device, scene.CellCount() * 4,
                                                                              gpu::BufferKind::Readback)
                                                          : ComPtr<ID3D12Resource>{};
        const uint64_t bundleBytes = scene.Levels() == 2 ? world.store->BundleImage().size() * 4 : 0;
        const ComPtr<ID3D12Resource> bundleBack = bundleBytes != 0 ? gpu::CreateBuffer(context.device, bundleBytes,
                                                                                       gpu::BufferKind::Readback)
                                                                   : ComPtr<ID3D12Resource>{};
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!pagesBack || !statsBack || !scalarsBack || list == nullptr ||
            (everything && (!pressureBack || !etaBack)) || (bundleBytes != 0 && !bundleBack))
            return std::unexpected("読み戻しを作れない");

        if (bundleBytes != 0)
            list->CopyBufferRegion(bundleBack.Get(), 0, world.pageStore.Get(), 0, bundleBytes);

        list->CopyBufferRegion(pagesBack.Get(), 0, world.pages[world.readIndex].Get(), 0, pageBytes);
        list->CopyBufferRegion(statsBack.Get(), 0, world.stats.Get(), 0, 256);
        list->CopyBufferRegion(scalarsBack.Get(), 0, world.scalars.Get(), 0, 256);
        if (everything) {
            list->CopyBufferRegion(pressureBack.Get(), 0, world.pressure.Get(), 0, scene.CellCount() * 8);
            list->CopyBufferRegion(etaBack.Get(), 0, world.etaRun.Get(), 0, scene.CellCount() * 4);
        }
        if (!context.queue->ExecuteAndWait())
            return std::unexpected("読み戻しに失敗");

        Snapshot snapshot;
        snapshot.pages.resize(pageBytes);
        uint32_t stats[64] = {};
        uint32_t scalars[64] = {};
        bool read = gpu::ReadBuffer(pagesBack.Get(), snapshot.pages) &&
                    gpu::ReadBuffer(statsBack.Get(), std::as_writable_bytes(std::span(stats))) &&
                    gpu::ReadBuffer(scalarsBack.Get(), std::as_writable_bytes(std::span(scalars)));
        if (everything) {
            snapshot.pressure.resize(scene.CellCount());
            snapshot.etaRun.resize(scene.CellCount());
            read = read && gpu::ReadBuffer(pressureBack.Get(), std::as_writable_bytes(std::span(snapshot.pressure))) &&
                   gpu::ReadBuffer(etaBack.Get(), std::as_writable_bytes(std::span(snapshot.etaRun)));
        }

        if (bundleBytes != 0) {
            snapshot.bundle.resize(bundleBytes / 4);
            read = read && gpu::ReadBuffer(bundleBack.Get(), std::as_writable_bytes(std::span(snapshot.bundle)));
        }

        if (!read)
            return std::unexpected("読み戻せない");

        snapshot.amounts.assign(uint64_t{scene.X()} * scene.Y() * scene.Z(), 0);
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x)
                    snapshot.amounts[scene.Index(x, y, z)] = LiquidAt(scene, snapshot.pages, x, y, z);
            }
        }

        snapshot.coarseAmounts.assign(
            scene.Levels() == 1 ? 0 : uint64_t{scene.CoarseX()} * scene.CoarseY() * scene.CoarseZ() * PAGE_CELLS, 0);
        for (uint64_t index = 0; index < snapshot.coarseAmounts.size(); ++index) {
            const uint32_t sideX = scene.CoarseX() * 8;
            const uint32_t sideZ = scene.CoarseZ() * 8;
            const auto x = static_cast<uint32_t>(index % sideX);
            const auto z = static_cast<uint32_t>((index / sideX) % sideZ);
            const auto y = static_cast<uint32_t>(index / (uint64_t{sideX} * sideZ));
            const uint64_t ids = LoadAt<uint64_t>(snapshot.pages, scene.CoarseAddress(x, y, z, PLANE_A, 8));
            for (uint32_t slot = 0; slot < 8; ++slot) {
                if (((ids >> (slot * 8)) & 0xFF) == LIQUID_ID)
                    snapshot.coarseAmounts[index] = LoadAt<uint16_t>(
                        snapshot.pages, scene.CoarseAddress(x, y, z, PLANE_B, 16) + slot * 2);
            }
        }

        snapshot.lost = stats[0];
        snapshot.noSlot = stats[1];
        snapshot.fastFaces = stats[2];
        snapshot.wallJump = stats[3];
        snapshot.boundaryFromFine = stats[4];
        snapshot.boundaryFromCoarse = stats[5];
        snapshot.missingFields = stats[6];
        if (!snapshot.bundle.empty())
            snapshot.fractionTotal = FractionTotal(world, snapshot);
        snapshot.dotStart = std::bit_cast<float>(scalars[4]);
        snapshot.dotEnd = std::bit_cast<float>(scalars[5]);
        return snapshot;
    }

    uint64_t TotalAmount(const Snapshot& snapshot) {
        return std::accumulate(snapshot.amounts.begin(), snapshot.amounts.end(), uint64_t{snapshot.lost});
    }

    // 2 レベルの液体の総量(細かい単位 = 細かいセル + 粗いセル × 8 + 端数。T-1544)
    uint64_t FineUnitsTotal(const Snapshot& snapshot) {
        return TotalAmount(snapshot) +
               8 * std::accumulate(snapshot.coarseAmounts.begin(), snapshot.coarseAmounts.end(), uint64_t{0}) +
               snapshot.fractionTotal;
    }

    // 柱(z = 0 の行)の水面の高さ(m)
    std::vector<double> RowEta(const Scene& scene, const Snapshot& snapshot) {
        std::vector<double> eta(scene.X(), 0.0);
        for (uint32_t x = 0; x < scene.X(); ++x) {
            uint64_t sum = 0;
            for (uint32_t y = 0; y < scene.Y(); ++y)
                sum += snapshot.amounts[scene.Index(x, y, 0)];

            eta[x] = static_cast<double>(sum) * scene.dx / FULL;
        }

        return eta;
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

    // 縦の断面の定在波(z は一様)。周期 ÷ 理論・1 周期で残る・射影の外(最後の 1 周期・T-1454 表 1 の物差し)・総量
    struct WaveResult {
        double ratio = 0;
        double decay = 0;
        double others = 0;
        bool conserved = true;
        uint32_t noSlot = 0;
    };

    std::expected<WaveResult, std::string> RunWave(Context& context, Solve solve, uint32_t pagesX, uint32_t pagesY,
                                                   double wavelength, double depth, double amplitude) {
        Scene scene{.pagesX = pagesX, .pagesY = pagesY, .pagesZ = 1, .dx = 0.5, .frictionShift = 14, .listStride = 1};
        const double k = 2.0 * PI / wavelength;
        FillScene(scene, [&](double x, double) { return depth + amplitude * std::cos(k * x); });

        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");

        const double period = TheoryPeriod(wavelength, depth);
        const auto ticks = static_cast<uint32_t>(8.0 * period / TICK_SECONDS);
        const auto lastPeriod = static_cast<uint32_t>(period / TICK_SECONDS);
        std::vector<double> basis(scene.X());
        double basisNorm = 0;
        for (uint32_t x = 0; x < scene.X(); ++x) {
            basis[x] = std::cos(k * (x + 0.5) * scene.dx);
            basisNorm += basis[x] * basis[x];
        }

        WaveResult result;
        std::vector<double> modal;
        double othersSum = 0;
        uint32_t othersCount = 0;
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
            result.noSlot = snapshot->noSlot;

            std::vector<double> eta = RowEta(scene, *snapshot);
            double projection = 0;
            for (uint32_t x = 0; x < scene.X(); ++x) {
                eta[x] -= depth;
                projection += eta[x] * basis[x];
            }

            const double modeAmplitude = projection / basisNorm;
            modal.push_back(modeAmplitude);
            if (tick > 0 && tick + lastPeriod >= ticks) {
                double squares = 0;
                for (uint32_t x = 0; x < scene.X(); ++x)
                    squares += std::pow(eta[x] - modeAmplitude * basis[x], 2);

                othersSum += squares / scene.X();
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

        result.others = othersCount == 0 ? 0.0 : std::sqrt(othersSum / othersCount) / amplitude;
        return result;
    }

    std::expected<void, std::string> CheckWaves(Context& context, Solve solve) {
        const std::string name = SolveName(solve);
        context.flags = 0;
        auto wave = RunWave(context, solve, 2, 1, 8.0, 2.25, 0.05);
        if (!wave)
            return std::unexpected(wave.error());

        Expect(wave->conserved, std::format("{}: 定在波の液体の総量が毎ティックビット単位で同じ", name));
        Expect(wave->noSlot == 0, std::format("{}: 枠が足りず入れられない液体が無い", name));
        Expect(std::abs(wave->ratio - 1.0) < 0.1,
               std::format("{}: 定在波(0.5 m・深さ 2.25 m・λ 8 m)の周期 ÷ 理論 {:.4f}(±10 %)・1 周期で残る {:.4f}",
                           name, wave->ratio, wave->decay));

        for (const uint32_t probe : {FLAG_NO_CARRY}) {
            context.flags = probe;
            auto other = RunWave(context, solve, 2, 1, 8.0, 2.25, 0.05);
            if (!other)
                return std::unexpected(other.error());

            Log(Channel::Gpu, Level::Info, "記録 {}: 定在波 flags {} 周期 ÷ 理論 {:.4f}・1 周期で残る {:.4f}", name,
                probe, other->ratio, other->decay);
        }

        context.flags = FLAG_VELOCITY_F32;
        auto wide = RunWave(context, solve, 2, 1, 8.0, 2.25, 0.05);
        context.flags = 0;
        if (!wide)
            return std::unexpected(wide.error());

        Expect(std::abs(wave->ratio / wide->ratio - 1.0) <= 0.01 && std::abs(wave->decay / wide->decay - 1.0) <= 0.01,
               std::format("{}: 面の速さ f16 と f32 で周期 {:.4f} / {:.4f}・1 周期で残る {:.4f} / {:.4f}(±1 %)", name,
                           wave->ratio, wide->ratio, wave->decay, wide->decay));

        auto deep = RunWave(context, solve, 4, 9, 16.0, (64 - 0.5) * 0.5, 0.05);
        if (!deep)
            return std::unexpected(deep.error());

        context.flags = FLAG_NO_CARRY;
        auto deepPlain = RunWave(context, solve, 4, 9, 16.0, (64 - 0.5) * 0.5, 0.05);
        context.flags = 0;
        if (!deepPlain)
            return std::unexpected(deepPlain.error());

        Log(Channel::Gpu, Level::Info, "記録 {}: 深い水・移流なし 射影の外 {:.4f}・周期 ÷ 理論 {:.4f}", name,
            deepPlain->others, deepPlain->ratio);

        Expect(deep->conserved, std::format("{}: 深い水の液体の総量が毎ティックビット単位で同じ", name));
        Expect(deep->others <= 0.02,
               std::format("{}: 深い水(縦 64 セル・λ 16 m)の射影の外 {:.4f}(≤ 0.02)・周期 ÷ 理論 {:.4f}", name,
                           deep->others, deep->ratio));
        return {};
    }

    // 池が静まる(16 m・左 2 m / 右 1 m・摩擦の段 7・30 秒)
    std::expected<void, std::string> CheckPond(Context& context, Solve solve) {
        Scene scene{.pagesX = 4, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 3};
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
        bool conserved = true;
        std::vector<double> eta;
        for (uint32_t second = 0; second < 30; ++second) {
            if (auto run = RunTicks(context, *world, solve, 60, false); !run)
                return std::unexpected(run.error());

            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            conserved = conserved && TotalAmount(*snapshot) == startTotal;
            eta = RowEta(scene, *snapshot);
        }

        const auto [low, high] = rng::minmax_element(eta);
        const double mean = std::accumulate(eta.begin(), eta.end(), 0.0) / static_cast<double>(eta.size());
        const double spread = (*high - *low) / mean * 100.0;
        Expect(conserved, std::format("{}: 池の液体の総量が 30 秒の毎秒ビット単位で同じ", SolveName(solve)));
        Expect(spread < 2.0,
               std::format("{}: 池が静まる(30 秒後の柱の水の差 {:.3f} %・線 2 %)", SolveName(solve), spread));
        return {};
    }

    // 3 次元の波(縦 16 層)。columns × columns の柱
    Scene CostScene(uint32_t pagesSide, uint32_t listStride) {
        Scene scene{.pagesX = pagesSide,
                    .pagesY = 2,
                    .pagesZ = pagesSide,
                    .dx = 0.5,
                    .frictionShift = 14,
                    .listStride = listStride};
        const double k = 2.0 * PI / 8.0;
        FillScene(scene, [&](double x, double z) { return 6.25 + 0.2 * std::cos(k * x) * std::cos(k * z); });
        return scene;
    }

    // 2 回流してビット単位で同じ・一覧の順を変えても同じ(D-709・部分和はページの番号の位置)
    std::expected<void, std::string> CheckRepeat(Context& context, Solve solve) {
        Snapshot runs[3];
        const uint32_t strides[3] = {1, 1, 7};
        for (uint32_t run = 0; run < 3; ++run) {
            auto world = CreateWorld(context, CostScene(4, strides[run]));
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

            if (run == 0)
                Expect(TotalAmount(*start) == TotalAmount(*end),
                       std::format("{}: 3 次元の波(32×16×32)120 ティックの液体の総量がビット単位で同じ",
                                   SolveName(solve)));
            runs[run] = std::move(*end);
        }

        Expect(runs[0].pages == runs[1].pages && runs[0].pressure == runs[1].pressure,
               std::format("{}: 2 回流してページ(量・面の速さ・P の暖めた始まり)と P がビット単位で同じ",
                           SolveName(solve)));
        Expect(runs[0].pages == runs[2].pages && runs[0].pressure == runs[2].pressure,
               std::format("{}: ウェイクしている一覧の順を変えてもビット単位で同じ", SolveName(solve)));
        return {};
    }

    // ===== T-1477: 堤を抜く解析解と局所の水面の場面 =====

    // 局所の水面 η_run の CPU の参照(T-1454 §3 の定義を素直に。輪の上端・ページが無い所は無い = 全部のページがある場面だけ)
    // 1 つの柱(rows セル・辺 dx。amountAt(row)・wall(row))の y の η_run(T-1544: レベルごとに同じ式)
    double EtaRunColumn(uint32_t rows, double dx, const auto& amountAt, const auto& wall, uint32_t y) {
        // 満ち = 空きが濡れの線より薄い(シェーダーの IsFull と同じ)
        const auto wet = static_cast<uint32_t>(std::ceil(WET_DEPTH_METERS * FULL / dx));
        const auto full = [&](uint32_t row) {
            return amountAt(row) + wet > FULL;
        };
        // 連なりが通る = 満ち、または濡れていて上が満ち(シェーダーの RunPasses)
        const auto passes = [&](uint32_t row) {
            const bool upperFull = row + 1 < rows && !wall(row + 1) && full(row + 1);
            return !wall(row) && (full(row) || (amountAt(row) >= wet && upperFull));
        };
        if (!wall(y) && amountAt(y) == 0 && y > 0 && !wall(y - 1) && amountAt(y - 1) != 0 && !full(y - 1))
            return (y - 1 + static_cast<double>(amountAt(y - 1)) / FULL) * dx;

        double deficit = 0;  // 辿った満ちたセルの空き(m)
        for (uint32_t row = y; row < rows; ++row) {
            if (!passes(row))
                return (row + (wall(row) ? 0.0 : static_cast<double>(amountAt(row)) / FULL)) * dx - deficit;

            deficit += static_cast<double>(FULL - std::min(amountAt(row), FULL)) / FULL * dx;
        }

        return rows * dx - deficit;
    }

    double EtaRunReference(const Scene& scene, const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z) {
        const auto wall = [&](uint32_t row) {
            return !scene.walls.empty() && scene.walls[scene.Index(x, row, z)] != 0;
        };
        const auto amountAt = [&](uint32_t row) {
            return snapshot.amounts[scene.Index(x, row, z)];
        };
        return EtaRunColumn(scene.Y(), scene.dx, amountAt, wall, y);
    }

    // GPU の η_run(最後の段の初め = 1 つ前の状態)を、その状態の量から CPU の参照で作った値と比べる。最大の差(m)
    double EtaRunDifference(const Scene& scene, const Snapshot& before, const Snapshot& after) {
        double worst = 0;
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    const uint32_t coord = (x / 8) + scene.pagesX * ((z / 8) + scene.pagesZ * (y / 8));
                    const uint32_t local = ((z % 8) * 8 + (y % 8)) * 8 + (x % 8);
                    const double gpu = after.etaRun[uint64_t{scene.SlotOf(coord)} * PAGE_CELLS + local];
                    worst = std::max(worst, std::abs(gpu - EtaRunReference(scene, before, x, y, z)));
                }
            }
        }

        return worst;
    }

    // 堤を抜く 1 次元の解析解(T-1464 の dam.py と同じ。h1 = 0 は Ritter = 乾いた床・それ以外は Stoker = 濡れた床)
    constexpr double DAM_X = 20.0;

    struct Stoker {
        double h2 = 0;
        double shock = 0;
    };

    Stoker StokerMiddle(double h0, double h1) {
        const double c0 = std::sqrt(GRAVITY * h0);
        const auto residualOf = [&](double h2) {
            const double shock = std::sqrt(GRAVITY * h2 * (h2 + h1) / (2 * h1));
            return 2 * (c0 - std::sqrt(GRAVITY * h2)) - shock * (1 - h1 / h2);
        };
        double low = h1 * (1 + 1e-9);
        double high = h0;
        for (uint32_t step = 0; step < 200; ++step) {
            const double middle = 0.5 * (low + high);
            if ((residualOf(low) > 0) == (residualOf(middle) > 0))
                low = middle;
            else
                high = middle;
        }

        const double h2 = 0.5 * (low + high);
        return {.h2 = h2, .shock = std::sqrt(GRAVITY * h2 * (h2 + h1) / (2 * h1))};
    }

    double DamHeight(double x, double t, double h0, double h1) {
        const double c0 = std::sqrt(GRAVITY * h0);
        const double xi = (x - DAM_X) / t;
        const double rarefaction = std::pow(2 * c0 - xi, 2) / (9 * GRAVITY);
        if (xi < -c0)
            return h0;
        if (h1 <= 0)
            return xi < 2 * c0 ? rarefaction : 0.0;

        const Stoker middle = StokerMiddle(h0, h1);
        const double u2 = 2 * (c0 - std::sqrt(GRAVITY * middle.h2));
        if (xi < u2 - std::sqrt(GRAVITY * middle.h2))
            return rarefaction;

        return xi < middle.shock ? middle.h2 : h1;
    }

    // 右へ進む前: 水面が level を最後に越える所(線で補う)
    double FrontOf(const std::vector<double>& eta, double dx, double level) {
        for (size_t index = eta.size(); index-- > 0;) {
            if (eta[index] < level)
                continue;
            if (index + 1 >= eta.size())
                return (index + 0.5) * dx;

            return (index + 0.5 + (eta[index] - level) / (eta[index] - eta[index + 1])) * dx;
        }

        return 0;
    }

    struct DamResult {
        double front[3] = {};
        double shape[3] = {};
        bool conserved = true;
        uint64_t total = 0;           // 液体の総量(初め。T-1620 で端末をまたいで比べる)
        std::vector<double> lastEta;  // 最後の秒の水面(列ごと。T-1620)
    };

    std::expected<DamResult, std::string> RunDam(Context& context, Solve solve, double h0, double h1) {
        Scene scene{.pagesX = 13, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 14, .listStride = 5};
        FillScene(scene, [&](double x, double) { return x < DAM_X ? h0 : h1; });

        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");

        auto first = ReadWorld(context, *world, false);
        if (!first)
            return std::unexpected(first.error());

        const uint64_t startTotal = TotalAmount(*first);
        const double c0 = std::sqrt(GRAVITY * h0);
        const double level = h1 <= 0 ? 0.1 * h0 : 0.5 * (h1 + StokerMiddle(h0, h1).h2);
        const double speed = h1 <= 0 ? 2 * c0 - 3 * std::sqrt(0.1 * GRAVITY * h0) : StokerMiddle(h0, h1).shock;
        DamResult result;
        for (uint32_t second = 0; second < 3; ++second) {
            if (auto run = RunTicks(context, *world, solve, 60, false); !run)
                return std::unexpected(run.error());

            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            result.conserved = result.conserved && TotalAmount(*snapshot) == startTotal;
            const double t = second + 1.0;
            const std::vector<double> eta = RowEta(scene, *snapshot);
            double error = 0;
            double change = 0;
            for (uint32_t x = 0; x < scene.X(); ++x) {
                const double position = (x + 0.5) * scene.dx;
                const double analytic = DamHeight(position, t, h0, h1);
                error += std::abs(eta[x] - analytic);
                change += std::abs(analytic - (position < DAM_X ? h0 : h1));
            }

            result.front[second] = (FrontOf(eta, scene.dx, level) - DAM_X) / (speed * t);
            result.shape[second] = error / change;
            result.lastEta = eta;
        }

        result.total = startTotal;

        return result;
    }

    std::expected<void, std::string> CheckDam(Context& context, Solve solve) {
        const std::string name = SolveName(solve);
        const double lows[] = {0.0, 0.1, 0.5};
        for (const double h1 : lows) {
            auto dam = RunDam(context, solve, 1.0, h1);
            if (!dam)
                return std::unexpected(dam.error());

            const std::string kind = h1 <= 0 ? std::string("Ritter(乾いた床)") : std::format("Stoker h1 {}", h1);
            Expect(dam->conserved, std::format("{}: 堤 {} の液体の総量が毎秒ビット単位で同じ", name, kind));
            Expect(std::abs(dam->front[1] - 1) <= 0.1 && std::abs(dam->front[2] - 1) <= 0.1 && dam->shape[2] <= 0.15,
                   std::format("{}: 堤 {}(h0 1 m・0.5 m)前 ÷ 解析解 1/2/3 秒 {:.3f}/{:.3f}/{:.3f}(2・3 秒 ±10 %)・"
                               "形の誤差 {:.3f}/{:.3f}/{:.3f}(3 秒 ≤ 0.15)",
                               name, kind, dam->front[0], dam->front[1], dam->front[2], dam->shape[0], dam->shape[1],
                               dam->shape[2]));
        }

        // 比べ: 移流なし(T-1476 の形。T-1464 の CPU では前 0.77 倍)
        const uint32_t flags = context.flags;
        context.flags = flags | FLAG_NO_CARRY;
        auto plain = RunDam(context, solve, 1.0, 0.0);
        context.flags = flags;
        if (!plain)
            return std::unexpected(plain.error());

        Log(Channel::Gpu, Level::Info,
            "記録 {}: 堤 Ritter・移流なし 前 ÷ 解析解 1/2/3 秒 {:.3f}/{:.3f}/{:.3f}・形 {:.3f}/{:.3f}/{:.3f}", name,
            plain->front[0], plain->front[1], plain->front[2], plain->shape[0], plain->shape[1], plain->shape[2]);
        return {};
    }

    // --- 局所の水面の場面 ---
    float HalfToFloat(uint16_t bits) {
        const uint32_t sign = (bits >> 15) & 1u;
        const uint32_t exponent = (bits >> 10) & 0x1Fu;
        const uint32_t mantissa = bits & 0x3FFu;
        float magnitude = 0;
        if (exponent == 0)
            magnitude = std::ldexp(static_cast<float>(mantissa), -24);
        else if (exponent < 31)
            magnitude = std::ldexp(static_cast<float>(mantissa | 0x400u), static_cast<int>(exponent) - 25);
        else
            magnitude = INFINITY;

        return sign != 0 ? -magnitude : magnitude;
    }

    // セル (x, y, z) の +y の面の速さ(面 E の f16)
    float UpwardVelocity(const Scene& scene, const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z) {
        return HalfToFloat(LoadAt<uint16_t>(snapshot.pages, scene.Address(x, y, z, PLANE_E, 8) + 2));
    }

    uint32_t WetUnits(const Scene& scene) {
        return static_cast<uint32_t>(std::ceil(WET_DEPTH_METERS * FULL / scene.dx));
    }

    // 柱の [yBegin, yEnd) で一番上の液体のあるセルの水面(m。無ければ yBegin の下端)
    double TopSurface(const Scene& scene, const Snapshot& snapshot, uint32_t x, uint32_t z, uint32_t yBegin,
                      uint32_t yEnd) {
        for (uint32_t y = yEnd; y-- > yBegin;) {
            const uint32_t amount = snapshot.amounts[scene.Index(x, y, z)];
            if (amount >= WetUnits(scene))  // 線より薄い膜は水面に数えない
                return (y + static_cast<double>(amount) / FULL) * scene.dx;
        }

        return yBegin * scene.dx;
    }

    void MarkWalls(Scene& scene, const auto& isWall) {
        scene.walls.assign(scene.amounts.size(), 0);
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    if (!isWall(x, y, z))
                        continue;

                    scene.walls[scene.Index(x, y, z)] = 1;
                    scene.amounts[scene.Index(x, y, z)] = 0;
                }
            }
        }
    }

    // ① 滝: 32 m × 16 m × 4 m。台地(高さ 13 m)の溜め(深さ 2.5 m)が堰の切り欠き(幅 1 m・水深 1.5 m)から崖を落ち、
    // 下の滝つぼ(初め 1 m)へ 60 秒。落差 約 14 → 10 m
    constexpr uint32_t FALL_LIP_X = 39;
    constexpr uint32_t FALL_PLATEAU_Y = 26;
    constexpr uint32_t FALL_NOTCH_Y = 28;

    Scene WaterfallScene() {
        Scene scene{.pagesX = 8, .pagesY = 4, .pagesZ = 1, .dx = 0.5, .frictionShift = 14, .listStride = 3};
        scene.amounts.assign(uint64_t{scene.X()} * scene.Y() * scene.Z(), 0);
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    const bool reservoir = x < FALL_LIP_X && y >= FALL_PLATEAU_Y && y < 31;
                    const bool pool = x > FALL_LIP_X && y < 2;
                    scene.amounts[scene.Index(x, y, z)] = reservoir || pool ? FULL : 0;
                }
            }
        }

        MarkWalls(scene, [](uint32_t x, uint32_t y, uint32_t z) {
            const bool notch = (z == 3 || z == 4) && y >= FALL_NOTCH_Y;
            return (x < FALL_LIP_X && y < FALL_PLATEAU_Y) || (x == FALL_LIP_X && (y < FALL_PLATEAU_Y || !notch));
        });
        return scene;
    }

    struct SceneRecord {
        bool conserved = true;
        uint32_t lost = 0;
        uint32_t noSlot = 0;
        uint32_t fastFaces = 0;
        uint32_t wallJump = 0;
        std::vector<double> series[12];  // 場面ごとの毎秒の記録
    };

    // 毎秒の記録を取りながら流す
    template <typename Sample>
    std::expected<SceneRecord, std::string> RunScene(Context& context, Solve solve, const Scene& scene,
                                                     uint32_t seconds, uint32_t ticksPerSample, Sample sample) {
        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");

        auto first = ReadWorld(context, *world, false);
        if (!first)
            return std::unexpected(first.error());

        SceneRecord record;
        const uint64_t startTotal = TotalAmount(*first);
        sample(*first, record);
        for (uint32_t step = 0; step < seconds; ++step) {
            if (auto run = RunTicks(context, *world, solve, ticksPerSample, false); !run)
                return std::unexpected(run.error());

            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            record.conserved = record.conserved && TotalAmount(*snapshot) == startTotal;
            record.lost = snapshot->lost;
            record.noSlot = snapshot->noSlot;
            record.fastFaces = snapshot->fastFaces;
            record.wallJump = snapshot->wallJump;
            sample(*snapshot, record);
        }

        return record;
    }

    // セル (x, y, z) の軸 axis の + 側の面の速さ(面 E の f16)
    float FaceVelocity(const Scene& scene, const Snapshot& snapshot, uint32_t x, uint32_t y, uint32_t z,
                       uint32_t axis) {
        return HalfToFloat(LoadAt<uint16_t>(snapshot.pages, scene.Address(x, y, z, PLANE_E, 8) + axis * 2));
    }

    // 柱の下から満ちたセル(空きが濡れの線より薄い)を辿った水面(m)= 滝つぼの本当の水面(落ちている幕を水面に数えない。T-1506)
    double RunSurface(const Scene& scene, const Snapshot& snapshot, uint32_t x, uint32_t z) {
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            const uint32_t amount = snapshot.amounts[scene.Index(x, y, z)];
            if (amount + WetUnits(scene) <= FULL)
                return (y + static_cast<double>(amount) / FULL) * scene.dx;
        }

        return scene.Y() * scene.dx;
    }

    // 速い面(|v| dt / dx > 1・どちらかのセルが濡れている)を軸ごとに数える。[0..2] 軸ごと・[3] 縦の面の |v| の最大(m/s)
    std::array<double, 4> FastFaces(const Scene& scene, const Snapshot& snapshot) {
        std::array<double, 4> found{};
        const double limit = scene.dx / TICK_SECONDS;
        const uint32_t wet = WetUnits(scene);
        const uint32_t size[3] = {scene.X(), scene.Y(), scene.Z()};
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    for (uint32_t axis = 0; axis < 3; ++axis) {
                        const uint32_t p[3] = {x, y, z};
                        if (p[axis] + 1 >= size[axis])
                            continue;

                        const uint32_t nx = x + (axis == 0), ny = y + (axis == 1), nz = z + (axis == 2);
                        const bool wetFace = snapshot.amounts[scene.Index(x, y, z)] >= wet ||
                                             snapshot.amounts[scene.Index(nx, ny, nz)] >= wet;
                        const double speed = std::abs(FaceVelocity(scene, snapshot, x, y, z, axis));
                        if (!wetFace)
                            continue;

                        found[axis] += speed > limit ? 1.0 : 0.0;
                        if (axis == 1)
                            found[3] = std::max(found[3], speed);
                    }
                }
            }
        }

        return found;
    }

    // 滝の毎秒: [0] 宙(崖の外・高さ 6〜13 m)の液体の量(セル)・[1] 宙で止まったセル(濡れていて下の面の速さ > −0.5 m/s・下が満ちていない)・
    // [2] 滝つぼの水面の差(落ち口から 2 m より先の柱・一番上の濡れたセル = T-1477 の測り方・m)・
    // [3] 速い面(横)・[4] 速い面(縦)・[5] 縦の面の |v| の最大(m/s)・[6] 滝つぼの水面の差(下から満ちたセルを辿る・m)・
    // [7] 宙で止まったセルのうち崖に接する所(x = 落ち口 + 1)・
    // [8] 高さ 6.5 m の面の下向きの速さの最大 ÷ 溜めの水面からのベルヌーイ √(2 g Δh)・
    // [9] 2 秒以上同じ量のまま宙に残る濡れたセル(T-1477 の合格の線の測り)・
    // [10] 滝つぼの水面の差(下から辿る・幕が着く所 ±2 m を除く。着く所 = 高さ 2〜6 m の宙の水が一番多い x)・[11] 着く所の x(m・落ち口から)
    std::expected<SceneRecord, std::string> RunWaterfall(Context& context, Solve solve) {
        const Scene scene = WaterfallScene();
        const uint32_t wet = WetUnits(scene);
        std::vector<uint32_t> earlier[2];
        uint32_t heldShown = 0;
        return RunScene(context, solve, scene, 60, 60, [&](const Snapshot& snapshot, SceneRecord& record) {
            constexpr uint32_t SPEED_Y = 12;  // +y の面 = 高さ 6.5 m
            double fall = 0;
            double held = 0;
            std::vector<double> landing(scene.X(), 0.0);
            std::vector<double> runs(scene.X() * scene.Z(), 0.0);
            double air = 0;
            double stuck = 0;
            double stuckCliff = 0;
            double low = 1e9;
            double high = -1e9;
            double runLow = 1e9;
            double runHigh = -1e9;
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = FALL_LIP_X + 1; x < scene.X(); ++x) {
                    for (uint32_t y = 12; y < FALL_PLATEAU_Y; ++y) {
                        const uint32_t amount = snapshot.amounts[scene.Index(x, y, z)];
                        air += static_cast<double>(amount) / FULL;
                        const bool belowFull = snapshot.amounts[scene.Index(x, y - 1, z)] >= FULL;
                        const bool stops = amount >= wet && !belowFull &&
                                           UpwardVelocity(scene, snapshot, x, y - 1, z) > -0.5f;
                        stuck += stops ? 1.0 : 0.0;
                        stuckCliff += stops && x == FALL_LIP_X + 1 ? 1.0 : 0.0;
                        const uint64_t index = scene.Index(x, y, z);
                        const bool same = !earlier[1].empty() && earlier[0][index] == amount &&
                                          earlier[1][index] == amount;
                        held += amount >= wet && same ? 1.0 : 0.0;
                        if (amount >= wet && same && heldShown < 6) {
                            ++heldShown;
                            Log(Channel::Gpu, Level::Info,
                                "記録 宙に残るセル ({}, {}, {}) 量 {}・下 {}・上 {}・下の面の速さ {:.3f} m/s・横 {}/{}",
                                x, y, z, amount, snapshot.amounts[scene.Index(x, y - 1, z)],
                                snapshot.amounts[scene.Index(x, y + 1, z)],
                                UpwardVelocity(scene, snapshot, x, y - 1, z),
                                x + 1 < scene.X() ? snapshot.amounts[scene.Index(x + 1, y, z)] : 0u,
                                snapshot.amounts[scene.Index(x - 1, y, z)]);
                        }
                    }

                    const double run = RunSurface(scene, snapshot, x, z);
                    runs[x + scene.X() * z] = run;
                    for (uint32_t y = 4; y < 12; ++y) {
                        if ((y + 1) * scene.dx > run)
                            landing[x] += static_cast<double>(snapshot.amounts[scene.Index(x, y, z)]) / FULL;
                    }

                    if (snapshot.amounts[scene.Index(x, SPEED_Y, z)] >= wet ||
                        snapshot.amounts[scene.Index(x, SPEED_Y + 1, z)] >= wet)
                        fall = std::max(fall, -static_cast<double>(FaceVelocity(scene, snapshot, x, SPEED_Y, z, 1)));

                    if (x >= FALL_LIP_X + 5) {
                        const double surface = TopSurface(scene, snapshot, x, z, 0, 12);
                        low = std::min(low, surface);
                        high = std::max(high, surface);
                        runLow = std::min(runLow, run);
                        runHigh = std::max(runHigh, run);
                    }
                }
            }

            const auto fast = FastFaces(scene, snapshot);
            record.series[0].push_back(air);
            record.series[1].push_back(stuck);
            record.series[2].push_back(high - low);
            record.series[3].push_back(fast[0] + fast[2]);
            record.series[4].push_back(fast[1]);
            record.series[5].push_back(fast[3]);
            record.series[6].push_back(runHigh - runLow);
            record.series[7].push_back(stuckCliff);
            const double reservoir = TopSurface(scene, snapshot, 20, 4, FALL_PLATEAU_Y, scene.Y());
            const double head = reservoir - (SPEED_Y + 1) * scene.dx;
            record.series[8].push_back(head > 0 ? fall / std::sqrt(2.0 * GRAVITY * head) : 0.0);
            record.series[9].push_back(held);
            const uint32_t land = static_cast<uint32_t>(
                std::max_element(landing.begin() + FALL_LIP_X + 1, landing.end()) - landing.begin());
            double farLow = 1e9;
            double farHigh = -1e9;
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = FALL_LIP_X + 5; x < scene.X(); ++x) {
                    if (x + 4 >= land && x <= land + 4)
                        continue;

                    farLow = std::min(farLow, runs[x + scene.X() * z]);
                    farHigh = std::max(farHigh, runs[x + scene.X() * z]);
                }
            }

            record.series[10].push_back(farHigh > farLow ? farHigh - farLow : 0.0);
            record.series[11].push_back((land - FALL_LIP_X - 0.5) * scene.dx);
            earlier[1] = std::move(earlier[0]);
            earlier[0] = snapshot.amounts;
        });
    }

    // ③ 宙の塊: 16 m × 8 m × 4 m の池(1 m)の上 5〜7 m に 4 m × 2 m の塊。1/10 秒ごと 60 回:
    // [0] 宙(高さ 2 m 以上)の量・[1] 宙の液体の重心の高さ(m)・[2] 池の水面の差(m)
    std::expected<SceneRecord, std::string> RunBlob(Context& context, Solve solve, uint32_t samples,
                                                    uint32_t ticksPerSample) {
        Scene scene{.pagesX = 4, .pagesY = 2, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 3};
        scene.amounts.assign(uint64_t{scene.X()} * scene.Y() * scene.Z(), 0);
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    const bool blob = x >= 12 && x < 20 && y >= 10 && y < 14;
                    scene.amounts[scene.Index(x, y, z)] = y < 2 || blob ? FULL : 0;
                }
            }
        }

        return RunScene(
            context, solve, scene, samples, ticksPerSample, [&](const Snapshot& snapshot, SceneRecord& record) {
                double air = 0;
                double moment = 0;
                double low = 1e9;
                double high = -1e9;
                for (uint32_t z = 0; z < scene.Z(); ++z) {
                    for (uint32_t x = 0; x < scene.X(); ++x) {
                        for (uint32_t y = 4; y < scene.Y(); ++y) {
                            const double amount = static_cast<double>(snapshot.amounts[scene.Index(x, y, z)]) / FULL;
                            air += amount;
                            moment += amount * (y + 0.5) * scene.dx;
                        }

                        const double surface = TopSurface(scene, snapshot, x, z, 0, scene.Y());
                        low = std::min(low, surface);
                        high = std::max(high, surface);
                    }
                }

                record.series[0].push_back(air);
                record.series[1].push_back(air > 0 ? moment / air : 0.0);
                record.series[2].push_back(high - low);
            });
    }

    constexpr double PLATE_FILM_METERS = 0.05;  // 板の上に残る膜(セルの 1 割。これより薄い水は水面に数えない)

    // ② 張り出しの下の水路: 16 m × 8 m × 4 m。x 6〜10 m の高さ 2〜2.5 m に天井(壁)。左 x < 6 m の水 left m・右 right m から 30 秒。
    // 毎秒 [0] 水面の差(張り出しの下は天井の下・天井より上に水があれば天井の上の水面。m)・[1] 平均の水面(m)・[2] 天井の下の空気(セル)・
    // [3] 天井の板の上の水(セル)・[4] 水面の差(張り出しの下はいつも天井の下の水面 = 板の上の水を数えない。m)・[5] その平均(m)。
    // [0] の張り出しの下は、板の上の水が膜(PLATE_FILM_METERS)より厚ければ板の上の水面・薄ければ天井の下の水面(T-1506: 板の上に残る数 mm の
    // 膜を水面に数えていたのが T-1477 の 39 % の根)
    std::expected<SceneRecord, std::string> RunOverhang(Context& context, Solve solve, double left, double right) {
        Scene scene{.pagesX = 4, .pagesY = 2, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 3};
        FillScene(scene, [&](double x, double) { return x < 6.0 ? left : right; });
        const auto under = [](uint32_t x) {
            return x >= 12 && x < 20;
        };
        MarkWalls(scene, [&](uint32_t x, uint32_t y, uint32_t) { return y == 4 && under(x); });
        return RunScene(context, solve, scene, 30, 60, [&](const Snapshot& snapshot, SceneRecord& record) {
            double low = 1e9;
            double high = -1e9;
            double sum = 0;
            double air = 0;
            double plate = 0;
            double belowLow = 1e9;
            double belowHigh = -1e9;
            double belowSum = 0;
            uint32_t count = 0;
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    double surface = TopSurface(scene, snapshot, x, z, 0, scene.Y());
                    double below = surface;
                    if (under(x)) {
                        const double above = TopSurface(scene, snapshot, x, z, 5, scene.Y());
                        below = TopSurface(scene, snapshot, x, z, 0, 4);
                        surface = above > 5 * scene.dx + PLATE_FILM_METERS ? above : below;
                        for (uint32_t y = 0; y < 4; ++y)
                            air += 1.0 - static_cast<double>(snapshot.amounts[scene.Index(x, y, z)]) / FULL;
                        for (uint32_t y = 5; y < scene.Y(); ++y)
                            plate += static_cast<double>(snapshot.amounts[scene.Index(x, y, z)]) / FULL;
                    }

                    low = std::min(low, surface);
                    high = std::max(high, surface);
                    sum += surface;
                    belowLow = std::min(belowLow, below);
                    belowHigh = std::max(belowHigh, below);
                    belowSum += below;
                    ++count;
                }
            }

            record.series[0].push_back(high - low);
            record.series[1].push_back(sum / count);
            record.series[2].push_back(air);
            record.series[3].push_back(plate);
            record.series[4].push_back(belowHigh - belowLow);
            record.series[5].push_back(belowSum / count);
            double excess = 0;
            for (const uint32_t amount : snapshot.amounts)
                excess += amount > FULL ? static_cast<double>(amount - FULL) / FULL : 0.0;
            record.series[6].push_back(excess);
        });
    }

    double MaxFrom(const std::vector<double>& values, size_t begin) {
        double best = 0;
        for (size_t index = begin; index < values.size(); ++index)
            best = std::max(best, values[index]);

        return best;
    }

    // η_run を CPU の参照と比べる(定在波・滝・張り出し。初めと 30 ティック後)
    std::expected<double, std::string> HeightReferenceGap(Context& context, Solve solve, const Scene& scene) {
        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");

        double worst = 0;
        for (const uint32_t ticks : {0u, 30u}) {
            if (auto run = RunTicks(context, *world, solve, ticks, false); !run)
                return std::unexpected(run.error());

            auto before = ReadWorld(context, *world, false);
            if (auto run = RunTicks(context, *world, solve, 1, false); !run)
                return std::unexpected(run.error());

            auto after = ReadWorld(context, *world, true);
            if (!before || !after)
                return std::unexpected("読み戻せない");

            worst = std::max(worst, EtaRunDifference(scene, *before, *after));
        }

        return worst;
    }

    std::expected<void, std::string> CheckHeightReference(Context& context, Solve solve) {
        Scene wave{.pagesX = 2, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 14, .listStride = 1};
        FillScene(wave, [](double x, double) { return 2.25 + 0.05 * std::cos(2.0 * PI / 8.0 * x); });
        Scene channel{.pagesX = 4, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 3};
        FillScene(channel, [](double x, double) { return x < 6.0 ? 4.0 : 2.0; });
        MarkWalls(channel, [](uint32_t x, uint32_t y, uint32_t) { return y == 4 && x >= 12 && x < 20; });
        Scene deep{.pagesX = 4, .pagesY = 9, .pagesZ = 1, .dx = 0.5, .frictionShift = 14, .listStride = 5};
        FillScene(deep, [](double x, double) { return 31.75 + 0.05 * std::cos(2.0 * PI / 16.0 * x); });
        const Scene scenes[] = {wave, WaterfallScene(), channel, deep};
        const char* names[] = {"定在波", "滝", "張り出し", "深い水"};
        for (uint32_t index = 0; index < 4; ++index) {
            for (const uint32_t flags : {0u, FLAG_HEIGHT_LAGGED}) {
                context.flags = flags;
                auto gap = HeightReferenceGap(context, solve, scenes[index]);
                context.flags = 0;
                if (!gap)
                    return std::unexpected(gap.error());

                const bool exact = flags == 0;
                if (exact)
                    Expect(*gap < 1e-4, std::format("{}: 局所の水面 η_run が CPU の参照と合う({} 最大の差 {:.2e} m)",
                                                    SolveName(solve), names[index], *gap));
                else
                    Log(Channel::Gpu, Level::Info, "記録 {}: η_run 1 ティック遅れ {} CPU の参照との最大の差 {:.3f} m",
                        SolveName(solve), names[index], *gap);
            }
        }

        return {};
    }

    void LogWaterfall(const std::string& name, const char* label, const SceneRecord& fall) {
        Log(Channel::Gpu, Level::Info,
            "記録 {}: 滝 {} 宙の量(セル)10/30/60 秒 {:.1f}/{:.1f}/{:.1f}・宙で止まったセル 最大 {:.0f}(崖に接する所 "
            "{:.0f})・"
            "滝つぼの水面の差 一番上の濡れ 最大 {:.3f} m / 下から辿る 最大 {:.3f} m(5 秒から)・60 秒 {:.3f} / {:.3f} "
            "m・"
            "速い面の累計 {}・速い面(横/縦)最大 {:.0f}/{:.0f}・縦の |v| 最大 {:.1f} m/s・"
            "6.5 m の落ちる速さ ÷ ベルヌーイ 5/10/30 秒 {:.2f}/{:.2f}/{:.2f}・2 秒同じ量で宙に残るセル 最大 {:.0f}・"
            "着く所 5/30 秒 {:.1f}/{:.1f} m・着く所 ±2 m を除く滝つぼの水面の差 最大 {:.3f} m(5 秒から)・60 秒 {:.3f} "
            "m",
            name, label, fall.series[0][10], fall.series[0][30], fall.series[0][60], MaxFrom(fall.series[1], 3),
            MaxFrom(fall.series[7], 3), MaxFrom(fall.series[2], 5), MaxFrom(fall.series[6], 5), fall.series[2][60],
            fall.series[6][60], fall.fastFaces, MaxFrom(fall.series[3], 0), MaxFrom(fall.series[4], 0),
            MaxFrom(fall.series[5], 0), fall.series[8][5], fall.series[8][10], fall.series[8][30],
            MaxFrom(fall.series[9], 2), fall.series[11][5], fall.series[11][30], MaxFrom(fall.series[10], 5),
            fall.series[10][60]);
        std::string seconds;
        for (const uint32_t second : {1u, 2u, 3u, 5u, 10u, 20u, 30u, 60u})
            seconds += std::format(" {}s 宙 {:.1f}・止 {:.0f}・縦 {:.1f}・速 {:.0f}/{:.0f};", second,
                                   fall.series[0][second], fall.series[1][second], fall.series[5][second],
                                   fall.series[3][second], fall.series[4][second]);
        Log(Channel::Gpu, Level::Info, "記録 {}: 滝 {} 毎秒:{}", name, label, seconds);
    }

    // T-1527 の切り分け: 宙の濡れたセル(量 amount)の下に濡れていない水(below)。1 ティックごとに量と下の面の速さを記録する
    std::expected<void, std::string> TraceFilm(Context& context, Solve solve, uint32_t amount, uint32_t below) {
        Scene scene{.pagesX = 2, .pagesY = 2, .pagesZ = 1, .dx = 0.5, .frictionShift = 14, .listStride = 1};
        scene.amounts.assign(uint64_t{scene.X()} * scene.Y() * scene.Z(), 0);
        scene.amounts[scene.Index(4, 10, 4)] = amount;
        scene.amounts[scene.Index(4, 9, 4)] = below;
        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");

        std::string trace;
        for (uint32_t tick = 0; tick < 12; ++tick) {
            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            trace += std::format(" {}: 量 {}/{}/{}・面 {:.3f}/{:.3f};", tick, snapshot->amounts[scene.Index(4, 10, 4)],
                                 snapshot->amounts[scene.Index(4, 9, 4)], snapshot->amounts[scene.Index(4, 8, 4)],
                                 UpwardVelocity(scene, *snapshot, 4, 9, 4), UpwardVelocity(scene, *snapshot, 4, 8, 4));
            if (auto run = RunTicks(context, *world, solve, 1, false); !run)
                return std::unexpected(run.error());
        }

        Log(Channel::Gpu, Level::Info, "記録 膜(量 {}・下 {})(上/下/その下・下の面/その下の面):{}", amount, below,
            trace);
        return {};
    }

    // 上端の溢れ(T-1534): 16 m × 4 m × 4 m(高さは 1 ページ = 4 m)。左半分は上端まで満ち・右半分は空で 10 秒。上端で溢れた量を失わないか
    std::expected<void, std::string> CheckTopOverflow(Context& context, Solve solve) {
        const std::string name = SolveName(solve);
        const uint32_t flags = context.flags;
        for (const uint32_t probe : {0u, FLAG_OVERFLOW_JUMP}) {
            Scene scene{.pagesX = 4, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 3};
            FillScene(scene, [](double x, double) { return x < 8.0 ? 4.0 : 0.0; });
            context.flags = flags | probe;
            auto record = RunScene(context, solve, scene, 10, 60, [](const Snapshot&, SceneRecord&) {});
            context.flags = flags;
            if (!record)
                return std::unexpected(record.error());

            if (probe == 0)
                Expect(record->conserved && record->lost == 0,
                       std::format("{}: 上端まで満ちた水が崩れる 10 秒で総量が同じ・上端から失った量 {}(0。T-1534)",
                                   name, record->lost));
            else
                Log(Channel::Gpu, Level::Info, "記録 {}: 上端の溢れ flags {} 上端から失った量 {} 単位", name, probe,
                    record->lost);
        }

        return {};
    }

    // --- ページの表のレベル(T-1536)---
    // 16 m × 8 m × 8 m。左 8 m はレベル 0(0.5 m・ページ 2 × 2 × 2)・右 8 m はレベル 1(1 m・ページ 1)。
    // 左は波(深さ 3 m)・右は斜めの水面(1〜2 m)。wall = レベル 0 の右端の列を壁にする(境目の面はすべて閉じる)。
    // 確かめ: レベルごとの量が毎秒厳密(境目の面はまだ閉じている = T-1544)・境目の面を細かい側と粗い側から同じ数(256 × ティック)見つける
    Scene LevelScene(bool wall) {
        Scene scene{.pagesX = 4, .pagesY = 2, .pagesZ = 2, .dx = 0.5, .frictionShift = 7, .listStride = 3};
        scene.coarseFromPageX = 2;
        FillScene(scene, [](double x, double) { return x < 8.0 ? 3.0 + 0.5 * std::cos(2.0 * PI / 8.0 * x) : 0.0; });
        const uint32_t sideX = scene.CoarseX() * 8;
        const uint32_t sideY = scene.CoarseY() * 8;
        const uint32_t sideZ = scene.CoarseZ() * 8;
        scene.coarseAmounts.assign(uint64_t{sideX} * sideY * sideZ, 0);
        for (uint32_t z = 0; z < sideZ; ++z) {
            for (uint32_t x = sideX / 2; x < sideX; ++x) {
                const double height = 1.0 + (x + 0.5 - sideX / 2) / 8.0;  // 1 m 単位のセル: 1〜2 m
                for (uint32_t y = 0; y < sideY; ++y) {
                    const double fill = std::clamp(height - y, 0.0, 1.0);
                    scene.coarseAmounts[scene.CoarseIndex(x, y, z)] = static_cast<uint32_t>(std::lround(fill * FULL));
                }
            }
        }

        if (wall)
            MarkWalls(scene, [&](uint32_t x, uint32_t, uint32_t) { return x == scene.coarseFromPageX * 8 - 1; });

        return scene;
    }

    std::expected<void, std::string> CheckLevels(Context& context, Solve solve) {
        const std::string name = SolveName(solve);
        constexpr uint32_t SECONDS = 5;
        constexpr uint32_t BOUNDARY_FACES = 256;  // 細かい面 16 × 16(粗いセル 8 × 8 × 4)
        for (const bool wall : {true, false}) {
            const Scene scene = LevelScene(wall);
            auto world = CreateWorld(context, scene);
            if (!world)
                return std::unexpected(world.error());
            if (!InitWorld(context, *world, solve))
                return std::unexpected("初めの段に失敗");

            auto first = ReadWorld(context, *world, false);
            if (!first)
                return std::unexpected(first.error());

            const auto sums = [](const Snapshot& snapshot) {
                return std::pair{TotalAmount(snapshot), std::accumulate(snapshot.coarseAmounts.begin(),
                                                                        snapshot.coarseAmounts.end(), uint64_t{0})};
            };
            const auto start = sums(*first);
            const uint64_t startFine = FineUnitsTotal(*first);
            bool exact = start.second != 0;
            uint64_t moved = 0;  // 右の水面が動いたか(セルの量の変わった和。止まったままの場面ではない確かめ)
            Snapshot last = *first;
            for (uint32_t second = 0; second < SECONDS; ++second) {
                if (auto run = RunTicks(context, *world, solve, 60, false); !run)
                    return std::unexpected(run.error());

                auto snapshot = ReadWorld(context, *world, false);
                if (!snapshot)
                    return std::unexpected(snapshot.error());

                // 壁で分けた = レベルごとに厳密・壁なし = 境目の面を流れるので細かい単位の総量で厳密(T-1544)
                const bool same = wall ? sums(*snapshot) == start : FineUnitsTotal(*snapshot) == startFine;
                exact = exact && same && snapshot->noSlot == 0 && snapshot->missingFields == 0;
                for (uint64_t index = 0; index < snapshot->coarseAmounts.size(); ++index)
                    moved += snapshot->coarseAmounts[index] != first->coarseAmounts[index] ? 1 : 0;

                last = std::move(*snapshot);
            }

            const char* label = wall ? "壁で分けた" : "壁なし";
            const uint32_t expected = wall ? 0 : BOUNDARY_FACES * SECONDS * 60;
            const auto crossed = static_cast<int64_t>(8 * sums(last).second + last.fractionTotal) -
                                 static_cast<int64_t>(8 * start.second);
            Expect(exact && moved != 0, std::format("{}: 2 レベル({})の量が{} {} 秒の毎秒厳密(細かい {}・粗い {} 単位・"
                                                    "粗いセルの量が動いた回数 {}・粗い側へ渡った量 {} 細かい単位)",
                                                    name, label, wall ? "レベルごとに" : "細かい単位の総量で", SECONDS,
                                                    start.first, start.second, moved, crossed));
            Expect(last.boundaryFromFine == expected && last.boundaryFromCoarse == expected,
                   std::format("{}: 2 レベル({})のレベルをまたぐ開き得る面 細かい側 {}・粗い側 {}(どちらも {})", name,
                               label, last.boundaryFromFine, last.boundaryFromCoarse, expected));
        }

        return {};
    }

    // --- 境目の面(T-1544)---
    // 16 m × 8 m × 8 m を左右でレベル 0(0.5 m)とレベル 1(1 m)に分け、水面をそれぞれ fineDepth・coarseDepth に。
    // coarseLeft = 粗いレベルを左に(細かい側が + 側の境目の面 = B-2 の速さを通る)
    Scene BoundaryScene(bool coarseLeft, double fineDepth, double coarseDepth) {
        Scene scene{.pagesX = 4, .pagesY = 2, .pagesZ = 2, .dx = 0.5, .frictionShift = 14, .listStride = 3};
        scene.coarseFromPageX = 2;
        scene.coarseLeft = coarseLeft;
        const double split = scene.coarseFromPageX * 8 * scene.dx;  // 8 m
        FillScene(scene, [&](double x, double) { return (x < split) != coarseLeft ? fineDepth : 0.0; });
        const uint32_t sideX = scene.CoarseX() * 8;
        const uint32_t sideY = scene.CoarseY() * 8;
        const uint32_t sideZ = scene.CoarseZ() * 8;
        scene.coarseAmounts.assign(uint64_t{sideX} * sideY * sideZ, 0);
        for (uint32_t z = 0; z < sideZ; ++z) {
            for (uint32_t x = 0; x < sideX; ++x) {
                if ((x + 0.5 < split) != coarseLeft)
                    continue;

                for (uint32_t y = 0; y < sideY; ++y) {
                    const double fill = std::clamp(coarseDepth - y, 0.0, 1.0);
                    scene.coarseAmounts[scene.CoarseIndex(x, y, z)] = static_cast<uint32_t>(std::lround(fill * FULL));
                }
            }
        }

        return scene;
    }

    // 面の速さの最大(m/s。ある全部のページの面 E と B-2)
    double MaxFaceSpeed(const World& world, const Snapshot& snapshot) {
        using namespace bicameral::cell_page;
        const Scene& scene = world.scene;
        const sim::CellPageStore store = StoreOf(world, snapshot.bundle);
        double worst = 0;
        for (uint32_t slot = 0; slot < scene.PoolPages(); ++slot) {
            const bool fine = slot < scene.PageCount();
            const bool present = fine ? scene.FinePresent(scene.PageCount() - 1 - slot)
                                      : scene.CoarsePresent(slot - scene.PageCount());
            if (!present)
                continue;

            for (uint32_t local = 0; local < PAGE_CELLS; ++local) {
                for (uint32_t axis = 0; axis < 3; ++axis) {
                    const auto bits = LoadAt<uint16_t>(snapshot.pages,
                                                       uint64_t{slot} * PAGE_BYTES + PLANE_E + local * 8 + axis * 2);
                    worst = std::max(worst, static_cast<double>(std::abs(HalfToFloat(bits))));
                }
            }

            for (uint32_t word = 0; fine && word < 3 * CP_PAGE_FACE_CELLS; ++word) {
                const auto bits = static_cast<uint16_t>(store.FieldWord(CPS_FIELD_MINUS_FACE_SPEED, slot, word) >> 16);
                worst = std::max(worst, static_cast<double>(std::abs(HalfToFloat(bits))));
            }
        }

        return worst;
    }

    // η_run(after の最後の段の初め)を before の量から両方のレベルで CPU の参照と比べる。最大の差(m)
    double LevelEtaDifference(const Scene& scene, const Snapshot& before, const Snapshot& after) {
        double worst = 0;
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    const uint32_t coord = (x / 8) + scene.pagesX * ((z / 8) + scene.pagesZ * (y / 8));
                    if (!scene.FinePresent(coord))
                        continue;

                    const uint32_t local = ((z % 8) * 8 + (y % 8)) * 8 + (x % 8);
                    const double gpu = after.etaRun[uint64_t{scene.SlotOf(coord)} * PAGE_CELLS + local];
                    worst = std::max(worst, std::abs(gpu - EtaRunReference(scene, before, x, y, z)));
                }
            }
        }

        const uint32_t sideX = scene.CoarseX() * 8;
        const uint32_t sideY = scene.CoarseY() * 8;
        const uint32_t sideZ = scene.CoarseZ() * 8;
        for (uint32_t y = 0; y < sideY; ++y) {
            for (uint32_t z = 0; z < sideZ; ++z) {
                for (uint32_t x = 0; x < sideX; ++x) {
                    const uint32_t coord = (x / 8) + scene.CoarseX() * ((z / 8) + scene.CoarseZ() * (y / 8));
                    if (!scene.CoarsePresent(coord))
                        continue;

                    const auto amountAt = [&](uint32_t row) {
                        return before.coarseAmounts[scene.CoarseIndex(x, row, z)];
                    };
                    const auto wall = [](uint32_t) {
                        return false;
                    };
                    const uint32_t local = ((z % 8) * 8 + (y % 8)) * 8 + (x % 8);
                    const double gpu = after.etaRun[uint64_t{scene.PageCount() + coord} * PAGE_CELLS + local];
                    worst = std::max(worst, std::abs(gpu - EtaRunColumn(sideY, scene.dx * 2, amountAt, wall, y)));
                }
            }
        }

        return worst;
    }

    std::expected<void, std::string> CheckBoundaryFaces(Context& context, Solve solve) {
        const std::string name = SolveName(solve);
        constexpr uint32_t SECONDS = 5;
        constexpr double STILL_DEPTH = 2.75;  // 細かいセルの中ほど・粗いセルの 3/4(水面の面が境目に掛かる)
        constexpr double SPEED_LIMIT = 1e-4;
        for (const bool coarseLeft : {false, true}) {
            for (const bool still : {true, false}) {
                const Scene scene = BoundaryScene(coarseLeft, still ? STILL_DEPTH : 2.0, still ? STILL_DEPTH : 3.0);
                auto world = CreateWorld(context, scene);
                if (!world)
                    return std::unexpected(world.error());
                if (!InitWorld(context, *world, solve))
                    return std::unexpected("初めの段に失敗");

                auto first = ReadWorld(context, *world, false);
                if (!first)
                    return std::unexpected(first.error());

                const uint64_t start = FineUnitsTotal(*first);
                bool exact = start != 0;
                double fastest = 0;
                for (uint32_t second = 0; second < SECONDS; ++second) {
                    if (auto run = RunTicks(context, *world, solve, 60, false); !run)
                        return std::unexpected(run.error());

                    auto snapshot = ReadWorld(context, *world, false);
                    if (!snapshot)
                        return std::unexpected(snapshot.error());

                    exact = exact && FineUnitsTotal(*snapshot) == start && snapshot->noSlot == 0 &&
                            snapshot->missingFields == 0 && snapshot->lost == 0;
                    fastest = std::max(fastest, MaxFaceSpeed(*world, *snapshot));
                }

                auto before = ReadWorld(context, *world, false);
                if (auto run = RunTicks(context, *world, solve, 1, false); !run)
                    return std::unexpected(run.error());

                auto after = ReadWorld(context, *world, true);
                if (!before || !after)
                    return std::unexpected("読み戻せない");

                const double gap = LevelEtaDifference(scene, *before, *after);
                const auto crossed = static_cast<int64_t>(8 * std::accumulate(after->coarseAmounts.begin(),
                                                                              after->coarseAmounts.end(), uint64_t{0}) +
                                                          after->fractionTotal) -
                                     static_cast<int64_t>(8 * std::accumulate(first->coarseAmounts.begin(),
                                                                              first->coarseAmounts.end(), uint64_t{0}));
                const char* side = coarseLeft ? "粗いレベルが左 = B-2" : "粗いレベルが右";
                Expect(exact, std::format("{}: 境目の面({}・{})の量が細かい単位で {} 秒の毎秒厳密(総量 {}・"
                                          "粗い側へ渡った量 {}・器のフィールドが無い面 {})",
                                          name, side, still ? "静水" : "水位の差", SECONDS, start, crossed,
                                          first->missingFields));
                Expect(gap < 1e-4, std::format("{}: 境目の面({}・{})の η_run が両方のレベルで CPU の参照と合う"
                                               "(最大の差 {:.2e} m)",
                                               name, side, still ? "静水" : "水位の差", gap));
                if (still)
                    Expect(fastest < SPEED_LIMIT,
                           std::format("{}: 2 レベルの静水({})が止まったまま(面の速さの最大 {:.2e} m/s < {:.0e})", name,
                                       side, fastest, SPEED_LIMIT));
                else
                    Expect(crossed < 0, std::format("{}: 水位の差({})で粗い側(3 m)から細かい側(2 m)へ流れる"
                                                    "(粗い側へ渡った量 {} 細かい単位・面の速さの最大 {:.3f} m/s)",
                                                    name, side, crossed, fastest));
            }
        }

        return {};
    }

    // ===== T-1545: W-2 の水路をページの上で(gpu_liquid_levels_bench の RunChannel と同じ場面・差の方法)=====
    // 96 m × 4 m(奥行き 8 m・z に一様)。cross = 上流 64 m をレベル 0(0.5 m)・下流 32 m をレベル 1(1 m)/ そうでなければ全部 0.5 m。
    // 左端に高さ 0.2 m・幅 λ/2 の cos の山。水位計 A 56 m(細かい)・B 72 m。跳ね返り = 一様 0.5 m との A の水位の差の最大 ÷ 入った波
    constexpr double CHANNEL_BOUNDARY = 64.0;
    constexpr double CHANNEL_OFFSET = 8.0;
    constexpr double CHANNEL_HUMP = 0.2;

    Scene ChannelScene(bool cross, double depth, double wavelength) {
        Scene scene{.pagesX = 24, .pagesY = 1, .pagesZ = 2, .dx = 0.5, .frictionShift = 14, .listStride = 1};
        scene.coarseFromPageX = cross ? 16 : 0;
        const double half = wavelength / 2.0;
        const auto height = [=](double x) {
            return depth + (x < half ? CHANNEL_HUMP * 0.5 * (1.0 + std::cos(PI * x / half)) : 0.0);
        };
        FillScene(scene, [&](double x, double) { return !cross || x < CHANNEL_BOUNDARY ? height(x) : 0.0; });
        if (!cross)
            return scene;

        const uint32_t sideX = scene.CoarseX() * 8;
        const uint32_t sideY = scene.CoarseY() * 8;
        const uint32_t sideZ = scene.CoarseZ() * 8;
        scene.coarseAmounts.assign(uint64_t{sideX} * sideY * sideZ, 0);
        for (uint32_t z = 0; z < sideZ; ++z) {
            for (uint32_t x = static_cast<uint32_t>(CHANNEL_BOUNDARY); x < sideX; ++x) {
                for (uint32_t y = 0; y < sideY; ++y) {
                    const double fill = std::clamp(height(x + 0.5) - y, 0.0, 1.0);
                    scene.coarseAmounts[scene.CoarseIndex(x, y, z)] = static_cast<uint32_t>(std::lround(fill * FULL));
                }
            }
        }

        return scene;
    }

    struct ChannelGauge {
        double height = 0;  // 柱の水の高さ(m)
        double flow = 0;    // 単位幅の流量(m²/s。左の面の速さ × 両側の満ち具合の平均 × 辺 = bench の ReadGauge)
    };

    // 柱 x(z = 0)の水位計。coarse = レベル 1 の柱(辺 1 m・端数は細かい単位の 1/8 未満なので入れない)
    ChannelGauge ReadChannelGauge(const Scene& scene, const Snapshot& snapshot, uint32_t x, bool coarse) {
        const double edge = coarse ? scene.dx * 2 : scene.dx;
        const uint32_t rows = coarse ? scene.CoarseY() * 8 : scene.Y();
        const auto amountAt = [&](uint32_t column, uint32_t y) {
            return coarse ? snapshot.coarseAmounts[scene.CoarseIndex(column, y, 0)]
                          : snapshot.amounts[scene.Index(column, y, 0)];
        };
        const auto speedAt = [&](uint32_t column, uint32_t y) {
            const uint64_t address = coarse ? scene.CoarseAddress(column, y, 0, PLANE_E, 8)
                                            : scene.Address(column, y, 0, PLANE_E, 8);
            return static_cast<double>(HalfToFloat(LoadAt<uint16_t>(snapshot.pages, address)));
        };
        ChannelGauge gauge;
        for (uint32_t y = 0; y < rows; ++y) {
            const double fillLeft = static_cast<double>(amountAt(x - 1, y)) / FULL;
            const double fill = static_cast<double>(amountAt(x, y)) / FULL;
            gauge.height += fill * edge;
            gauge.flow += speedAt(x - 1, y) * std::clamp(0.5 * (fillLeft + fill), 0.0, 1.0) * edge;
        }

        return gauge;
    }

    std::expected<std::vector<uint32_t>, std::string> ReadSide(const Context& context, const World& world);

    // 預かりの和(細かい単位。粗いページの預かりは粗いセルの単位 = × 8。時間幅の段の窓の途中の量)
    std::expected<int64_t, std::string> FineDepositTotal(const Context& context, const World& world) {
        using namespace bicameral::cell_page;
        auto side = ReadSide(context, world);
        if (!side)
            return std::unexpected(side.error());

        int64_t total = 0;
        for (uint32_t slot = 0; slot < world.scene.PoolPages(); ++slot) {
            const int64_t scale = slot < world.scene.PageCount() ? 1 : 8;
            for (uint32_t face = 0; face < CP_FACES; ++face)
                total += scale * static_cast<int32_t>((*side)[CpDepositWord(slot, face, CP_FACE_LIQUID)]);
        }

        return total;
    }

    struct ChannelResult {
        std::vector<double> etaA;
        double incoming = 0;
        double transmitted = 0;
        bool conserved = true;
    };

    std::expected<ChannelResult, std::string> RunChannel(Context& context, bool cross, double depth,
                                                         double wavelength) {
        const Scene scene = ChannelScene(cross, depth, wavelength);
        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, Solve::Float32))
            return std::unexpected("初めの段に失敗");

        const double speed = std::sqrt(GRAVITY * depth);
        const auto ticks = static_cast<uint32_t>(1.1 * (CHANNEL_BOUNDARY + CHANNEL_OFFSET + wavelength / 2.0) / speed /
                                                 TICK_SECONDS);
        const auto gaugeA = static_cast<uint32_t>((CHANNEL_BOUNDARY - CHANNEL_OFFSET) / scene.dx);
        const auto gaugeB = static_cast<uint32_t>((CHANNEL_BOUNDARY + CHANNEL_OFFSET) /
                                                  (cross ? scene.dx * 2 : scene.dx));
        ChannelResult result;
        uint64_t start = 0;
        for (uint32_t tick = 0; tick <= ticks; ++tick) {
            if (tick > 0) {
                if (auto run = RunTicks(context, *world, Solve::Float32, 1, false); !run)
                    return std::unexpected(run.error());
            }

            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            uint64_t total = FineUnitsTotal(*snapshot);
            if ((context.flags & FLAG_MULTIRATE) != 0) {  // 時間幅の段は窓の途中の量が預かりにある(T-1663)
                auto deposits = FineDepositTotal(context, *world);
                if (!deposits)
                    return std::unexpected(deposits.error());

                total = static_cast<uint64_t>(static_cast<int64_t>(total) + *deposits);
            }

            start = tick == 0 ? total : start;
            result.conserved = result.conserved && total == start && snapshot->missingFields == 0;
            if (tick == 0)
                continue;

            const ChannelGauge a = ReadChannelGauge(scene, *snapshot, gaugeA, false);
            const ChannelGauge b = ReadChannelGauge(scene, *snapshot, gaugeB, cross);
            const double etaA = a.height - depth;
            result.etaA.push_back(etaA);
            result.incoming = std::max(result.incoming, (etaA + a.flow / speed) / 2.0);
            result.transmitted = std::max(result.transmitted, (b.height - depth + b.flow / speed) / 2.0);
        }

        return result;
    }

    std::expected<void, std::string> ChannelTable(Context& context, bool expect);

    // gpu_liquid_levels_bench --fine の「縦 8・8 回・細かい単位」の行(T-1478・ADR-0590。% = 跳ね返り ÷ 入った波)と並べる
    std::expected<void, std::string> MeasureChannel(Context& context) {
        // 比べ: 運動量の移流なし(flags 4 = bench と同じく移流しない形。境目の面の移流が無いことの効きを見る)
        for (const uint32_t flags : {0u, FLAG_NO_CARRY}) {
            context.flags = flags;
            if (auto table = ChannelTable(context, flags == 0); !table) {
                context.flags = 0;
                return table;
            }
        }

        context.flags = 0;
        return {};
    }

    std::expected<void, std::string> ChannelTable(Context& context, bool expect) {
        constexpr double BENCH[3][2] = {{1.3, 0.8}, {1.1, 1.8}, {0.6, 0.3}};
        constexpr double DEPTHS[3] = {2.0, 2.25, 2.5};
        constexpr double BENCH_INCOMING[3][2] = {{21.4, 42.7}, {20.5, 40.0}, {18.6, 37.2}};  // mm(T-1478・bench)
        constexpr double TOLERANCE_POINTS = 0.5;
        constexpr double INCOMING_TOLERANCE_M = 0.55e-3;  // ±0.5 mm + bench の値を 0.1 mm に丸めた記録の 0.05 mm
        constexpr double CUTOFF_PERCENT = 5.0;
        Log(Channel::Gpu, Level::Info, "W-2 の水路 flags {}", context.flags);
        Log(Channel::Gpu, Level::Info,
            "| 深さ | λ | 入った波 | 跳ね返り(差)| **÷ 入った波** | bench --fine | 差 | 通った波 境目 / 一様 | 量 |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|---|---|");
        for (uint32_t row = 0; row < 3; ++row) {
            for (uint32_t column = 0; column < 2; ++column) {
                const double depth = DEPTHS[row];
                const double wavelength = column == 0 ? 4.0 : 8.0;
                auto uniform = RunChannel(context, false, depth, wavelength);
                auto cross = RunChannel(context, true, depth, wavelength);
                if (!uniform || !cross)
                    return std::unexpected(!uniform ? uniform.error() : cross.error());

                double difference = 0;
                for (size_t tick = 0; tick < std::min(uniform->etaA.size(), cross->etaA.size()); ++tick)
                    difference = std::max(difference, std::abs(uniform->etaA[tick] - cross->etaA[tick]));

                const double percent = 100.0 * difference / uniform->incoming;
                const double gap = percent - BENCH[row][column];
                const bool conserved = uniform->conserved && cross->conserved;
                Log(Channel::Gpu, Level::Info,
                    "| {} | {:.0f} m | {:.1f} mm | {:.2f} mm | **{:.1f} %** | {:.1f} % | {:+.1f} 点 | {:.0f} % / "
                    "{:.0f} % | {} |",
                    depth, wavelength, uniform->incoming * 1e3, difference * 1e3, percent, BENCH[row][column], gap,
                    100.0 * cross->transmitted / uniform->incoming, 100.0 * uniform->transmitted / uniform->incoming,
                    conserved ? "厳密" : "ずれ");
                if (!expect)
                    continue;

                Expect(conserved,
                       std::format("W-2 の水路(深さ {}・λ {:.0f} m)の量が毎ティック厳密", depth, wavelength));
                Expect(
                    std::abs(uniform->incoming - BENCH_INCOMING[row][column] * 1e-3) <= INCOMING_TOLERANCE_M,
                    std::format("W-2 の水路(深さ {}・λ {:.0f} m)の入った波 {:.1f} mm が bench の {:.1f} mm と ±0.5 mm",
                                depth, wavelength, uniform->incoming * 1e3, BENCH_INCOMING[row][column]));
                Expect(percent <= CUTOFF_PERCENT,
                       std::format("W-2 の水路(深さ {}・λ {:.0f} m)の跳ね返り {:.1f} % ≤ 打ち切りの線 {:.0f} %", depth,
                                   wavelength, percent, CUTOFF_PERCENT));

                // bench --fine との ±0.5 点は記録だけ(T-1545 の司令塔の読み替え: 合格は 5 % の内・量が厳密・入った波が ±0.5 mm)
                Log(Channel::Gpu, Level::Info,
                    "{} W-2 の水路(深さ {}・λ {:.0f} m)の跳ね返り {:.1f} % と bench --fine の {:.1f} %(±{:.1f} "
                    "点・記録){:+.1f} 点",
                    std::abs(gap) <= TOLERANCE_POINTS ? "記録" : "記録(外)", depth, wavelength, percent,
                    BENCH[row][column], TOLERANCE_POINTS, gap);
            }
        }

        return {};
    }

    std::expected<void, std::string> CheckLocalHeight(Context& context, Solve solve) {
        const std::string name = SolveName(solve);
        const uint32_t flags = context.flags;

        // ① 滝(既定 = 3 軸の移流・支えの無い水は満ち具合の分だけ下へ / 比べ: T-1506 の 2 つの直しを 1 つずつ外す)
        auto fall = RunWaterfall(context, solve);
        context.flags = flags | FLAG_FALL_WHOLE_FACE;
        auto whole = RunWaterfall(context, solve);
        context.flags = flags | FLAG_NO_VERTICAL_CARRY | FLAG_FALL_WHOLE_FACE;
        auto plain = RunWaterfall(context, solve);
        context.flags = flags;
        if (!fall || !whole || !plain)
            return std::unexpected(!fall ? fall.error() : (!whole ? whole.error() : plain.error()));

        Expect(fall->conserved && whole->conserved && plain->conserved && fall->lost == 0,
               std::format("{}: 滝 60 秒の液体の総量が毎秒ビット単位で同じ(柱の上から失った量 {})", name, fall->lost));
        LogWaterfall(name, "既定", *fall);
        LogWaterfall(name, "下向きを面いっぱい(縦の移流あり)", *whole);
        LogWaterfall(name, "T-1477 の形(縦の移流なし・面いっぱい)", *plain);
        // 合格の線(T-1506)。2 秒同じ量で宙に残るセル・滝つぼの水面の差は線に入らないので記録だけ(T-1525・T-1527)
        Expect(fall->fastFaces == 0, std::format("{}: 滝 |v| dt / dx > 1 の面が 60 秒で 0(累計 {}・T-1477 の形は {})",
                                                 name, fall->fastFaces, plain->fastFaces));
        Expect(std::abs(fall->series[8][10] - 1.0) <= 0.25 && std::abs(fall->series[8][30] - 1.0) <= 0.25,
               std::format("{}: 滝 高さ 6.5 m の落ちる速さ ÷ ベルヌーイ 10/30 秒 {:.2f}/{:.2f}(±25 %。面いっぱいでは "
                           "{:.2f}/{:.2f})",
                           name, fall->series[8][10], fall->series[8][30], whole->series[8][10], whole->series[8][30]));

        // ② 張り出しの下の水路(空気が残る 1.75 m / 天井に掛かる 2.75 m)
        for (const auto [left, right, probe] : {std::tuple{3.0, 1.0, 0u}, std::tuple{4.0, 2.0, 0u},
                                                std::tuple{3.0, 1.0, FLAG_NO_VERTICAL_CARRY | FLAG_FALL_WHOLE_FACE},
                                                std::tuple{4.0, 2.0, FLAG_OVERFLOW_JUMP}}) {
            context.flags = flags | probe;
            auto channel = RunOverhang(context, solve, left, right);
            context.flags = flags;
            if (!channel)
                return std::unexpected(channel.error());

            Log(Channel::Gpu, Level::Info,
                "記録 {}: 張り出し(左 {} m・右 {} m・flags {})板の上の水 1/5/10/30 秒 {:.1f}/{:.1f}/{:.1f}/{:.1f} "
                "セル・"
                "壁を飛び越えたオーバーフロー 累計 {:.1f} セル・天井の下で測った水面の差 30 秒 {:.3f} %(平均 {:.3f} "
                "m)・"
                "天井の下に持った溢れ 最大 {:.3f} セル・30 秒 {:.3f} セル",
                name, left, right, probe, channel->series[3][1], channel->series[3][5], channel->series[3][10],
                channel->series[3][30], static_cast<double>(channel->wallJump) / FULL,
                channel->series[4].back() / channel->series[5].back() * 100.0, channel->series[5].back(),
                MaxFrom(channel->series[6], 0), channel->series[6].back());

            const double spread = channel->series[0].back() / channel->series[1].back() * 100.0;
            Expect(channel->conserved,
                   std::format("{}: 張り出し(左 {} m・右 {} m)の液体の総量が毎秒ビット単位で同じ", name, left, right));
            if (probe == 0)
                Expect(
                    channel->wallJump == 0,
                    std::format("{}: 張り出し(左 {} m・右 {} m)30 秒で壁を飛び越えたオーバーフロー {} 単位(0。T-1526)",
                                name, left, right, channel->wallJump));
            if (probe == 0)
                Expect(spread < 2.0, std::format("{}: 張り出し(左 {} m・右 {} m)30 秒後の水面の差 {:.3f} %(< 2 %)",
                                                 name, left, right, spread));
            Log(Channel::Gpu, Level::Info,
                "記録 {}: 張り出し(左 {} m・右 {} m)30 秒後 水面の差 {:.3f} %・平均の水面 {:.3f} m・天井の下の空気 "
                "{:.1f} セル・"
                "柱の上から失った量 {}",
                name, left, right, spread, channel->series[1].back(), channel->series[2].back(), channel->lost);
        }

        // ③ 宙の塊(0.1 秒ごと 6 秒。既定 / 縦の移流なし)
        for (const uint32_t probe : {0u, FLAG_FALL_WHOLE_FACE, FLAG_NO_VERTICAL_CARRY | FLAG_FALL_WHOLE_FACE}) {
            context.flags = flags | probe;
            auto blob = RunBlob(context, solve, 60, 6);
            context.flags = flags;
            if (!blob)
                return std::unexpected(blob.error());

            const double drop = blob->series[1][0] - blob->series[1][5];
            const double freeFall = 0.5 * GRAVITY * 0.5 * 0.5;
            const double airShare = blob->series[0][50] / blob->series[0][0] * 100.0;
            Expect(blob->conserved, std::format("{}: 宙の塊の液体の総量が毎回ビット単位で同じ(flags {})", name, probe));
            if (probe == 0)
                Expect(std::abs(drop / freeFall - 1.0) <= 0.2,
                       std::format("{}: 宙の塊 0.5 秒の重心の落ち ÷ 自由落下 {:.3f}(±20 %)", name, drop / freeFall));
            Log(Channel::Gpu, Level::Info,
                "記録 {}: 宙の塊(flags {})0.5 秒の重心の落ち {:.3f} m ÷ 自由落下 {:.3f}・宙の量 1/2/5 秒 "
                "{:.1f}/{:.1f}/{:.1f} セル(5 秒 {:.2f} %)",
                name, probe, drop, drop / freeFall, blob->series[0][10], blob->series[0][20], blob->series[0][50],
                airShare);
        }

        return {};
    }

    // --- 測り(--measure)---
    std::expected<void, std::string> Measure(Context& context, uint32_t pagesSide, Solve solve) {
        auto world = CreateWorld(context, CostScene(pagesSide, 1));
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, solve))
            return std::unexpected("初めの段に失敗");
        if (auto warm = RunTicks(context, *world, solve, 10, false); !warm)
            return std::unexpected(warm.error());

        constexpr uint32_t TICKS = 30;
        auto stamps = RunTicks(context, *world, solve, TICKS, true);
        if (!stamps)
            return std::unexpected(stamps.error());

        auto snapshot = ReadWorld(context, *world, false);
        if (!snapshot)
            return std::unexpected(snapshot.error());

        uint64_t liquid = 0;
        for (const uint32_t amount : snapshot->amounts)
            liquid += amount != 0 ? 1 : 0;

        std::vector<double> totals;
        std::vector<double> stages[STAGES];
        const uint32_t perTick = STAGES + 1;
        for (uint32_t tick = 0; tick < TICKS && (tick + 1) * perTick <= stamps->size(); ++tick) {
            const uint64_t* at = stamps->data() + tick * perTick;
            totals.push_back(static_cast<double>(at[STAGES] - at[0]) / context.ticksPerMillisecond);
            for (uint32_t stage = 0; stage < STAGES; ++stage)
                stages[stage].push_back(static_cast<double>(at[stage + 1] - at[stage]) / context.ticksPerMillisecond);
        }

        const auto median = [](std::vector<double> values) {
            rng::sort(values);
            return values.empty() ? 0.0 : values[values.size() / 2];
        };
        std::string split;
        for (uint32_t stage = 0; stage < STAGES; ++stage)
            split += std::format("{} {:.3f} ", STAGE_NAMES[stage], median(stages[stage]));

        const double total = median(totals);
        Log(Channel::Gpu, Level::Info, "| {} | {}×{}×{} ページ | {} | {} | {:.3f} | {:.2f} | {}|", SolveName(solve),
            pagesSide, 2, pagesSide, world->scene.CellCount(), liquid, total,
            total * 1e6 / static_cast<double>(std::max<uint64_t>(liquid, 1)), split);
        return {};
    }

    struct Arguments {
        bool measure = false;
        bool withInt = false;
        bool channel = false;       // T-1545 の W-2 の水路だけを測る
        bool crossDevice = false;   // T-1620: 堤を抜く場面を本物の GPU と WARP で回して結論を比べる(だけ)
        bool wakeTrace = false;     // T-1535 5 本目: 眠りと起きの繰り返しの原因を数える
        bool wakeTraceAll = false;  // 同じく眠る値の ε の倍率 1〜4 を並べる
        bool multirate = false;     // T-1663: 時間幅の差の原因(位相の境目・速い流れ)と W-2 の水路の跳ね返りを測る
        bool phaseBorder = false;   // T-1664: 時間幅 4・8 の位相の組の境目の跳ね返りを、境目の数・比べの flags で分ける
        uint32_t phaseRows = ~0u;   // --rows=0,3: --phase-border の行を選ぶ(GPU を 1 本 10 分以内に分けて流す。T-1664)
        double phaseWavelength = 0;  // --lambda=8: --phase-border の波長(m)を 1 つに(0 = 4 m と 8 m)
    };

    // "0,3,8" → 行の bit
    uint32_t RowMask(std::string_view list) {
        uint32_t mask = 0;
        size_t start = 0;
        while (start < list.size()) {
            const size_t end = std::min(list.find(',', start), list.size());
            mask |= 1u << std::stoi(std::string(list.substr(start, end - start)));
            start = end + 1;
        }

        return mask;
    }

    Arguments TakeArguments(std::vector<char*>& arguments) {
        Arguments taken;
        std::erase_if(arguments, [&](const char* argument) {
            const std::string_view name = argument;
            if (name == "--measure")
                taken.measure = true;
            else if (name == "--int")
                taken.withInt = true;
            else if (name == "--channel")
                taken.channel = true;
            else if (name == "--crossdevice")
                taken.crossDevice = true;
            else if (name == "--wake-trace")
                taken.wakeTrace = true;
            else if (name == "--wake-trace-all")
                taken.wakeTrace = taken.wakeTraceAll = true;
            else if (name == "--multirate")
                taken.multirate = true;
            else if (name == "--phase-border")
                taken.phaseBorder = true;
            else if (name.starts_with("--rows="))
                taken.phaseRows = RowMask(name.substr(7));
            else if (name.starts_with("--lambda="))
                taken.phaseWavelength = std::stod(std::string(name.substr(9)));
            else
                return false;

            return true;
        });
        return taken;
    }

    // ===== T-1535: スリープしたページとの境(1 本目 = 解き・面の速さ・預かり・ウェイクの要求。眠る段は 3 本目 = 下の CheckSleepStage)=====
    // レベル 0 のページ coords を手でスリープに: 見出しに CP_FLAG_ASLEEP(Split が一覧から外す)・読みのページを書きのページへ写して 2 枚を揃える・
    // 解きの部分和を 0 に(プールの番号の位置で全部を足すので、眠ったページの古い値を残さない = LqSleep と同じ)
    // (C-5 の ⑤ と同じ。スリープしたページは 1 ティック以上起きていた = η_run・面 C の暖めた始まり・速さのスクラッチがそろった後に眠らせる)
    bool SetAsleep(Context& context, World& world, std::span<const uint32_t> coords) {
        using namespace bicameral::cell_page;
        Scene& scene = world.scene;
        scene.asleep.assign(scene.PageCount(), 0);
        for (const uint32_t coord : coords) {
            scene.asleep[coord] = 1;
            const uint32_t slot = scene.SlotOf(coord);
            world.store->SetSideWord(slot, CP_H_FLAGS, world.store->SideWord(slot, CP_H_FLAGS) | CP_FLAG_ASLEEP);
        }

        const std::vector<uint32_t>& side = world.store->SideImage();
        const std::vector<std::byte> zeros(uint64_t{scene.PoolPages()} * 8);
        if (!Upload(context, world.pageSide.Get(), std::as_bytes(std::span(side))) ||
            !Upload(context, world.partials.Get(), zeros))
            return false;

        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (list == nullptr)
            return false;

        list->CopyBufferRegion(world.pages[1 - world.readIndex].Get(), 0, world.pages[world.readIndex].Get(), 0,
                               uint64_t{scene.PoolPages()} * PAGE_BYTES);
        return context.queue->ExecuteAndWait();
    }

    std::expected<std::vector<uint32_t>, std::string> ReadSide(const Context& context, const World& world) {
        const uint64_t bytes = world.store->SideImage().size() * 4;
        const ComPtr<ID3D12Resource> back = gpu::CreateBuffer(context.device, bytes, gpu::BufferKind::Readback);
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!back || list == nullptr)
            return std::unexpected("見出しの読み戻しを作れない");

        list->CopyBufferRegion(back.Get(), 0, world.pageSide.Get(), 0, bytes);
        std::vector<uint32_t> side(bytes / 4);
        if (!context.queue->ExecuteAndWait() || !gpu::ReadBuffer(back.Get(), std::as_writable_bytes(std::span(side))))
            return std::unexpected("見出しを読み戻せない");

        return side;
    }

    // 液体の預かりの和(全部のページ・6 面。i32)
    int64_t DepositTotal(const Scene& scene, const std::vector<uint32_t>& side) {
        using namespace bicameral::cell_page;
        int64_t total = 0;
        for (uint32_t slot = 0; slot < scene.PoolPages(); ++slot) {
            for (uint32_t face = 0; face < CP_FACES; ++face)
                total += static_cast<int32_t>(side[CpDepositWord(slot, face, CP_FACE_LIQUID)]);
        }

        return total;
    }

    struct SleepRecord {
        bool conserved = true;  // セル + 預かり が毎回ビット単位で同じ
        bool frozen = true;     // スリープしたページのバイトが眠った時と同じ
        double awakeSpeed = 0;  // 起きたページの面の速さの最大(m/s。最後の読み)
        int64_t deposits = 0;   // 最後の預かりの和
        std::vector<uint32_t>
            firstWakeTick;               // スリープしたページ(coords の順)の最初にウェイクの要求が立った読み(0 = 無い)
        std::vector<uint32_t> wakeBits;  // その bit(最後の読み)
    };

    // 場面 scene を 1 ティック起きたまま回してから coords をスリープにし、samples 回 × ticks ティック回して読む
    std::expected<SleepRecord, std::string> RunSleep(Context& context, const Scene& scene,
                                                     std::span<const uint32_t> coords, uint32_t samples,
                                                     uint32_t ticks) {
        using namespace bicameral::cell_page;
        auto world = CreateWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (!InitWorld(context, *world, Solve::Float32))
            return std::unexpected("初めの段に失敗");
        if (auto warm = RunTicks(context, *world, Solve::Float32, 1, false); !warm)
            return std::unexpected(warm.error());
        if (!SetAsleep(context, *world, coords))
            return std::unexpected("スリープにできない");

        auto start = ReadWorld(context, *world, false);
        if (!start)
            return std::unexpected(start.error());

        const uint64_t startTotal = TotalAmount(*start);
        SleepRecord record;
        record.firstWakeTick.assign(coords.size(), 0);
        record.wakeBits.assign(coords.size(), 0);
        for (uint32_t sample = 1; sample <= samples; ++sample) {
            if (auto run = RunTicks(context, *world, Solve::Float32, ticks, false); !run)
                return std::unexpected(run.error());

            auto snapshot = ReadWorld(context, *world, false);
            auto side = ReadSide(context, *world);
            if (!snapshot || !side)
                return std::unexpected(!snapshot ? snapshot.error() : side.error());

            record.deposits = DepositTotal(world->scene, *side);
            record.conserved = record.conserved && static_cast<int64_t>(TotalAmount(*snapshot)) + record.deposits ==
                                                       static_cast<int64_t>(startTotal);
            for (size_t index = 0; index < coords.size(); ++index) {
                const uint64_t first = uint64_t{world->scene.SlotOf(coords[index])} * PAGE_BYTES;
                record.frozen = record.frozen &&
                                std::equal(snapshot->pages.begin() + first,
                                           snapshot->pages.begin() + first + PAGE_BYTES, start->pages.begin() + first);
                const uint32_t bits = (*side)[CpSideWord(world->scene.SlotOf(coords[index]), CP_H_WAKE)];
                record.wakeBits[index] = bits;
                if (bits != 0 && record.firstWakeTick[index] == 0)
                    record.firstWakeTick[index] = sample * ticks;
            }

            record.awakeSpeed = 0;
            for (uint32_t y = 0; y < scene.Y(); ++y) {
                for (uint32_t z = 0; z < scene.Z(); ++z) {
                    for (uint32_t x = 0; x < scene.X(); ++x) {
                        if (world->scene.Asleep((x / 8) + scene.pagesX * ((z / 8) + scene.pagesZ * (y / 8))))
                            continue;

                        for (uint32_t axis = 0; axis < 3; ++axis) {
                            const uint64_t address = scene.Address(x, y, z, PLANE_E, 8) + axis * 2;
                            const double speed = std::abs(HalfToFloat(LoadAt<uint16_t>(snapshot->pages, address)));
                            record.awakeSpeed = std::max(record.awakeSpeed, speed);
                        }
                    }
                }
            }
        }

        return record;
    }

    std::expected<void, std::string> CheckSleep(Context& context) {
        // ① 静かな池(16 m・2 m・右の 2 ページがスリープ = 起きた側の + 側の面): 起きた側が止まったまま・凍ったまま・ウェイクの要求なし
        Scene still{.pagesX = 4, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 1};
        FillScene(still, [](double, double) { return 2.0; });
        const uint32_t stillAsleep[] = {2, 3};
        auto quiet = RunSleep(context, still, stillAsleep, 10, 60);
        if (!quiet)
            return std::unexpected(quiet.error());

        Expect(quiet->conserved && quiet->deposits == 0,
               std::format("スリープ: 静かな池の量(セル + 預かり)が 10 秒の毎秒厳密(預かり {})", quiet->deposits));
        Expect(quiet->frozen, "スリープ: 静かな池のスリープしたページが凍ったまま(バイト単位で同じ)");
        Expect(quiet->awakeSpeed < 1e-4,
               std::format("スリープ: 静かな池の起きた側が止まったまま(面の速さの最大 {:.2e} m/s < 1e-4)",
                           quiet->awakeSpeed));
        Expect(quiet->wakeBits[0] == 0 && quiet->wakeBits[1] == 0,
               std::format("スリープ: 静かな池でウェイクの要求が立たない({:#x} / {:#x})", quiet->wakeBits[0],
                           quiet->wakeBits[1]));

        // ② 水位の差(左 8 m がスリープ 2 m・右 8 m が起きて 2.5 m = 起きた側の − 側の面): 量が毎ティック厳密・
        //    境のページに 1 ティックでウェイクの要求・境から離れたページには立たない
        Scene step{.pagesX = 4, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 1};
        FillScene(step, [](double x, double) { return x < 8.0 ? 2.0 : 2.5; });
        const uint32_t stepAsleep[] = {0, 1};
        auto flow = RunSleep(context, step, stepAsleep, 30, 1);
        if (!flow)
            return std::unexpected(flow.error());

        Expect(
            flow->conserved && flow->deposits > 0,
            std::format("スリープ: 水位の差の量(セル + 預かり)が 30 ティックの毎ティック厳密(預かり {} 単位が入った)",
                        flow->deposits));
        Expect(flow->frozen, "スリープ: 水位の差のスリープしたページが凍ったまま(バイト単位で同じ)");
        Expect(
            flow->firstWakeTick[1] == 1 && flow->firstWakeTick[0] == 0,
            std::format(
                "スリープ: 境のページに 1 ティック目でウェイクの要求(ティック {}・bit {:#x})・離れたページは無し({})",
                flow->firstWakeTick[1], flow->wakeBits[1], flow->firstWakeTick[0]));
        return {};
    }

    // ===== T-1535 3 本目: 眠る段(静かの判定 → スリープ・一覧の作り直しを GPU で・間接の Dispatch)=====
    // スリープしたページの数(見出しの CP_FLAG_ASLEEP。プールの番号ごと)
    std::vector<bool> AsleepSlots(const Scene& scene, const std::vector<uint32_t>& side) {
        using namespace bicameral::cell_page;
        std::vector<bool> asleep(scene.PoolPages(), false);
        for (uint32_t slot = 0; slot < scene.PoolPages(); ++slot)
            asleep[slot] = (side[CpSideWord(slot, CP_H_FLAGS)] & CP_FLAG_ASLEEP) != 0;

        return asleep;
    }

    // 全部のページの見出しにウェイクの要求 CP_WAKE_FORCED を立てる(起こしたままにする = 眠る段のコードを回すが何も眠らない)
    bool ForceAwake(Context& context, World& world) {
        using namespace bicameral::cell_page;
        for (uint32_t slot = 0; slot < world.scene.PoolPages(); ++slot)
            world.store->SetSideWord(slot, CP_H_WAKE, CP_WAKE_FORCED);

        const std::vector<uint32_t>& side = world.store->SideImage();
        return Upload(context, world.pageSide.Get(), std::as_bytes(std::span(side)));
    }

    struct SleepStageRecord {
        bool conserved = true;               // セル + 預かり が毎回ビット単位で同じ
        bool frozen = true;                  // 眠ったページのバイトが眠った時の読みと同じ(後の読みで)
        int64_t deposits = 0;                // 最後の預かりの和
        std::vector<uint32_t> asleepAt;      // ページ(プールの番号)が眠った最初の読みのティック(0 = 眠っていない)
        std::vector<uint32_t> asleepCounts;  // 読みごとの眠ったページの数
    };

    // 眠る段を入れて samples 回 × ticks ティック回す(眠ったページの中身を、眠った最初の読みと比べる)
    std::expected<SleepStageRecord, std::string> RunSleepStage(Context& context, const Scene& scene, uint32_t samples,
                                                               uint32_t ticks) {
        const uint32_t flags = context.flags;
        context.flags = FLAG_SLEEP;
        auto world = CreateWorld(context, scene);
        if (!world || !InitWorld(context, *world, Solve::Float32)) {
            context.flags = flags;
            return std::unexpected(world ? std::string("初めの段に失敗") : world.error());
        }

        auto start = ReadWorld(context, *world, false);
        if (!start) {
            context.flags = flags;
            return std::unexpected(start.error());
        }

        const uint64_t startTotal = TotalAmount(*start);
        SleepStageRecord record;
        record.asleepAt.assign(scene.PoolPages(), 0);
        std::vector<std::vector<std::byte>> frozenPages(scene.PoolPages());
        for (uint32_t sample = 1; sample <= samples; ++sample) {
            if (auto run = RunTicks(context, *world, Solve::Float32, ticks, false); !run) {
                context.flags = flags;
                return std::unexpected(run.error());
            }

            auto snapshot = ReadWorld(context, *world, false);
            auto side = ReadSide(context, *world);
            if (!snapshot || !side) {
                context.flags = flags;
                return std::unexpected(!snapshot ? snapshot.error() : side.error());
            }

            record.deposits = DepositTotal(world->scene, *side);
            record.conserved = record.conserved && static_cast<int64_t>(TotalAmount(*snapshot)) + record.deposits ==
                                                       static_cast<int64_t>(startTotal);
            const std::vector<bool> asleep = AsleepSlots(world->scene, *side);
            uint32_t count = 0;
            for (uint32_t slot = 0; slot < scene.PoolPages(); ++slot) {
                if (!asleep[slot])
                    continue;

                ++count;
                const auto first = snapshot->pages.begin() + int64_t{slot} * PAGE_BYTES;
                if (record.asleepAt[slot] == 0) {
                    record.asleepAt[slot] = sample * ticks;
                    frozenPages[slot].assign(first, first + PAGE_BYTES);
                } else {
                    record.frozen = record.frozen && std::equal(first, first + PAGE_BYTES, frozenPages[slot].begin());
                }
            }

            record.asleepCounts.push_back(count);
        }

        context.flags = flags;
        return record;
    }

    std::expected<void, std::string> CheckSleepStage(Context& context) {
        // ① 静かな池(16 m・2 m): N_s = 32 ティックの後に全部が眠る・量が厳密・預かり 0・眠った後は凍ったまま
        Scene still{.pagesX = 4, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 3};
        FillScene(still, [](double, double) { return 2.0; });
        auto pond = RunSleepStage(context, still, 12, 10);
        if (!pond)
            return std::unexpected(pond.error());

        const uint32_t pondLast = *rng::max_element(pond->asleepAt);
        Expect(rng::none_of(pond->asleepAt, [](uint32_t tick) { return tick == 0; }) && pondLast <= 60,
               std::format("眠る段: 静かな池の 4 ページが全部眠る(最後のページが眠った読み = {} ティック ≤ 60)",
                           pondLast));
        Expect(pond->conserved && pond->deposits == 0,
               std::format("眠る段: 静かな池の量(セル + 預かり)が毎回厳密(預かり {})", pond->deposits));
        Expect(pond->frozen, "眠る段: 静かな池の眠ったページが凍ったまま(バイト単位で同じ)");

        // ② 壁で分けた 2 つの溜め(左 = 静かな 2 m・右 = 1.5 / 2.5 m の段差が揺れる): 静かな左だけ眠り、揺れる右は起きたまま
        Scene basins{.pagesX = 4, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 1};
        FillScene(basins, [](double x, double) { return x < 8.0 ? 2.0 : (x < 12.0 ? 1.5 : 2.5); });
        MarkWalls(basins, [](uint32_t x, uint32_t, uint32_t) { return x == 16; });
        auto split = RunSleepStage(context, basins, 6, 10);
        if (!split)
            return std::unexpected(split.error());

        std::array<uint32_t, 4> asleepAt{};  // ページの位置 0〜3 が眠った読みのティック
        for (uint32_t coord = 0; coord < 4; ++coord)
            asleepAt[coord] = split->asleepAt[basins.SlotOf(coord)];

        const bool leftAsleep = asleepAt[0] != 0 && asleepAt[1] != 0;
        const bool rightAwake = asleepAt[2] == 0 && asleepAt[3] == 0;
        Expect(leftAsleep && rightAwake,
               std::format("眠る段: 静かな左の溜めだけ眠る(左 {} / {} ティック・右 {} / {} = 0 が起きたまま)",
                           asleepAt[0], asleepAt[1], asleepAt[2], asleepAt[3]));
        Expect(split->conserved && split->deposits == 0,
               std::format("眠る段: 2 つの溜めの量(セル + 預かり)が毎回厳密(預かり {})", split->deposits));
        Expect(split->frozen, "眠る段: 2 つの溜めの眠ったページが凍ったまま(バイト単位で同じ)");

        // ③ 眠る段のコードを回しても、何も眠らなければ結果は前の形とビット単位で同じ(全部を CP_WAKE_FORCED で起こしたまま)
        Snapshot runs[2];
        for (uint32_t run = 0; run < 2; ++run) {
            const uint32_t flags = context.flags;
            auto world = CreateWorld(context, CostScene(4, 1));
            if (!world)
                return std::unexpected(world.error());
            if (run == 1 && !ForceAwake(context, *world))
                return std::unexpected("起こしたままにできない");

            context.flags = run == 1 ? FLAG_SLEEP : 0;
            const bool ok = InitWorld(context, *world, Solve::Float32) &&
                            RunTicks(context, *world, Solve::Float32, 40, false).has_value();
            context.flags = flags;
            if (!ok)
                return std::unexpected("眠る段の比べを回せない");

            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            runs[run] = std::move(*snapshot);
        }

        Expect(runs[0].pages == runs[1].pages,
               "眠る段: 起こしたままなら眠る段のコードを回しても 40 ティックの結果がビット単位で同じ");
        return {};
    }

    // ===== T-1535 4 本目: 起きる段(ウェイクの要求 → Split が起こす・LqWake が預かりを配る)と場面と合格 =====
    // D-709(寝て時間を飛ばす時の差は見て分からなければよい・量の帳簿は厳密)を、眠る段を入れた世界と何も眠らない世界を並べて確かめる
    std::expected<World, std::string> StartWorld(Context& context, const Scene& scene) {
        auto world = CreateWorld(context, scene);
        if (!world)
            return world;
        if (!InitWorld(context, *world, Solve::Float32))
            return std::unexpected("初めの段に失敗");

        return world;
    }

    // flags(眠る段の有無)で ticks ティック回す(context.flags は戻す)
    std::expected<void, std::string> RunWith(Context& context, World& world, uint32_t flags, uint32_t ticks) {
        const uint32_t saved = context.flags;
        context.flags = flags;
        auto run = RunTicks(context, world, Solve::Float32, ticks, false);
        context.flags = saved;
        if (!run)
            return std::unexpected(run.error());

        return {};
    }

    // 堰(壁の列 x = damX)を外す = 世界のコマンドで物を動かした時と同じ形: 壁のセルを空にし(読みと書きの 2 枚の面 A・B)、
    // そのページの見出しにコマンドのウェイクの要求(CP_WAKE_COMMAND)
    std::expected<void, std::string> RemoveDam(Context& context, World& world, uint32_t damX) {
        using namespace bicameral::cell_page;
        auto snapshot = ReadWorld(context, world, false);
        auto side = ReadSide(context, world);
        if (!snapshot || !side)
            return std::unexpected(!snapshot ? snapshot.error() : side.error());

        Scene& scene = world.scene;
        std::vector<bool> touched(scene.PoolPages(), false);
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                if (scene.walls[scene.Index(damX, y, z)] == 0)
                    continue;

                scene.walls[scene.Index(damX, y, z)] = 0;
                std::memset(&snapshot->pages[scene.Address(damX, y, z, PLANE_A, 8)], 0, 8);
                std::memset(&snapshot->pages[scene.Address(damX, y, z, PLANE_B, 16)], 0, 16);
                touched[scene.SlotOf((damX / 8) + scene.pagesX * ((z / 8) + scene.pagesZ * (y / 8)))] = true;
            }
        }

        for (uint32_t slot = 0; slot < scene.PoolPages(); ++slot) {
            if (!touched[slot])
                continue;

            const uint64_t first = uint64_t{slot} * PAGE_BYTES;
            const std::span<const std::byte> planes(snapshot->pages.data() + first, PLANE_C);  // 面 A・B
            if (!Upload(context, world.pages[0].Get(), planes, first) ||
                !Upload(context, world.pages[1].Get(), planes, first))
                return std::unexpected("堰を外せない");

            (*side)[CpSideWord(slot, CP_H_WAKE)] |= CP_WAKE_COMMAND;
        }

        if (!Upload(context, world.pageSide.Get(), std::as_bytes(std::span(*side))))
            return std::unexpected("コマンドのウェイクの要求を送れない");

        return {};
    }

    // ページ(位置)ごとの、base からの量の変わりの最大(単位)
    std::vector<uint32_t> PageChange(const Scene& scene, const Snapshot& now, const Snapshot& base) {
        std::vector<uint32_t> change(scene.PageCount(), 0);
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    const uint64_t index = scene.Index(x, y, z);
                    const uint32_t before = base.amounts[index];
                    const uint32_t after = now.amounts[index];
                    const uint32_t coord = (x / 8) + scene.pagesX * ((z / 8) + scene.pagesZ * (y / 8));
                    change[coord] = std::max(change[coord], before > after ? before - after : after - before);
                }
            }
        }

        return change;
    }

    // 水面の差の最大(m)と、その柱 x
    std::pair<double, uint32_t> EtaGapAt(const Scene& scene, const Snapshot& first, const Snapshot& second) {
        const std::vector<double> a = RowEta(scene, first);
        const std::vector<double> b = RowEta(scene, second);
        std::pair<double, uint32_t> gap{0.0, 0};
        for (size_t x = 0; x < a.size(); ++x) {
            if (std::abs(a[x] - b[x]) > gap.first)
                gap = {std::abs(a[x] - b[x]), static_cast<uint32_t>(x)};
        }

        return gap;
    }

    double EtaGap(const Scene& scene, const Snapshot& first, const Snapshot& second) {
        return EtaGapAt(scene, first, second).first;
    }

    // 堰を壊す: 32 m × 4 m の水路(左 2.5 m・右 1 m・x = 8 m の壁の堰)。全部が眠った後(60 ティック)に堰を外し(コマンド)、4 秒。
    constexpr uint32_t WAKE_DAM_X = 16;
    constexpr uint32_t DAM_SETTLE_TICKS = 60;
    constexpr uint32_t DAM_TICKS = 240;
    constexpr uint32_t VISIBLE_UNITS = 600;      // ページが「見て分かるほど変わった」= セルの 1 %(水面 5 mm)
    constexpr double WAKE_ETA_GAP_LIMIT = 0.01;  // 何も眠らない世界との水面の差の上限(m = 1 cm。セルの辺 0.5 m の 2 %)
    // 堰を開けた瞬間の後(1 秒 = 60 ティックから)の水面の差の上限(m)。開けた瞬間は眠った隣が 1 ティック凍ったまま吸われる分の段差が出る(判断待ち)
    constexpr double WAKE_ETA_GAP_SETTLED = 0.05;

    Scene DamScene() {
        Scene scene{.pagesX = 8, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 3};
        FillScene(scene, [](double x, double) { return x < 8.0 ? 2.5 : 1.0; });
        MarkWalls(scene, [](uint32_t x, uint32_t, uint32_t) { return x == WAKE_DAM_X; });
        return scene;
    }

    std::expected<void, std::string> CheckWakeDam(Context& context) {
        const Scene scene = DamScene();
        auto slept = StartWorld(context, scene);
        auto plain = StartWorld(context, scene);
        if (!slept || !plain)
            return std::unexpected(!slept ? slept.error() : plain.error());
        if (auto run = RunWith(context, *slept, FLAG_SLEEP, DAM_SETTLE_TICKS); !run)
            return run;
        if (auto run = RunWith(context, *plain, 0, DAM_SETTLE_TICKS); !run)
            return run;

        auto settled = ReadSide(context, *slept);
        if (!settled)
            return std::unexpected(settled.error());

        const auto asleepBefore = static_cast<uint32_t>(rng::count(AsleepSlots(scene, *settled), true));
        if (auto removed = RemoveDam(context, *slept, WAKE_DAM_X); !removed)
            return removed;
        if (auto removed = RemoveDam(context, *plain, WAKE_DAM_X); !removed)
            return removed;

        auto sleptBase = ReadWorld(context, *slept, false);
        auto plainBase = ReadWorld(context, *plain, false);
        auto baseSide = ReadSide(context, *slept);
        if (!sleptBase || !plainBase || !baseSide)
            return std::unexpected("堰を外した後を読めない");

        const int64_t sleptTotal = static_cast<int64_t>(TotalAmount(*sleptBase)) + DepositTotal(scene, *baseSide);
        const uint64_t plainTotal = TotalAmount(*plainBase);
        std::vector<uint32_t> firstSlept(scene.PageCount(), 0);
        std::vector<uint32_t> firstPlain(scene.PageCount(), 0);
        std::vector<uint32_t> wokeAt(scene.PageCount(), 0);
        bool conserved = true;
        double etaGap = 0;
        uint32_t gapTick = 0;
        uint32_t gapColumn = 0;
        double lastGap = 0;
        double settledGap = 0;  // 1 秒の後の最大
        std::string gaps;       // 20 ティックごとの水面の差(cm)
        for (uint32_t tick = 1; tick <= DAM_TICKS; ++tick) {
            if (auto run = RunWith(context, *slept, FLAG_SLEEP, 1); !run)
                return run;
            if (auto run = RunWith(context, *plain, 0, 1); !run)
                return run;

            auto sleptNow = ReadWorld(context, *slept, false);
            auto plainNow = ReadWorld(context, *plain, false);
            auto side = ReadSide(context, *slept);
            if (!sleptNow || !plainNow || !side)
                return std::unexpected("堰を壊す場面を読めない");

            conserved = conserved &&
                        static_cast<int64_t>(TotalAmount(*sleptNow)) + DepositTotal(scene, *side) == sleptTotal &&
                        TotalAmount(*plainNow) == plainTotal;
            const std::vector<bool> asleep = AsleepSlots(scene, *side);
            const std::vector<uint32_t> sleptChange = PageChange(scene, *sleptNow, *sleptBase);
            const std::vector<uint32_t> plainChange = PageChange(scene, *plainNow, *plainBase);
            for (uint32_t coord = 0; coord < scene.PageCount(); ++coord) {
                if (!asleep[scene.SlotOf(coord)] && wokeAt[coord] == 0)
                    wokeAt[coord] = tick;
                if (sleptChange[coord] >= VISIBLE_UNITS && firstSlept[coord] == 0)
                    firstSlept[coord] = tick;
                if (plainChange[coord] >= VISIBLE_UNITS && firstPlain[coord] == 0)
                    firstPlain[coord] = tick;
            }

            const auto [gap, column] = EtaGapAt(scene, *sleptNow, *plainNow);
            if (gap > etaGap) {
                etaGap = gap;
                gapTick = tick;
                gapColumn = column;
            }

            lastGap = gap;
            if (tick >= 60)
                settledGap = std::max(settledGap, gap);
            if (tick % 20 == 0)
                gaps += std::format(" {:.1f}", gap * 100.0);
        }

        // 遅れ = 眠る段のある世界でページが見て分かるほど変わったティック − 何も眠らない世界のそれ(何も眠らない世界で変わったページだけ)
        // 遅れを数えるのは、何も眠らない世界で変わったティックにまだ眠っていたページだけ(起きる遅れ)。それより前に起きていたページの
        // 見える変わりの差は眠った間の状態の差 = 水面の差の確かめが見る(T-1663: 預かりを段ごとに比例で配ってから、起きたティックに
        // 列へ寄った預かりで「見て分かるほど」変わることが無くなり、閾値を超えるティックが数ティック前後する。記録だけ)
        int32_t maxDelay = 0;
        int32_t awakeDelay = 0;
        std::string table;
        for (uint32_t coord = 0; coord < scene.PageCount(); ++coord) {
            table += std::format(" {}:{}/{}/{}", coord, firstPlain[coord], firstSlept[coord], wokeAt[coord]);
            if (firstPlain[coord] == 0)
                continue;

            const int32_t delay = firstSlept[coord] == 0 ? static_cast<int32_t>(DAM_TICKS)
                                                         : static_cast<int32_t>(firstSlept[coord]) -
                                                               static_cast<int32_t>(firstPlain[coord]);
            if (wokeAt[coord] != 0 && wokeAt[coord] < firstPlain[coord])
                awakeDelay = std::max(awakeDelay, delay);
            else
                maxDelay = std::max(maxDelay, delay);
        }

        Log(Channel::Gpu, Level::Info,
            "起きる段: 堰を壊す ページ:眠らない世界で変わった/眠る世界で変わった/起きた ティック{}", table);
        Log(Channel::Gpu, Level::Info,
            "起きる段: 堰を壊す 水面の差 最大 {:.4f} m(ティック {}・柱 x = {})・最後 {:.4f} m・20 ティックごと(cm){}・"
            "先に起きていたページの見える変わりの差 最大 {} ティック",
            etaGap, gapTick, gapColumn, lastGap, gaps, awakeDelay);
        Expect(asleepBefore == scene.PageCount(),
               std::format("起きる段: 堰を壊す前に全部のページが眠る({} / {})", asleepBefore, scene.PageCount()));
        Expect(conserved, "起きる段: 堰を壊す 4 秒の量(セル + 預かり)が毎ティック厳密(眠らない世界も)");
        Expect(maxDelay <= 1,
               std::format("起きる段: 堰を壊す波が届いたページが見て分かるほど変わるまでの遅れ ≤ 1 ティック(最大 {})",
                           maxDelay));
        Expect(settledGap <= WAKE_ETA_GAP_SETTLED && lastGap <= WAKE_ETA_GAP_LIMIT,
               std::format("起きる段: 堰を壊す水面が何も眠らない世界と見て分からない(1 秒の後の差の最大 {:.4f} m ≤ {} "
                           "m・4 秒の終わり "
                           "{:.4f} m ≤ {} m。開けた瞬間の差の最大 {:.4f} m は判断待ち)",
                           settledGap, WAKE_ETA_GAP_SETTLED, lastGap, WAKE_ETA_GAP_LIMIT, etaGap));
        return {};
    }

    // 1 ティックの変わりの最大(静かの判定の 3 つ = 量・面の速さ・P のずれ。眠る値を測る計器。T-1535 4 本目)
    struct TickChange {
        uint32_t amount = 0;  // 単位
        double speed = 0;     // m/s
        double warm = 0;      // m²/s²
    };

    TickChange ChangeBetween(const Scene& scene, const Snapshot& before, const Snapshot& after) {
        TickChange change;
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    const uint64_t index = scene.Index(x, y, z);
                    const uint32_t a = before.amounts[index];
                    const uint32_t b = after.amounts[index];
                    change.amount = std::max(change.amount, a > b ? a - b : b - a);
                    for (uint32_t axis = 0; axis < 3; ++axis) {
                        const uint64_t address = scene.Address(x, y, z, PLANE_E, 8) + axis * 2;
                        const double speed = HalfToFloat(LoadAt<uint16_t>(after.pages, address)) -
                                             HalfToFloat(LoadAt<uint16_t>(before.pages, address));
                        change.speed = std::max(change.speed, std::abs(speed));
                    }

                    const uint64_t warm = scene.Address(x, y, z, PLANE_C, 8) + WARM_OFFSET;
                    const double difference = HalfToFloat(LoadAt<uint16_t>(after.pages, warm)) -
                                              HalfToFloat(LoadAt<uint16_t>(before.pages, warm));
                    change.warm = std::max(change.warm, std::abs(difference));
                }
            }
        }

        return change;
    }

    // 水路 60 秒: 32 m × 4 m × 8 m の水路のゆっくり減る揺れ(深さ 2 m・振れ 0.25 m・波長 16 m・摩擦 2^-8 = 約 4.3 秒で 1/e)。
    // 揺れが ε を下回る終わりの方でページが眠る。ゆっくりした流れを眠らせて止めてしまわないか(何も眠らない世界との差)・量が厳密か・眠りと起きの回数
    constexpr uint32_t CHANNEL_SAMPLES = 120;
    constexpr uint32_t CHANNEL_SAMPLE_TICKS = 30;

    std::expected<void, std::string> CheckWakeChannel(Context& context) {
        Scene scene{.pagesX = 8, .pagesY = 1, .pagesZ = 2, .dx = 0.5, .frictionShift = 8, .listStride = 3};
        const double k = 2.0 * PI / 16.0;
        FillScene(scene, [&](double x, double) { return 2.0 + 0.25 * std::cos(k * x); });
        auto slept = StartWorld(context, scene);
        auto plain = StartWorld(context, scene);
        if (!slept || !plain)
            return std::unexpected(!slept ? slept.error() : plain.error());

        auto start = ReadWorld(context, *slept, false);
        if (!start)
            return std::unexpected(start.error());

        const uint64_t startTotal = TotalAmount(*start);
        bool conserved = true;
        double etaGap = 0;
        double lastGap = 0;
        uint32_t sleeps = 0;
        uint32_t wakes = 0;
        uint32_t firstAsleep = 0;  // 最初にページが眠った読みのティック
        uint32_t allAsleep = 0;    // 最初に全部が眠った読みのティック
        std::vector<bool> before(scene.PoolPages(), false);
        std::string counts;  // 読みごとの眠ったページの数
        for (uint32_t sample = 1; sample <= CHANNEL_SAMPLES; ++sample) {
            if (auto run = RunWith(context, *slept, FLAG_SLEEP, CHANNEL_SAMPLE_TICKS); !run)
                return run;
            if (auto run = RunWith(context, *plain, 0, CHANNEL_SAMPLE_TICKS); !run)
                return run;

            auto sleptNow = ReadWorld(context, *slept, false);
            auto plainNow = ReadWorld(context, *plain, false);
            auto side = ReadSide(context, *slept);
            if (!sleptNow || !plainNow || !side)
                return std::unexpected("水路の場面を読めない");

            conserved = conserved &&
                        static_cast<int64_t>(TotalAmount(*sleptNow)) + DepositTotal(scene, *side) ==
                            static_cast<int64_t>(startTotal) &&
                        TotalAmount(*plainNow) == startTotal;
            const std::vector<bool> asleep = AsleepSlots(scene, *side);
            for (uint32_t slot = 0; slot < scene.PoolPages(); ++slot) {
                sleeps += asleep[slot] && !before[slot] ? 1 : 0;
                wakes += !asleep[slot] && before[slot] ? 1 : 0;
            }

            const auto count = static_cast<uint32_t>(rng::count(asleep, true));
            if (count != 0 && firstAsleep == 0)
                firstAsleep = sample * CHANNEL_SAMPLE_TICKS;
            if (count == scene.PoolPages() && allAsleep == 0)
                allAsleep = sample * CHANNEL_SAMPLE_TICKS;

            before = asleep;
            counts += std::format(" {}", count);
            lastGap = EtaGap(scene, *sleptNow, *plainNow);
            etaGap = std::max(etaGap, lastGap);
        }

        Log(Channel::Gpu, Level::Info,
            "起きる段: 水路 60 秒 最初に眠った {} ティック・全部が眠った {} ティック・眠った回数 {}・起きた回数 "
            "{}(読みの間 30 ティック)・"
            "水面の差 最大 {:.4f} m / 最後 {:.4f} m・眠ったページの数{}",
            firstAsleep, allAsleep, sleeps, wakes, etaGap, lastGap, counts);
        // 何も眠らない世界の最後の 1 ティックの変わり(静かの判定の ε と比べる: 量 16 単位・速さ 0.004 m/s・P 0.02 m²/s²)
        auto last = ReadWorld(context, *plain, false);
        const bool stepped = last && RunWith(context, *plain, 0, 1).has_value();
        auto next = stepped ? ReadWorld(context, *plain, false)
                            : std::expected<Snapshot, std::string>(std::unexpected("回せない"));
        if (!last || !next)
            return std::unexpected("水路の最後の変わりを読めない");

        const TickChange tail = ChangeBetween(scene, *last, *next);
        Log(Channel::Gpu, Level::Info,
            "起きる段: 水路 60 秒の後の 1 ティックの変わり(眠らない世界)量 {} 単位 / 16・面の速さ {:.5f} / 0.004 "
            "m/s・P のずれ {:.5f} / 0.02 m²/s²",
            tail.amount, tail.speed, tail.warm);
        Expect(firstAsleep != 0,
               std::format("起きる段: 揺れの収まった水路が 60 秒の中で眠る(最初 {} ティック)", firstAsleep));
        Expect(conserved, "起きる段: 水路 60 秒の量(セル + 預かり)が毎秒の半分ごとに厳密(眠らない世界も)");
        Expect(etaGap <= WAKE_ETA_GAP_LIMIT,
               std::format("起きる段: 水路 60 秒の水面が何も眠らない世界と見て分からない(差の最大 {:.4f} m ≤ {} m)",
                           etaGap, WAKE_ETA_GAP_LIMIT));
        return {};
    }

    // 眠る段の費用(--measure): 静かな水(22 × 2 × 22 ページ)を、全部が起きている間と全部が眠った後で 1 ティックの時間を比べ、
    // 半分(壁で分けた右の溜めが揺れる)の場面も測る。docs/perf.md へ
    std::expected<void, std::string> MeasureSleep(Context& context, uint32_t pagesSide, bool half) {
        Scene scene{.pagesX = pagesSide, .pagesY = 2, .pagesZ = pagesSide, .dx = 0.5, .frictionShift = 7};
        const double middle = pagesSide / 2 * 8 * scene.dx;
        const double k = 2.0 * PI / 8.0;
        FillScene(scene, [&](double x, double z) {
            return half && x > middle ? 6.25 + 0.2 * std::cos(k * x) * std::cos(k * z) : 6.25;
        });
        if (half)
            MarkWalls(scene, [&](uint32_t x, uint32_t, uint32_t) { return x == pagesSide / 2 * 8; });

        const uint32_t flags = context.flags;
        context.flags = FLAG_SLEEP;
        auto world = CreateWorld(context, scene);
        if (!world || !InitWorld(context, *world, Solve::Float32)) {
            context.flags = flags;
            return std::unexpected("眠る段の測りの場面を作れない");
        }

        const auto timed = [&](uint32_t ticks) -> std::expected<double, std::string> {
            auto stamps = RunTicks(context, *world, Solve::Float32, ticks, true);
            if (!stamps)
                return std::unexpected(stamps.error());

            std::vector<double> totals;
            const uint32_t perTick = STAGES + 1;
            for (uint32_t tick = 0; tick < ticks && (tick + 1) * perTick <= stamps->size(); ++tick) {
                const uint64_t* at = stamps->data() + tick * perTick;
                totals.push_back(static_cast<double>(at[STAGES] - at[0]) / context.ticksPerMillisecond);
            }

            rng::sort(totals);
            return totals.empty() ? 0.0 : totals[totals.size() / 2];
        };

        auto awake = timed(20);  // 初めの 20 ティック(静かなティックを数えている間 = 全部が起きている)
        const bool rest = awake && RunTicks(context, *world, Solve::Float32, 60, false).has_value();
        auto after = rest ? timed(30) : std::expected<double, std::string>(std::unexpected("回せない"));
        auto side = ReadSide(context, *world);
        context.flags = flags;
        if (!awake || !after || !side)
            return std::unexpected(!side ? side.error() : "眠る段の測りを回せない");

        const std::vector<bool> asleep = AsleepSlots(world->scene, *side);
        const auto sleeping = static_cast<uint32_t>(rng::count(asleep, true));
        Log(Channel::Gpu, Level::Info,
            "| 眠る段 | {}×2×{} ページ{} | 起きている間 {:.3f} ms | 110 ティック後 {:.3f} ms | 眠ったページ {} / {} |",
            pagesSide, pagesSide, half ? "(右半分が揺れる)" : "(静かな水)", *awake, *after, sleeping,
            world->scene.PoolPages());
        return {};
    }

    // ===== T-1535 5 本目: 眠りと起きの繰り返しの原因を数える(--wake-trace)=====
    // 1 ティックずつ回して見出しを読み、起きたページを前の読みのウェイクの要求の bit で分ける(LqWakeList は次のティックの初めに
    // 前のティックの Velocity・Apply・Settle が立てた bit を読む = ティックの終わりの読みがそのまま原因)。境の面の速さの比べ
    // (起きた隣が計算した速さのスクラッチ − 凍った面 E)と預かりの大きさも、起きる前のティックの値を残す。
    std::expected<std::vector<float>, std::string> ReadVelocity(const Context& context, const World& world) {
        const uint64_t bytes = world.scene.CellCount() * 12;  // f32 × 3(+x・+y・+z)= 速さのスクラッチの頭
        const ComPtr<ID3D12Resource> back = gpu::CreateBuffer(context.device, bytes, gpu::BufferKind::Readback);
        ID3D12GraphicsCommandList10* list = context.queue->Begin();
        if (!back || list == nullptr)
            return std::unexpected("速さのスクラッチの読み戻しを作れない");

        list->CopyBufferRegion(back.Get(), 0, world.velocity.Get(), 0, bytes);
        std::vector<float> speeds(bytes / 4);
        if (!context.queue->ExecuteAndWait() || !gpu::ReadBuffer(back.Get(), std::as_writable_bytes(std::span(speeds))))
            return std::unexpected("速さのスクラッチを読み戻せない");

        return speeds;
    }

    // スリープしたページの、速さのスクラッチと凍った面 E の差の最大(m/s)
    double FrozenDeviation(const Scene& scene, uint32_t slot, const std::vector<float>& speeds, const Snapshot& now) {
        double most = 0;
        for (uint32_t local = 0; local < PAGE_CELLS; ++local) {
            const uint64_t cell = uint64_t{slot} * PAGE_CELLS + local;
            for (uint32_t axis = 0; axis < 3; ++axis) {
                const uint64_t address = cell / PAGE_CELLS * PAGE_BYTES + PLANE_E + local * 8 + axis * 2;
                const double frozen = HalfToFloat(LoadAt<uint16_t>(now.pages, address));
                most = std::max(most, std::abs(speeds[cell * 3 + axis] - frozen));
            }
        }

        (void)scene;
        return most;
    }

    uint32_t DepositMagnitude(uint32_t slot, const std::vector<uint32_t>& side) {
        using namespace bicameral::cell_page;
        uint32_t total = 0;
        for (uint32_t face = 0; face < CP_FACES; ++face) {
            const auto deposit = static_cast<int32_t>(side[CpDepositWord(slot, face, CP_FACE_LIQUID)]);
            total += static_cast<uint32_t>(std::abs(deposit));
        }

        return total;
    }

    constexpr uint32_t WAKE_DEPOSIT_UNITS = 16 * 64;  // 預かりで起きる量(LQ_WAKE_DEPOSIT_UNITS。ADR-0637)

    constexpr uint32_t FLAG_SLEEP_EPS_SHIFT = 8;  // 比べだけ: 眠る値の ε の倍率 − 1(bit 8〜10。LQ_FLAG_SLEEP_EPS_SHIFT)

    uint32_t EpsScaleOf(uint32_t flags) {
        return 1 + ((flags >> FLAG_SLEEP_EPS_SHIFT) & 7);
    }

    struct WakeTrace {
        // --- 起きた原因(起きる前のティックの終わりの bit)---
        uint32_t neighbor = 0;  // CP_WAKE_NEIGHBOR だけ
        uint32_t deposit = 0;   // CP_WAKE_DEPOSIT だけ(預かりが閾値に届いた)
        uint32_t both = 0;      // 両方
        uint32_t other = 0;     // コマンドなど

        // --- 起きる前のティックの値の分布 ---
        std::array<uint32_t, 5> deviation{};  // 境の面の速さ − 凍った値: < 0.006・< 0.01・< 0.02・< 0.05・それ以上(m/s)
        std::array<uint32_t, 5> amount{};     // 預かりの大きさ: < 64・< 256・< 1024・< 4096・それ以上(単位)

        // --- 眠り ---
        uint32_t sleeps = 0;
        uint64_t asleepTicks = 0;    // 眠ったページ × ティック(後半)
        uint64_t pageTicks = 0;      // ページ × ティック(後半)
        uint32_t neighborEarly = 0;  // 眠った後 4 ティック以内に境の面の速さで起きた
        std::string series;          // 60 ティックごとの眠ったページの数
        uint64_t asleepSum = 0;      // 眠りの長さの和(ティック。起きた時に足す)

        // --- 起きたページが眠れない訳(後半)---
        uint32_t spikeResets = 0;  // 1 ティックの変わりが ε を超えて数えが 0 に
        uint32_t driftResets = 0;  // 32 ティック静かだったが和が上限を超えて測り直し
        // 起きたページの 1 ティックの変わり(ε = 16 の整数。ページの最大)の分布: < 12・< 16・< 24・< 32・それ以上 × 量・面の速さ・P のずれ
        std::array<std::array<uint32_t, 5>, 3> change{};
        std::array<double, 3> changeSum{};  // 平均を出す和
        uint64_t changeTicks = 0;
        double etaGap = 0;  // 何も眠らない世界との水面の差の最大(m。30 ティックごと)
        // 何も眠らない世界の 1 ティックの変わり(後半・全部のページ。眠る世界と同じ分け方 = 揺れの床)
        std::array<std::array<uint32_t, 5>, 3> plainChange{};
        std::array<double, 3> plainSum{};
        uint64_t plainTicks = 0;
    };

    // ページごとの 1 ティックの変わり(16 = 今の ε: 量 16 単位・面の速さ 0.004 m/s・P のずれ 0.02 m²/s²)
    std::vector<std::array<double, 3>> PageChanges(const Scene& scene, const Snapshot& before, const Snapshot& after) {
        std::vector<std::array<double, 3>> changes(scene.PoolPages(), std::array<double, 3>{});
        for (uint32_t y = 0; y < scene.Y(); ++y) {
            for (uint32_t z = 0; z < scene.Z(); ++z) {
                for (uint32_t x = 0; x < scene.X(); ++x) {
                    const uint32_t slot = scene.SlotOf((x / 8) + scene.pagesX * ((z / 8) + scene.pagesZ * (y / 8)));
                    const uint64_t index = scene.Index(x, y, z);
                    const double amount = std::abs(static_cast<double>(after.amounts[index]) -
                                                   static_cast<double>(before.amounts[index]));
                    std::array<double, 3>& page = changes[slot];
                    page[0] = std::max(page[0], amount);
                    for (uint32_t axis = 0; axis < 3; ++axis) {
                        const uint64_t address = scene.Address(x, y, z, PLANE_E, 8) + axis * 2;
                        const double speed = HalfToFloat(LoadAt<uint16_t>(after.pages, address)) -
                                             HalfToFloat(LoadAt<uint16_t>(before.pages, address));
                        page[1] = std::max(page[1], std::abs(speed) * 16.0 / 0.004);
                    }

                    const uint64_t warm = scene.Address(x, y, z, PLANE_C, 8) + WARM_OFFSET;
                    const double difference = HalfToFloat(LoadAt<uint16_t>(after.pages, warm)) -
                                              HalfToFloat(LoadAt<uint16_t>(before.pages, warm));
                    page[2] = std::max(page[2], std::abs(difference) * 16.0 / 0.02);
                }
            }
        }

        return changes;
    }

    uint32_t BinOf(double value, std::span<const double> limits) {
        uint32_t bin = 0;
        while (bin < limits.size() && value >= limits[bin])
            ++bin;
        return bin;
    }

    // world を ticks ティック回して原因を数える(change はティックの前に呼ぶ = 堰を外すなど)
    template <typename Change>
    std::expected<WakeTrace, std::string> TraceWakes(Context& context, World& world, World* plain, uint32_t ticks,
                                                     uint32_t flags, Change change) {
        using namespace bicameral::cell_page;
        const Scene& scene = world.scene;
        constexpr std::array<double, 4> DEVIATION_LIMITS = {0.006, 0.01, 0.02, 0.05};
        constexpr std::array<double, 4> AMOUNT_LIMITS = {64, 256, 1024, 4096};
        WakeTrace trace;
        std::vector<uint32_t> before(scene.PoolPages(), 0);  // 前の読みの bit
        std::vector<bool> wasAsleep(scene.PoolPages(), false);
        std::vector<double> deviationBefore(scene.PoolPages(), 0);
        std::vector<uint32_t> amountBefore(scene.PoolPages(), 0);
        std::vector<uint32_t> sleptAt(scene.PoolPages(), 0);
        std::vector<uint32_t> quietBefore(scene.PoolPages(), 0);
        std::optional<Snapshot> previous;
        std::optional<Snapshot> previousPlain;
        constexpr std::array<double, 4> CHANGE_LIMITS = {12, 16, 24, 32};
        for (uint32_t tick = 1; tick <= ticks; ++tick) {
            if (auto changed = change(tick); !changed)
                return std::unexpected(changed.error());
            if (auto run = RunWith(context, world, flags, 1); !run)
                return std::unexpected(run.error());
            if (plain != nullptr) {
                if (auto run = RunWith(context, *plain, 0, 1); !run)
                    return std::unexpected(run.error());
            }

            auto side = ReadSide(context, world);
            auto speeds = ReadVelocity(context, world);
            auto now = ReadWorld(context, world, false);
            if (!side || !speeds || !now)
                return std::unexpected("原因の読みに失敗");

            if (plain != nullptr && (tick % 30 == 0 || tick > ticks / 2)) {
                auto other = ReadWorld(context, *plain, false);
                if (!other)
                    return std::unexpected(other.error());
                if (tick % 30 == 0)
                    trace.etaGap = std::max(trace.etaGap, EtaGap(scene, *now, *other));
                if (previousPlain && tick > ticks / 2) {
                    for (const std::array<double, 3>& page : PageChanges(scene, *previousPlain, *other)) {
                        for (uint32_t part = 0; part < 3; ++part) {
                            ++trace.plainChange[part][BinOf(page[part], CHANGE_LIMITS)];
                            trace.plainSum[part] += page[part];
                        }
                        ++trace.plainTicks;
                    }
                }
                previousPlain = std::move(*other);
            }

            const std::vector<bool> asleep = AsleepSlots(scene, *side);
            const bool late = tick > ticks / 2;
            std::vector<std::array<double, 3>> changes;
            if (previous && late)
                changes = PageChanges(scene, *previous, *now);
            uint32_t count = 0;
            for (uint32_t slot = 0; slot < scene.PoolPages(); ++slot) {
                count += asleep[slot] ? 1 : 0;
                const uint32_t quiet = (*side)[CpSideWord(slot, CP_H_QUIET)] & 0xFFFF;
                if (late && !asleep[slot] && !wasAsleep[slot]) {
                    trace.spikeResets += quiet == 0 && quietBefore[slot] != 0 && quietBefore[slot] + 1 < 32 ? 1 : 0;
                    trace.driftResets += quiet == 0 && quietBefore[slot] + 1 >= 32 ? 1 : 0;
                    for (uint32_t part = 0; part < 3 && !changes.empty(); ++part) {
                        ++trace.change[part][BinOf(changes[slot][part], CHANGE_LIMITS)];
                        trace.changeSum[part] += changes[slot][part];
                    }
                    trace.changeTicks += changes.empty() ? 0 : 1;
                }

                quietBefore[slot] = quiet;
                if (asleep[slot] && !wasAsleep[slot]) {
                    ++trace.sleeps;
                    sleptAt[slot] = tick;
                }

                if (!asleep[slot] && wasAsleep[slot]) {
                    const uint32_t bits = before[slot];
                    const bool byNeighbor = (bits & CP_WAKE_NEIGHBOR) != 0;
                    const bool byDeposit = (bits & CP_WAKE_DEPOSIT) != 0 &&
                                           amountBefore[slot] >= WAKE_DEPOSIT_UNITS * EpsScaleOf(flags);
                    if ((bits & ~(CP_WAKE_NEIGHBOR | CP_WAKE_DEPOSIT)) != 0)
                        ++trace.other;
                    else if (byNeighbor && byDeposit)
                        ++trace.both;
                    else if (byNeighbor)
                        ++trace.neighbor;
                    else
                        ++trace.deposit;

                    trace.neighborEarly += byNeighbor && tick - sleptAt[slot] <= 4 ? 1 : 0;
                    trace.asleepSum += tick - sleptAt[slot];
                    ++trace.deviation[BinOf(deviationBefore[slot], DEVIATION_LIMITS)];
                    ++trace.amount[BinOf(amountBefore[slot], AMOUNT_LIMITS)];
                }

                before[slot] = (*side)[CpSideWord(slot, CP_H_WAKE)];
                deviationBefore[slot] = asleep[slot] ? FrozenDeviation(scene, slot, *speeds, *now) : 0.0;
                amountBefore[slot] = DepositMagnitude(slot, *side);
            }

            if (tick > ticks / 2) {
                trace.asleepTicks += count;
                trace.pageTicks += scene.PoolPages();
            }

            if (tick % 60 == 0)
                trace.series += std::format(" {}", count);
            wasAsleep = asleep;
            previous = std::move(*now);
        }

        return trace;
    }

    void LogTrace(std::string_view name, const WakeTrace& trace) {
        Log(Channel::Gpu, Level::Info,
            "原因 | {} | 眠った {} 回 | 起きた: 境の面の速さ {}・預かり {}・両方 {}・ほか {} | 眠って 4 "
            "ティック以内に境の面の速さで {} | "
            "後半に眠っていた割合 {:.1f} % | 起きる前の速さの差(<0.006/<0.01/<0.02/<0.05/以上 m/s){} {} {} {} {} | "
            "起きる前の預かり(<64/<256/<1024/<4096/以上){} {} {} {} {} | 60 ティックごとの眠ったページ{}",
            name, trace.sleeps, trace.neighbor, trace.deposit, trace.both, trace.other, trace.neighborEarly,
            trace.pageTicks == 0 ? 0.0 : 100.0 * static_cast<double>(trace.asleepTicks) / trace.pageTicks,
            trace.deviation[0], trace.deviation[1], trace.deviation[2], trace.deviation[3], trace.deviation[4],
            trace.amount[0], trace.amount[1], trace.amount[2], trace.amount[3], trace.amount[4], trace.series);
        const uint32_t woke = trace.neighbor + trace.deposit + trace.both + trace.other;
        const double ticks = static_cast<double>(std::max<uint64_t>(trace.changeTicks, 1));
        Log(Channel::Gpu, Level::Info,
            "原因 | {} | 何も眠らない世界との水面の差の最大 {:.4f} m | 眠りの長さの平均 {:.0f} ティック | "
            "後半の起きたページ: 数えが ε で 0 に {} 回・32 "
            "ティックの和で測り直し {} 回 | "
            "1 ティックの変わり(ε = 16。<12/<16/<24/<32/以上・平均)量 {} {} {} {} {} {:.1f}・面の速さ {} {} {} {} {} "
            "{:.1f}・"
            "P のずれ {} {} {} {} {} {:.1f}",
            name, trace.etaGap, woke == 0 ? 0.0 : static_cast<double>(trace.asleepSum) / woke, trace.spikeResets,
            trace.driftResets, trace.change[0][0], trace.change[0][1], trace.change[0][2], trace.change[0][3],
            trace.change[0][4], trace.changeSum[0] / ticks, trace.change[1][0], trace.change[1][1], trace.change[1][2],
            trace.change[1][3], trace.change[1][4], trace.changeSum[1] / ticks, trace.change[2][0], trace.change[2][1],
            trace.change[2][2], trace.change[2][3], trace.change[2][4], trace.changeSum[2] / ticks);
        const double plainTicks = static_cast<double>(std::max<uint64_t>(trace.plainTicks, 1));
        Log(Channel::Gpu, Level::Info,
            "原因 | {} | 何も眠らない世界の後半の 1 ティックの変わり(同じ分け方)量 {} {} {} {} {} {:.1f}・面の速さ {} "
            "{} {} {} {} "
            "{:.1f}・P のずれ {} {} {} {} {} {:.1f}",
            name, trace.plainChange[0][0], trace.plainChange[0][1], trace.plainChange[0][2], trace.plainChange[0][3],
            trace.plainChange[0][4], trace.plainSum[0] / plainTicks, trace.plainChange[1][0], trace.plainChange[1][1],
            trace.plainChange[1][2], trace.plainChange[1][3], trace.plainChange[1][4], trace.plainSum[1] / plainTicks,
            trace.plainChange[2][0], trace.plainChange[2][1], trace.plainChange[2][2], trace.plainChange[2][3],
            trace.plainChange[2][4], trace.plainSum[2] / plainTicks);
    }

    // all = 眠る値の ε の倍率 1〜4 を並べる(--wake-trace-all)。無ければ今の値だけ
    std::expected<void, std::string> TraceWakeCauses(Context& context, bool all) {
        for (const uint32_t scale : {1u, 2u, 3u, 4u}) {
            if (!all && scale != 1)
                break;

            const uint32_t flags = FLAG_SLEEP | ((scale - 1) << FLAG_SLEEP_EPS_SHIFT);
            const std::string tag = std::format(" ε × {}", scale);
            // 水路 60 秒(CheckWakeChannel と同じ場面)
            {
                Scene scene{.pagesX = 8, .pagesY = 1, .pagesZ = 2, .dx = 0.5, .frictionShift = 8, .listStride = 3};
                const double k = 2.0 * PI / 16.0;
                FillScene(scene, [&](double x, double) { return 2.0 + 0.25 * std::cos(k * x); });
                auto world = StartWorld(context, scene);
                auto plain = StartWorld(context, scene);
                if (!world || !plain)
                    return std::unexpected(!world ? world.error() : plain.error());

                auto trace = TraceWakes(context, *world, &*plain, 3600, flags,
                                        [](uint32_t) -> std::expected<void, std::string> { return {}; });
                if (!trace)
                    return std::unexpected(trace.error());
                LogTrace("水路 60 秒" + tag, *trace);
            }

            // 堰を壊す(全部が眠った後に開けて 20 秒)
            {
                auto world = StartWorld(context, DamScene());
                auto plain = StartWorld(context, DamScene());
                if (!world || !plain)
                    return std::unexpected(!world ? world.error() : plain.error());

                auto trace = TraceWakes(context, *world, &*plain, DAM_SETTLE_TICKS + 1200, flags,
                                        [&](uint32_t tick) -> std::expected<void, std::string> {
                                            if (tick != DAM_SETTLE_TICKS + 1)
                                                return {};
                                            if (auto removed = RemoveDam(context, *plain, WAKE_DAM_X); !removed)
                                                return removed;
                                            return RemoveDam(context, *world, WAKE_DAM_X);
                                        });
                if (!trace)
                    return std::unexpected(trace.error());
                LogTrace("堰を壊す 20 秒" + tag, *trace);
            }
        }

        return {};
    }

    // ===== T-1622: 時間幅を場所で変える 1 本目(ADR-0632・D-765)=====
    // ページの見出しの時間幅と位相・窓の途中のページを一覧から外して凍らせる(スリープした隣と同じ扱い)の確かめ。
    // T-1623(ADR-0650): 各パスが面の時間幅(進む側の短い方)× dt で進む = 毎ティックとの水面の差が 1 本目(進むティックに dt だけ)より縮む
    struct MultirateRecord {
        bool conserved = true;               // セル + 預かり が毎ティック ビット単位で同じ
        uint32_t waitingMax = 0;             // 1 ティックに待つページの数の最大
        std::array<uint32_t, 4> log2Last{};  // 最後のティックの時間幅(k)ごとのページの数
        Snapshot last;
    };

    // 堤を抜く 32 m × 4 m(左 8 m が 2.5 m・右 1 m・壁なし)。位相の組はページ 0〜3 と 4〜7(LQ_PHASE_CHUNK_SHIFT 2)
    Scene MultirateScene() {
        Scene scene{.pagesX = 8, .pagesY = 1, .pagesZ = 1, .dx = 0.5, .frictionShift = 7, .listStride = 3};
        FillScene(scene, [](double x, double) { return x < 8.0 ? 2.5 : 1.0; });
        return scene;
    }

    std::expected<MultirateRecord, std::string> RunMultirate(Context& context, const Scene& scene, uint32_t flags,
                                                             uint32_t ticks) {
        using namespace bicameral::cell_page;
        auto world = StartWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());

        auto start = ReadWorld(context, *world, false);
        if (!start)
            return std::unexpected(start.error());

        const auto startTotal = static_cast<int64_t>(TotalAmount(*start));
        MultirateRecord record;
        for (uint32_t tick = 0; tick < ticks; ++tick) {
            if (auto run = RunWith(context, *world, flags, 1); !run)
                return std::unexpected(run.error());

            auto snapshot = ReadWorld(context, *world, tick + 1 == ticks);
            auto side = ReadSide(context, *world);
            if (!snapshot || !side)
                return std::unexpected(!snapshot ? snapshot.error() : side.error());

            const int64_t total = static_cast<int64_t>(TotalAmount(*snapshot)) + DepositTotal(scene, *side);
            record.conserved = record.conserved && total == startTotal && snapshot->noSlot == 0;
            uint32_t waiting = 0;
            record.log2Last.fill(0);
            for (uint32_t slot = 0; slot < scene.PoolPages(); ++slot) {
                const uint32_t pageFlags = (*side)[CpSideWord(slot, CP_H_FLAGS)];
                waiting += (pageFlags & CP_FLAG_WAITING) != 0 ? 1 : 0;
                ++record.log2Last[std::min<uint32_t>(CpStepLog2(pageFlags), 3)];
            }

            record.waitingMax = std::max(record.waitingMax, waiting);
            record.last = std::move(*snapshot);
        }

        return record;
    }

    std::expected<void, std::string> CheckCommandConsumed(Context& context);

    std::expected<void, std::string> CheckMultirate(Context& context) {
        constexpr uint32_t TICKS = 240;

        // ① 時間幅 1 だけ(1 レベル = 目標 k 0)は前の形とビット単位で同じ(3 次元の波・堤を抜く)
        for (const bool wave : {true, false}) {
            const Scene scene = wave ? CostScene(4, 1) : MultirateScene();
            Snapshot runs[2];
            for (uint32_t run = 0; run < 2; ++run) {
                auto world = StartWorld(context, scene);
                if (!world)
                    return std::unexpected(world.error());
                if (auto ran = RunWith(context, *world, run == 0 ? 0 : FLAG_MULTIRATE, 120); !ran)
                    return ran;

                auto end = ReadWorld(context, *world, true);
                if (!end)
                    return std::unexpected(end.error());

                runs[run] = std::move(*end);
            }

            Expect(runs[0].pages == runs[1].pages && runs[0].pressure == runs[1].pressure,
                   std::format("T-1622: 時間幅 1 だけ({})は時間幅の段なしとページ・P がビット単位で同じ",
                               wave ? "3 次元の波" : "堤を抜く"));
        }

        // ② 時間幅 2・4・8(比べの値で目標に 1〜3 を足す)= 位相の組 2 つの境目が窓ごとに凍る。量は毎ティック厳密・2 回で同じ
        auto plain = RunMultirate(context, MultirateScene(), 0, TICKS);
        if (!plain)
            return std::unexpected(plain.error());

        // 2 本目(T-1623・境目の面が 2 回流れる・速い流れで細かくしない)の 4 秒の水面の差(m。2026-12-14 RTX)。
        // T-1663(長い側の境目の Neumann・速い流れで細かくする・預かりを段ごとに比例で配る)はこれより小さい
        constexpr std::array<double, 4> GAP_T1623 = {0.0, 0.423, 0.253, 0.544};
        for (const uint32_t extra : {1u, 2u, 3u}) {
            const uint32_t flags = FLAG_MULTIRATE | (extra << FLAG_STEP_EXTRA_SHIFT);
            auto first = RunMultirate(context, MultirateScene(), flags, TICKS);
            auto second = RunMultirate(context, MultirateScene(), flags, TICKS);
            if (!first || !second)
                return std::unexpected(!first ? first.error() : second.error());

            const uint32_t pages = MultirateScene().PageCount();
            Expect(first->conserved && second->conserved,
                   std::format("T-1622: 時間幅 {}(位相の組 2 つ)の液体の量(セル + 預かり)が毎ティック ビット単位で同じ",
                               1u << extra));
            uint32_t above = 0;
            for (uint32_t k = extra + 1; k < 4; ++k)
                above += first->log2Last[k];
            Expect(
                first->waitingMax > 0 && first->log2Last[extra] > 0 && above == 0,
                std::format("T-1622: 時間幅 {} で窓の途中のページが待つ(1 ティックの最大 {} ページ)・最後に {} ページの"
                            "うち k {} があり、それより粗いページは無い(速い流れの所は細かい。k ごと {}/{}/{}/{})",
                            1u << extra, first->waitingMax, pages, extra, first->log2Last[0], first->log2Last[1],
                            first->log2Last[2], first->log2Last[3]));
            Expect(first->last.pages == second->last.pages,
                   std::format("T-1622: 時間幅 {} を 2 回流してページがビット単位で同じ", 1u << extra));
            const double gap = EtaGap(MultirateScene(), plain->last, first->last);
            Expect(
                gap < GAP_T1623[extra],
                std::format("T-1663: 時間幅 {} の 4 秒の水面の差(毎ティックと){:.3f} m が 2 本目の {:.3f} m より小さい",
                            1u << extra, gap, GAP_T1623[extra]));
        }

        if (auto command = CheckCommandConsumed(context); !command)
            return command;

        // ② W-2 の水路(深さ 2.25 m・λ 4 m)の下流 1 m(案 C = レベル 1 は時間幅 2)の跳ね返りが打ち切りの線 5 % の内・量が厳密
        // (一様 0.5 m の毎ティックと比べる = T-1577 の試作の物差し。試作 joint の x2 = 1.8 %)
        const uint32_t saved = context.flags;
        context.flags = 0;
        auto uniform = RunChannel(context, false, 2.25, 4.0);
        context.flags = FLAG_MULTIRATE;
        auto rate = RunChannel(context, true, 2.25, 4.0);
        context.flags = saved;
        if (!uniform || !rate)
            return std::unexpected(!uniform ? uniform.error() : rate.error());

        double difference = 0;
        for (size_t tick = 0; tick < std::min(uniform->etaA.size(), rate->etaA.size()); ++tick)
            difference = std::max(difference, std::abs(uniform->etaA[tick] - rate->etaA[tick]));

        const double percent = 100.0 * difference / uniform->incoming;
        Expect(rate->conserved && percent <= 5.0, std::format("T-1663: W-2 の水路の案 C(下流 1 m を時間幅 2)の跳ね返り "
                                                              "{:.1f} % ≤ 5 %(試作 1.8 %)・量(セル + 預かり)が"
                                                              "毎ティック厳密",
                                                              percent));
        return {};
    }

    // ③ 起きて進むページのコマンドの要求は、読んだティックに消える(T-1663。前は消えず、そのページは時間幅 1 のままだった)
    std::expected<void, std::string> CheckCommandConsumed(Context& context) {
        using namespace bicameral::cell_page;
        const Scene scene = MultirateScene();
        const uint32_t flags = FLAG_MULTIRATE | (2u << FLAG_STEP_EXTRA_SHIFT) | FLAG_NO_REFINE;
        auto world = StartWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());
        if (auto run = RunWith(context, *world, flags, 40); !run)
            return run;

        auto side = ReadSide(context, *world);
        if (!side)
            return std::unexpected(side.error());

        // この試験の世界は器の取る要求を通さずに置く = CP_FLAG_IN_USE が立たない。ページは場面の位置から数える
        for (uint32_t coord = 0; coord < scene.PageCount(); ++coord)
            (*side)[CpSideWord(scene.SlotOf(coord), CP_H_WAKE)] |= CP_WAKE_COMMAND;

        if (!Upload(context, world->pageSide.Get(), std::as_bytes(std::span(*side))))
            return std::unexpected("コマンドのウェイクの要求を送れない");
        if (auto run = RunWith(context, *world, flags, 1); !run)
            return run;

        auto refined = ReadSide(context, *world);
        if (auto run = RunWith(context, *world, flags, 8); !run)
            return run;

        auto after = ReadSide(context, *world);
        if (!refined || !after)
            return std::unexpected(!refined ? refined.error() : after.error());

        uint32_t stepped = 0;
        uint32_t commands = 0;
        uint32_t coarse = 0;
        for (uint32_t coord = 0; coord < scene.PageCount(); ++coord) {
            const uint32_t slot = scene.SlotOf(coord);
            stepped += CpStepTicks((*refined)[CpSideWord(slot, CP_H_FLAGS)]) != 0 ? 1 : 0;
            commands += ((*after)[CpSideWord(slot, CP_H_WAKE)] & CP_WAKE_COMMAND) != 0 ? 1 : 0;
            coarse += CpStepLog2((*after)[CpSideWord(slot, CP_H_FLAGS)]) == 2 ? 1 : 0;
        }

        Expect(
            stepped == scene.PageCount() && commands == 0 && coarse == scene.PageCount(),
            std::format(
                "T-1663: 時間幅 4 でコマンドの要求を受けたページは次のティックに全部進み({}/{})、要求は消え(残り {})、"
                "8 ティック後に時間幅 4 へ戻る({}/{})",
                stepped, scene.PageCount(), commands, coarse, scene.PageCount()));
        return {};
    }

    // ===== T-1663: 時間幅の差の原因の測り(--multirate)=====
    // 堤を抜く場面(MultirateScene)を時間幅 1〜8 × 位相(組 2 つ / 全部 0)× 速い流れで細かくする(既定 / しない)で回し、毎ティックとの
    // 水面の差を 0.5・1・2・4 秒で・面の速さの最大(4 ティックごと)・|v| 幅 dt / dx > 1 の面の累計・壁の時計を並べる。
    // 続けて W-2 の水路(深さ 2.25 m・λ 4 / 8 m)で、時間幅の境目の跳ね返り ÷ 入った波を T-1577 の CPU の試作(joint)の値と並べる
    struct MultirateTrace {
        std::array<double, 4> gaps{};  // 0.5・1・2・4 秒の水面の差(毎ティックと。m)
        double speedMax = 0;           // 面の速さの最大(m/s)
        uint32_t fastFaces = 0;
        std::array<uint32_t, 4> log2Last{};
        double seconds = 0;  // 壁の時計(読み戻しを含む)
    };

    constexpr std::array<uint32_t, 4> MULTIRATE_MARKS = {30, 60, 120, 240};

    std::expected<void, std::string> MultirateChannel(Context& context);

    std::expected<MultirateTrace, std::string> TraceMultirate(Context& context, uint32_t flags,
                                                              const std::array<Snapshot, 4>* plain,
                                                              std::array<Snapshot, 4>* keep) {
        using namespace bicameral::cell_page;
        const Scene scene = MultirateScene();
        auto world = StartWorld(context, scene);
        if (!world)
            return std::unexpected(world.error());

        MultirateTrace trace;
        const auto begin = std::chrono::steady_clock::now();
        uint32_t mark = 0;
        for (uint32_t tick = 1; tick <= MULTIRATE_MARKS.back(); ++tick) {
            if (auto run = RunWith(context, *world, flags, 1); !run)
                return std::unexpected(run.error());

            const bool atMark = tick == MULTIRATE_MARKS[mark];
            if (tick % 4 != 0 && !atMark)
                continue;

            auto snapshot = ReadWorld(context, *world, false);
            if (!snapshot)
                return std::unexpected(snapshot.error());

            trace.speedMax = std::max(trace.speedMax, MaxFaceSpeed(*world, *snapshot));
            trace.fastFaces = snapshot->fastFaces;
            if (!atMark)
                continue;

            if (plain != nullptr)
                trace.gaps[mark] = EtaGap(scene, (*plain)[mark], *snapshot);
            if (keep != nullptr)
                (*keep)[mark] = std::move(*snapshot);
            ++mark;
        }

        trace.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        auto side = ReadSide(context, *world);
        if (!side)
            return std::unexpected(side.error());

        for (uint32_t slot = 0; slot < scene.PoolPages(); ++slot)
            ++trace.log2Last[std::min<uint32_t>(CpStepLog2((*side)[CpSideWord(slot, CP_H_FLAGS)]), 3)];

        return trace;
    }

    std::expected<void, std::string> MeasureMultirate(Context& context) {
        std::array<Snapshot, 4> plain;
        auto reference = TraceMultirate(context, 0, nullptr, &plain);
        if (!reference)
            return std::unexpected(reference.error());

        Log(Channel::Gpu, Level::Info, "堤を抜く 32 m(毎ティック: 面の速さの最大 {:.2f} m/s・速い面 {}・{:.1f} 秒)",
            reference->speedMax, reference->fastFaces, reference->seconds);
        Log(Channel::Gpu, Level::Info,
            "| 時間幅 | 位相 | 細かくする | 差 0.5 秒 | 1 秒 | 2 秒 | 4 秒 | 速さの最大 | 最大 v 幅 dt/dx | 速い面 | k "
            "ごと(最後)| 秒 |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|---|---|---|---|---|");
        for (const uint32_t extra : {1u, 2u, 3u}) {
            for (const bool phaseOne : {false, true}) {
                for (const uint32_t refine : {1u, 0u, 2u, 5u}) {  // 5 = 細かくしない・Neumann なし(T-1623 の形)
                    const uint32_t flags = FLAG_MULTIRATE | (extra << FLAG_STEP_EXTRA_SHIFT) |
                                           ((refine & 3u) << FLAG_REFINE_SHIFT) | (phaseOne ? FLAG_PHASE_ONE : 0u) |
                                           (refine == 5u ? FLAG_NO_NEUMANN : 0u);
                    auto trace = TraceMultirate(context, flags, &plain, nullptr);
                    if (!trace)
                        return std::unexpected(trace.error());

                    const double courant = trace->speedMax * (1u << extra) * TICK_SECONDS / MultirateScene().dx;
                    Log(Channel::Gpu, Level::Info,
                        "| {} | {} | {} | {:.3f} | {:.3f} | {:.3f} | {:.3f} | {:.2f} | {:.2f} | {} | {}/{}/{}/{} | "
                        "{:.1f} |",
                        1u << extra, phaseOne ? "全部 0" : "組 2 つ",
                        refine == 5u ? "しない・Neumann なし"
                                     : (refine == 1u ? "しない" : (refine == 2u ? "1.0" : "既定 0.5")),
                        trace->gaps[0], trace->gaps[1], trace->gaps[2], trace->gaps[3], trace->speedMax, courant,
                        trace->fastFaces, trace->log2Last[0], trace->log2Last[1], trace->log2Last[2],
                        trace->log2Last[3], trace->seconds);
                }
            }
        }

        return MultirateChannel(context);
    }

    // ===== T-1664: 時間幅 4・8 の位相の組の境目(--phase-border)=====
    // W-2 の水路(一様 0.5 m・深さ 2.25 m)で、位相の並び(境目 1 つ → 組ごとに 2 つの位相 → 0〜3)と比べの flags(Neumann なし・移流なし・
    // 面の速さ f32・細かくしない)を変え、跳ね返り ÷ 入った波を同じ flags の毎ティック(時間幅の段なし)と比べる。
    // CPU の試作(tools/liquid_multirate_proto bench_mr.py joint。λ 4 / 8 m)の値: 境目 1 つ ph4 5.4 / 4.3 %・組ごとに 0 と 1 pc4 18.3 / 17.0 %・
    // 0 と 2 pd4 20.1 / 18.7 %・0〜3 pa4 14.9 / 13.7 %・時間幅 8 の 0〜7 pa8 45.7 / 48.3 %(通った波 141 / 146 % = 試作でも育つ)。
    // 同じ時間幅の境目を Neumann にしない形(T-1664 の既定 = MR_VARIANT=D): ph4 5.2 / 5.9 %・pc4 20.0 / 22.0 %・pd4 21.9 / 23.8 %・
    // pa4 16.2 / 18.4 %・pa8 16.8 / 19.7 %・ph8 は Neumann の有無で同じ形(境目 1 つ)。
    // 行は --rows=0,3 で、波長は --lambda=8 で選べる(GPU を 1 本 10 分以内に分けて流す)
    std::expected<void, std::string> MeasurePhaseBorder(Context& context, const Arguments& arguments) {
        struct Row {
            const char* name;
            uint32_t extra;
            uint32_t flags;
        };

        const std::vector<Row> rows = {
            {"時間幅 4・境目 1 つ(64 m・位相 0 / 1)", 2u, 1u << FLAG_PHASE_PATTERN_SHIFT},
            {"時間幅 4・組ごとに位相 0 と 1", 2u, 2u << FLAG_PHASE_PATTERN_SHIFT},
            {"時間幅 4・組ごとに位相 0 と 2", 2u, 3u << FLAG_PHASE_PATTERN_SHIFT},
            {"時間幅 4・位相 0〜3", 2u, 0u},
            {"時間幅 4・位相 0〜3・Neumann なし", 2u, FLAG_NO_NEUMANN},
            {"時間幅 4・位相 0〜3・細かくしない", 2u, FLAG_NO_REFINE},
            {"時間幅 4・位相 0〜3・移流なし", 2u, FLAG_NO_CARRY},
            {"時間幅 4・位相 0〜3・面の速さ f32", 2u, FLAG_VELOCITY_F32},
            {"時間幅 8・位相 = 組の番号 0〜5", 3u, 0u},
            {"時間幅 8・境目 1 つ(64 m・位相 0 / 1)", 3u, 1u << FLAG_PHASE_PATTERN_SHIFT},
            {"時間幅 8・境目 1 つ・Neumann なし", 3u, (1u << FLAG_PHASE_PATTERN_SHIFT) | FLAG_NO_NEUMANN},
            {"時間幅 8・境目 1 つ・細かくしない", 3u, (1u << FLAG_PHASE_PATTERN_SHIFT) | FLAG_NO_REFINE},
            {"時間幅 8・位相 全部 0(境目なし)", 3u, FLAG_PHASE_ONE},
        };

        Log(Channel::Gpu, Level::Info,
            "| λ | 場面 | 入った波 | 跳ね返り(差)| ÷ 入った波(同じ flags の毎ティックと)| 量 |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|");
        const uint32_t saved = context.flags;
        for (const double wavelength : {4.0, 8.0}) {
            constexpr double DEPTH = 2.25;
            if (arguments.phaseWavelength != 0 && wavelength != arguments.phaseWavelength)
                continue;

            for (size_t index = 0; index < rows.size(); ++index) {
                const Row& row = rows[index];
                if ((arguments.phaseRows & (1u << index)) == 0u)
                    continue;

                context.flags = row.flags & (FLAG_NO_CARRY | FLAG_VELOCITY_F32);
                auto base = RunChannel(context, false, DEPTH, wavelength);
                context.flags = FLAG_MULTIRATE | (row.extra << FLAG_STEP_EXTRA_SHIFT) | row.flags;
                auto rate = base ? RunChannel(context, false, DEPTH, wavelength) : base;
                context.flags = saved;
                if (!base || !rate)
                    return std::unexpected(!base ? base.error() : rate.error());

                double difference = 0;
                for (size_t tick = 0; tick < std::min(base->etaA.size(), rate->etaA.size()); ++tick)
                    difference = std::max(difference, std::abs(base->etaA[tick] - rate->etaA[tick]));

                Log(Channel::Gpu, Level::Info, "| {:.0f} m | {} | {:.1f} mm | {:.2f} mm | {:.1f} % | {} |", wavelength,
                    row.name, base->incoming * 1e3, difference * 1e3, 100.0 * difference / base->incoming,
                    rate->conserved ? "厳密" : "ずれ");
            }
        }

        return {};
    }

    // W-2 の水路の跳ね返り(÷ 入った波)。一様 0.5 m の時間幅 2・4・8(位相の組 = 横 4 ページごと)と、下流 1 m(案 C = レベル 1 は時間幅 2)。
    // 参照はどちらも同じ場面の毎ティック。T-1577 の試作(joint)の値: 時間幅 2 で位相 1 ずらし 2.5 %・案 C 1.8 %・時間幅 8(境目 1 つ)4.9 %
    std::expected<void, std::string> MultirateChannel(Context& context) {
        Log(Channel::Gpu, Level::Info,
            "| 深さ | λ | 場面 | 細かくする | 入った波 | 跳ね返り(差)| ÷ 入った波(同じ場面の毎ティックと)| "
            "÷ 入った波(一様 0.5 m の毎ティックと = 試作の物差し)| 量 |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|---|---|");
        const uint32_t saved = context.flags;
        for (const double wavelength : {4.0, 8.0}) {
            constexpr double DEPTH = 2.25;
            std::optional<ChannelResult> uniform;
            for (const bool cross : {false, true}) {
                context.flags = 0;
                auto base = RunChannel(context, cross, DEPTH, wavelength);
                if (!base) {
                    context.flags = saved;
                    return std::unexpected(base.error());
                }
                if (!cross)
                    uniform = *base;

                // 比べ(時間幅の足し, その他の flags): 位相を全部 0(境目なし)・Neumann を切る(T-1623 の形)・細かくしない
                using Row = std::pair<uint32_t, uint32_t>;
                const std::vector<Row> rows = cross ? std::vector<Row>{{0u, 0u}, {0u, FLAG_NO_NEUMANN}}
                                                    : std::vector<Row>{{1u, 0u},
                                                                       {1u, FLAG_PHASE_ONE},
                                                                       {1u, FLAG_NO_NEUMANN},
                                                                       {2u, 0u},
                                                                       {2u, FLAG_PHASE_ONE},
                                                                       {3u, 0u},
                                                                       {3u, FLAG_NO_REFINE}};
                for (const auto& [extra, more] : rows) {
                    context.flags = FLAG_MULTIRATE | (extra << FLAG_STEP_EXTRA_SHIFT) | more;
                    auto rate = RunChannel(context, cross, DEPTH, wavelength);
                    if (!rate) {
                        context.flags = saved;
                        return std::unexpected(rate.error());
                    }

                    double difference = 0;
                    double fromUniform = 0;
                    for (size_t tick = 0; tick < std::min(base->etaA.size(), rate->etaA.size()); ++tick)
                        difference = std::max(difference, std::abs(base->etaA[tick] - rate->etaA[tick]));
                    for (size_t tick = 0; tick < std::min(uniform->etaA.size(), rate->etaA.size()); ++tick)
                        fromUniform = std::max(fromUniform, std::abs(uniform->etaA[tick] - rate->etaA[tick]));

                    const std::string name = (cross ? std::string("下流 1 m(レベル 1 = 時間幅 2)")
                                                    : std::format("0.5 m・時間幅 {}", 1u << extra)) +
                                             ((more & FLAG_PHASE_ONE) != 0 ? "・位相 全部 0" : "") +
                                             ((more & FLAG_NO_NEUMANN) != 0 ? "・Neumann なし" : "");
                    Log(Channel::Gpu, Level::Info,
                        "| {} | {:.0f} m | {} | {} | {:.1f} mm | {:.2f} mm | {:.1f} % | {:.1f} % | {} |", DEPTH,
                        wavelength, name, (more & FLAG_NO_REFINE) != 0 ? "しない" : "既定 0.5", base->incoming * 1e3,
                        difference * 1e3, 100.0 * difference / base->incoming, 100.0 * fromUniform / uniform->incoming,
                        rate->conserved ? "厳密" : "ずれ");
                }
            }
        }

        context.flags = saved;
        return {};
    }

    std::expected<void, std::string> RunAll(Context& context, const Arguments& arguments) {
        if (arguments.channel)
            return MeasureChannel(context);
        if (arguments.wakeTrace)
            return TraceWakeCauses(context, arguments.wakeTraceAll);
        if (arguments.multirate)
            return MeasureMultirate(context);
        if (arguments.phaseBorder)
            return MeasurePhaseBorder(context, arguments);

        Expect(LayoutMatches(), "面 C の液体の P の暖めた始まり(f16)= 登録の計算で C の 2 B 目・ページ 24 KB");
        if (auto height = CheckHeightReference(context, Solve::Float32); !height)
            return height;

        std::vector<Solve> solves = {Solve::Float32};
        if (arguments.withInt)
            solves.push_back(Solve::Int64);

        for (const Solve solve : solves) {
            if (auto waves = CheckWaves(context, solve); !waves)
                return waves;
            if (auto pond = CheckPond(context, solve); !pond)
                return pond;
            if (auto repeat = CheckRepeat(context, solve); !repeat)
                return repeat;
            if (auto dam = CheckDam(context, solve); !dam)
                return dam;
        }

        for (const auto [amount, below] : {std::pair{400u, 35u}, std::pair{400u, 0u}, std::pair{204u, 33u}}) {
            if (auto film = TraceFilm(context, Solve::Float32, amount, below); !film)
                return film;
        }

        if (auto top = CheckTopOverflow(context, Solve::Float32); !top)
            return top;
        if (auto local = CheckLocalHeight(context, Solve::Float32); !local)
            return local;
        if (auto levels = CheckLevels(context, Solve::Float32); !levels)
            return levels;
        if (auto boundary = CheckBoundaryFaces(context, Solve::Float32); !boundary)
            return boundary;
        if (auto sleep = CheckSleep(context); !sleep)
            return sleep;
        if (auto stage = CheckSleepStage(context); !stage)
            return stage;
        if (auto dam = CheckWakeDam(context); !dam)
            return dam;
        if (auto channel = CheckWakeChannel(context); !channel)
            return channel;
        if (auto rate = CheckMultirate(context); !rate)
            return rate;

        if (!arguments.measure)
            return {};

        Log(Channel::Gpu, Level::Info,
            "| 解き | 輪 | セル | 液体のセル | ms/ティック(中央値) | ns/液体のセル | 段ごとの ms |");
        Log(Channel::Gpu, Level::Info, "|---|---|---|---|---|---|---|");
        for (const Solve solve : solves) {
            for (const uint32_t side : {11u, 22u}) {
                if (auto measured = Measure(context, side, solve); !measured)
                    return measured;
            }
        }

        for (const bool half : {false, true}) {
            if (auto slept = MeasureSleep(context, 22, half); !slept)
                return slept;
        }

        return {};
    }

    // ===== T-1620: 端末をまたいで法則が同じか(D-755・ADR-0638)=====
    // 堤を抜く場面(Ritter = 乾いた床・Stoker = 下流 0.1 m)を本物の GPU と WARP で回し、結論の量を比べる:
    //   液体の総量(帳簿)= 差 0・前の位置(1/2/3 秒)の差 ≤ セル 1 つ(0.5 m)・形の誤差の差 ≤ 0.01・最後の水面の列ごとの差 ≤ 1 cm
    constexpr double CROSS_FRONT_TOLERANCE_M = 0.5;
    constexpr double CROSS_SHAPE_TOLERANCE = 0.01;
    constexpr double CROSS_ETA_TOLERANCE_M = 0.01;

    std::expected<DamResult, std::string> RunDamOn(gpu::AdapterKind adapter, D3D12_COMMAND_LIST_TYPE queueType,
                                                   double h1) {
        const auto device = gpu::Device::Create(adapter);
        if (!device)
            return std::unexpected(device.error());

        auto queue = gpu::ImmediateQueue::Create(device->Get(), queueType);
        if (!queue)
            return std::unexpected("キューを作れない");

        auto context = CreateContext(device->Get(), *queue);
        if (!context)
            return std::unexpected(context.error());

        return RunDam(*context, Solve::Float32, 1.0, h1);
    }

    void CompareDams(std::string_view kind, const DamResult& hardware, const DamResult& warp) {
        double shape = 0;
        for (uint32_t second = 0; second < 3; ++second)
            shape = std::max(shape, std::abs(hardware.shape[second] - warp.shape[second]));

        double eta = 0;
        for (size_t x = 0; x < hardware.lastEta.size() && x < warp.lastEta.size(); ++x)
            eta = std::max(eta, std::abs(hardware.lastEta[x] - warp.lastEta[x]));

        Log(Channel::Gpu, Level::Info,
            "記録 T-1620 堤 {}: 前の比 ハードウェア {:.4f}/{:.4f}/{:.4f}・WARP {:.4f}/{:.4f}/{:.4f}", kind,
            hardware.front[0], hardware.front[1], hardware.front[2], warp.front[0], warp.front[1], warp.front[2]);
        Expect(hardware.total == warp.total && hardware.conserved && warp.conserved,
               std::format("T-1620 堤 {}: 液体の総量が両方で同じ・毎秒保たれる({} / {})", kind, hardware.total,
                           warp.total));
        Expect(hardware.lastEta.size() == warp.lastEta.size() && eta <= CROSS_ETA_TOLERANCE_M,
               std::format("T-1620 堤 {}: 3 秒の水面の列ごとの差の最大 {:.6f} m(≤ {} m)", kind, eta,
                           CROSS_ETA_TOLERANCE_M));
        Expect(shape <= CROSS_SHAPE_TOLERANCE,
               std::format("T-1620 堤 {}: 形の誤差の差の最大 {:.6f}(≤ {})", kind, shape, CROSS_SHAPE_TOLERANCE));
    }

    int RunCrossDevice(D3D12_COMMAND_LIST_TYPE queueType) {
        for (const double h1 : {0.0, 0.1}) {
            const std::string kind = h1 <= 0 ? std::string("Ritter") : std::format("Stoker h1 {}", h1);
            auto hardware = RunDamOn(gpu::AdapterKind::Hardware, queueType, h1);
            auto warp = RunDamOn(gpu::AdapterKind::Warp, queueType, h1);
            if (!hardware || !warp) {
                Log(Channel::Gpu, Level::Error, "gpu_liquid_pages_test --crossdevice: {}",
                    hardware ? warp.error() : hardware.error());
                return 1;
            }

            CompareDams(kind, *hardware, *warp);
            const double c0 = std::sqrt(GRAVITY * 1.0);
            const double speed = h1 <= 0 ? 2 * c0 - 3 * std::sqrt(0.1 * GRAVITY) : StokerMiddle(1.0, h1).shock;
            double frontMeters = 0;  // 前の比(÷ 解析解の進み)の差 × 解析解の進み = 前の位置の差(m)
            for (uint32_t second = 0; second < 3; ++second)
                frontMeters = std::max(
                    frontMeters, std::abs(hardware->front[second] - warp->front[second]) * speed * (second + 1.0));

            Expect(frontMeters <= CROSS_FRONT_TOLERANCE_M,
                   std::format("T-1620 堤 {}: 前の位置の差の最大 {:.6f} m(≤ {} m = セル 1 つ)", kind, frontMeters,
                               CROSS_FRONT_TOLERANCE_M));
        }

        if (failureCount != 0)
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pages_test --crossdevice: 確かめ {} 件が合わない",
                failureCount);

        return failureCount == 0 ? 0 : 1;
    }

    int Run(std::vector<char*> arguments) {
        const Arguments taken = TakeArguments(arguments);
        const auto options = test::ParseGpuTestOptions(std::span(arguments));
        if (!options) {
            Log(Channel::Gpu, Level::Error,
                "使い方: gpu_liquid_pages_test [--warp] [--queue direct|compute] [--no-gbv] [--measure] [--int] "
                "[--channel] [--wake-trace] [--wake-trace-all] [--multirate]");
            return 2;
        }

        if (taken.crossDevice)
            return RunCrossDevice(options->queueType);

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pages_test: {}", device.error());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), options->queueType);
        if (!queue)
            return 1;

        auto context = CreateContext(device->Get(), *queue);
        if (!context) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pages_test: {}", context.error());
            return 1;
        }

        if (auto all = RunAll(*context, taken); !all) {
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pages_test: {}", all.error());
            return 1;
        }

        if (failureCount != 0)
            Log(Channel::Gpu, Level::Error, "gpu_liquid_pages_test: 確かめ {} 件が合わない", failureCount);

        return failureCount == 0 ? 0 : 1;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::vector<char*>(argv, argv + argc));
    SingletonFinalizer::Finalize();

    return exitCode;
}
