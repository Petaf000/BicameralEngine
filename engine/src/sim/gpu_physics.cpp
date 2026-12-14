// gpu_physics.cpp — 整数の AVBD の 1 刻みを GPU の Compute で走らせる(gpu_physics.h)。
// パスを呼ぶ順番は CPU の PhysicsWorld::Substep と同じ。パスの間は全部の UAV の書き込みを待つ(グローバルな UAV バリア)。
// 色の数は GPU の中で決まるので、読み戻さずに固定の数(PX_GPU_MAX_COLORS)だけ投げる(空の色は 0 グループの間接の Dispatch)。
// 彩色は固定の回数(colorRounds)の並列の回の後、残りを 1 グループが塗り切る(ColorRemaining。回数は GPU が決める。T-1638)。
#include "sim/gpu_physics.h"

#include "gpu/resources.h"

#include <bit>

namespace bicameral::sim {

    namespace {

        using namespace bicameral::physics;

        constexpr uint32_t THREADS_PER_GROUP = 64;  // physics_step.hlsl の numthreads
        constexpr uint32_t ROOT_CONSTANT_COUNT = 17;
        constexpr uint32_t STATS_BYTES = sizeof(GpuPhysicsStats);

        // u0〜u17 / b0 / デバッグのリング / t0〜t3(ルート署名の大きさ 36 + 17 + 2 + 8 = 63 / 64 語。T-1556・T-1591)
        constexpr gpu::RootSignatureLayout ROOT_LAYOUT{
            .uavCount = 18, .rootConstantCount = ROOT_CONSTANT_COUNT, .debugRing = true, .srvCount = 4};

        constexpr uint32_t COLOR_PREDICATE_UAV = 13;  // u13 色ごとの「その色の物がいる」(述語。T-0094)

        // shaders/CMakeLists.txt で入口ごとに作る .cso(Pass の順)
        constexpr std::array<const char*, 32> SHADER_NAMES = {
            "sim/physics_initialize.cso",         "sim/physics_begin_substep.cso",
            "sim/physics_broadphase.cso",         "sim/physics_narrowphase.cso",
            "sim/physics_prepare_manifolds.cso",  "sim/physics_color_round.cso",
            "sim/physics_finish_coloring.cso",    "sim/physics_recollide.cso",
            "sim/physics_solve_color.cso",        "sim/physics_update_duals.cso",
            "sim/physics_update_velocity.cso",    "sim/physics_finish.cso",
            "sim/physics_build_manifolds.cso",    "sim/physics_collect_heat.cso",
            "sim/physics_heat_sum.cso",           "sim/physics_heat_share.cso",
            "sim/physics_heat_finish.cso",        "sim/physics_peel_round.cso",
            "sim/physics_build_joint_lists.cso",  "sim/physics_update_joint_damage.cso",
            "sim/physics_convex_narrowphase.cso", "sim/physics_convex_recollide.cso",
            "sim/physics_grid_prepare.cso",       "sim/physics_grid_clear.cso",
            "sim/physics_grid_measure.cso",       "sim/physics_grid_count.cso",
            "sim/physics_grid_scan.cso",          "sim/physics_grid_fill.cso",
            "sim/physics_solve_color_list.cso",   "sim/physics_color_remaining.cso",
            "sim/physics_pair_scan.cso",          "sim/physics_pair_fill.cso"};

        // 計測の表示名(Pass の順)
        constexpr std::array<const char*, 34> PASS_NAMES = {
            "Initialize",        "BeginSubstep",    "Broadphase",      "Narrowphase",     "PrepareManifolds",
            "ColorRound",        "FinishColoring",  "Recollide",       "SolveColor",      "UpdateDuals",
            "UpdateVelocity",    "Finish",          "BuildManifolds",  "CollectHeat",     "HeatSum",
            "HeatShare",         "HeatFinish",      "PeelRound",       "BuildJointLists", "UpdateJointDamage",
            "ConvexNarrowphase", "ConvexRecollide", "GridPrepare",     "GridClear",       "GridMeasure",
            "GridCount",         "GridScan",        "GridFill",        "SolveColorList",  "ColorRemaining",
            "PairScan",          "PairFill",        "BroadphaseGraph", "SolveColorGraph"};

        // physics_bindings.hlsli の HEAT_BUFFER_BYTES(熱の帳簿 + 刻みの中の和。T-0542)
        constexpr uint64_t HEAT_BUFFER_BYTES = 56;

        constexpr auto COLOR_COUNT = (uint64_t)PX_GPU_MAX_COLORS;

        // physics_bindings.hlsli の COLOR_INPUT_BYTES(色ごとの GPU の入力の間隔)
        static_assert(sizeof(D3D12_NODE_GPU_INPUT) == 24);

        // physics_bindings.hlsli の COLOR_DISPATCH_ARGS_*(色ごとの間接の Dispatch の引数。GPU の入力の後ろ。T-1627)
        constexpr uint64_t COLOR_DISPATCH_ARGS_OFFSET = COLOR_COUNT * sizeof(D3D12_NODE_GPU_INPUT);
        constexpr uint64_t COLOR_DISPATCH_ARGS_BYTES = sizeof(D3D12_DISPATCH_ARGUMENTS);
        static_assert(COLOR_DISPATCH_ARGS_BYTES == 12);

        // physics_graph.hlsl の BroadphaseNode の NumThreads と NodeMaxDispatchGrid(1 スレッド = 組の池の枠 1 つ。T-1637)
        constexpr uint32_t BROADPHASE_THREADS = 64;
        constexpr uint32_t BROADPHASE_MAX_GROUPS = 65535;

        // physics_bindings.hlsli の PAIR_ARGS_*(組の池のパスの間接の Dispatch の引数。u2 の持ち主の始まり [2][n + 1] の後ろ。T-1637)
        constexpr uint32_t PAIR_ARGS_SLOTS = 0;   // 組ごと(PAIR_GROUP_THREADS = 16 スレッドのグループ)
        constexpr uint32_t PAIR_ARGS_JOINTS = 3;  // 組ごと + 後ろにジョイントごと
        constexpr uint32_t PAIR_ARGS_CONVEX = 6;  // 組 1 つ = 1 グループ(丸めた凸の当たり)
        constexpr uint64_t PAIR_ARGS_WORDS = 9;
        constexpr uint64_t
            PAIR_SCRATCH_PER_BODY = 16;  // physics_step.hlsl の数える回の控え(上限ではない。u3 の格子の後ろ)

        // physics_bindings.hlsli の BROADPHASE_GROUP_THREADS(Compute の Broadphase の 1 グループ。T-1627)
        constexpr uint32_t BROADPHASE_GROUP_THREADS = 16;

        // 1 つのリストで打てるタイムスタンプの数(60 刻み × 約 230 パス + 余り)
        constexpr uint32_t MAX_TIMESTAMPS = 1u << 16;

        // physics_step.hlsl の ManifoldHeader(組の点を除いた部分)
        constexpr uint64_t MANIFOLD_HEADER_BYTES = 80;

        template <typename T>
        ComPtr<ID3D12Resource> CreateUploadBuffer(ID3D12Device* device, std::span<const T> data) {
            const auto bytes = std::as_bytes(data);
            ComPtr<ID3D12Resource> buffer = gpu::CreateBuffer(device, bytes.size(), gpu::BufferKind::Upload);
            void* mapped = nullptr;
            const D3D12_RANGE noRead{.Begin = 0, .End = 0};
            if (!buffer || FAILED(buffer->Map(0, &noRead, &mapped)))
                return nullptr;

            std::memcpy(mapped, bytes.data(), bytes.size());
            buffer->Unmap(0, nullptr);

            return buffer;
        }

        // --- 丸めた凸の池(T-1591。sim/physics_convex.hlsl の CONVEX_SECTION_* と同じ並び)---
        // 見出し(uint32 × 8 = 区画の始まりのバイト)・物ごとの凸包の番号・凸包・頂点・面・辺・輪。区画は 8 バイトに揃える(64bit の欄)
        constexpr size_t CONVEX_HEADER_WORDS = 8;
        static_assert(sizeof(PxConvexHull) == 72 && sizeof(PxVec3) == 24 && sizeof(PxConvexFace) == 32 &&
                      sizeof(PxConvexEdge) == 16);  // physics_convex.hlsl の CONVEX_*_BYTES

        template <typename T>
        uint32_t AppendSection(std::vector<std::byte>& bytes, std::span<const T> data) {
            bytes.resize((bytes.size() + 7) / 8 * 8);
            const auto offset = (uint32_t)bytes.size();
            const auto source = std::as_bytes(data);
            bytes.insert(bytes.end(), source.begin(), source.end());
            return offset;
        }

        std::vector<std::byte> ConvexPoolBytes(const PhysicsConvexPool& pool, std::span<const uint32_t> bodyHull) {
            const PxConvexPool view = pool.View();
            std::vector<std::byte> bytes(CONVEX_HEADER_WORDS * sizeof(uint32_t));
            const std::array<uint32_t, CONVEX_HEADER_WORDS> header = {AppendSection(bytes, bodyHull),
                                                                      AppendSection(bytes, view.hulls),
                                                                      AppendSection(bytes, view.vertices),
                                                                      AppendSection(bytes, view.faces),
                                                                      AppendSection(bytes, view.edges),
                                                                      AppendSection(bytes, view.loops),
                                                                      0,
                                                                      0};
            std::memcpy(bytes.data(), header.data(), sizeof(header));
            return bytes;
        }

        // --- 広域の選別の格子(physics_bindings.hlsli の GRID_*・GridBucketCount と同じ。T-1627)---
        constexpr uint64_t GRID_HEADER_WORDS = 4;
        constexpr uint64_t GRID_BODY_WORDS = 10;
        constexpr uint64_t GRID_CELLS_PER_BODY = 8;
        constexpr uint32_t GRID_SCAN_THREADS = 1024;  // GridScan は 1 グループ

        uint64_t GridBucketCount(uint64_t bodyCount) {
            return std::bit_ceil(std::max<uint64_t>(4 * bodyCount, 64));
        }

        // u3 の枠の後ろに置く格子の語の数(見出し・箱の数・箱の始まり + 1・物ごと・入口・大きい物の一覧)
        uint64_t GridWords(uint64_t bodyCount) {
            const uint64_t buckets = GridBucketCount(bodyCount);
            return GRID_HEADER_WORDS + buckets + (buckets + 1) + bodyCount * GRID_BODY_WORDS +
                   bodyCount * GRID_CELLS_PER_BODY + bodyCount;
        }

        // u17 の物ごとのジョイントの一覧の始まり(n + 1 個。physics_bindings.hlsli の JointListStart。T-1602)。
        // 動く物の端だけ数える(BuildJointLists が一覧に入れるのと同じ)ので、一覧は場面のジョイントの数ちょうどになりあふれない
        std::vector<uint32_t> JointListStarts(std::span<const PhysicsJoint> joints,
                                              std::span<const PhysicsBody> bodies) {
            std::vector<uint32_t> starts(bodies.size() + 1, 0);
            for (const PhysicsJoint& joint : joints) {
                if (PxIsDynamic(bodies[joint.bodyA]))
                    starts[joint.bodyA + 1] += 1;

                if (PxIsDynamic(bodies[joint.bodyB]))
                    starts[joint.bodyB + 1] += 1;
            }

            for (size_t i = 1; i < starts.size(); ++i)
                starts[i] += starts[i - 1];

            return starts;
        }

        uint32_t GroupsFor(uint32_t threadCount) {
            return (threadCount + THREADS_PER_GROUP - 1) / THREADS_PER_GROUP;
        }

    }  // namespace

    std::expected<GpuPhysics, std::string> GpuPhysics::Create(ID3D12Device5* device, const PhysicsScene& scene,
                                                              const PxParameters& parameters,
                                                              const GpuPhysicsOptions& options) {
        GpuPhysics result;
        result.m_parameters = parameters;
        result.m_gravity = parameters.gravity;
        result.m_options = options;
        result.m_bodyCount = (uint32_t)scene.bodies.size();
        result.m_jointCount = (uint32_t)scene.joints.size();
        result.m_frictionQ16 = scene.frictionQ16;

        // 組の池(T-1637): 熱の入口の数(小刻み × 枠 × 点)が 32bit に収まり、Work Graph の広域の選別のグループの数の上限に収まる大きさ
        const uint64_t pairCapacity = (uint64_t)result.m_bodyCount * options.pairsPerBody;
        const uint64_t heatEntries = (uint64_t)parameters.substeps * pairCapacity * PX_MANIFOLD_POINTS;
        if (options.pairsPerBody == 0 || heatEntries > UINT32_MAX ||
            pairCapacity > (uint64_t)BROADPHASE_MAX_GROUPS * BROADPHASE_THREADS)
            return std::unexpected(
                std::format("組の池の大きさ(物 {} × {})が扱えない", result.m_bodyCount, options.pairsPerBody));

        result.m_pairCapacity = (uint32_t)pairCapacity;

        if (auto created = result.CreatePipelines(device); !created)
            return std::unexpected(created.error());

        if (auto created = result.CreateBuffers(device, scene); !created)
            return std::unexpected(created.error());

        return result;
    }

    // ルート署名・Compute のパス・Work Graph(使うときだけ)
    std::expected<void, std::string> GpuPhysics::CreatePipelines(ID3D12Device5* device) {
        m_rootSignature = gpu::CreateRootSignature(device, ROOT_LAYOUT);
        if (!m_rootSignature)
            return std::unexpected("物理のルート署名を作れない");

        for (size_t pass = 0; pass < SHADER_NAMES.size(); ++pass) {
            const auto bytecode = gpu::LoadShader(SHADER_NAMES[pass]);
            if (!bytecode)
                return std::unexpected(bytecode.error());

            m_pipelines[pass] = gpu::CreateComputePipeline(device, m_rootSignature.Get(), *bytecode);
            if (!m_pipelines[pass])
                return std::unexpected(std::format("パイプラインを作れない: {}", SHADER_NAMES[pass]));
        }

        const D3D12_INDIRECT_ARGUMENT_DESC argument{.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
        const D3D12_COMMAND_SIGNATURE_DESC signature{.ByteStride = (uint32_t)COLOR_DISPATCH_ARGS_BYTES,
                                                     .NumArgumentDescs = 1,
                                                     .pArgumentDescs = &argument,
                                                     .NodeMask = 0};
        if (FAILED(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&m_dispatchSignature))))
            return std::unexpected("物理の色ごとの間接の Dispatch の署名を作れない");

        if (m_options.broadphaseGraph || m_options.solver == GpuPhysicsSolver::Graph) {
            if ((m_pairCapacity + BROADPHASE_THREADS - 1) / BROADPHASE_THREADS > BROADPHASE_MAX_GROUPS)
                return std::unexpected("組の池が大きすぎる(広域の選別の Work Graph の NodeMaxDispatchGrid)");

            const auto library = gpu::LoadShader("sim/physics_graph.cso");
            if (!library)
                return std::unexpected(library.error());

            auto graph = gpu::WorkGraph::Create(device, m_rootSignature.Get(), *library, L"PhysicsBroadphase");
            if (!graph)
                return std::unexpected(graph.error());

            m_graph = std::make_unique<gpu::WorkGraph>(std::move(*graph));
            m_broadphaseEntry = m_graph->EntrypointIndex(L"BroadphaseNode");
            m_solveEntry = m_graph->EntrypointIndex(L"SolveBodyNode");
            if (m_broadphaseEntry == UINT32_MAX || m_solveEntry == UINT32_MAX)
                return std::unexpected("physics_graph.cso に BroadphaseNode か SolveBodyNode が無い");
        }

        return {};
    }

    // バッファ(physics_bindings.hlsli の結び付けの順)・アップロード・読み戻し
    std::expected<void, std::string> GpuPhysics::CreateBuffers(ID3D12Device5* device, const PhysicsScene& scene) {
        const uint64_t n = m_bodyCount;
        const uint64_t slots = m_pairCapacity;  // 組の池(T-1637)
        const uint64_t heatEntries = (uint64_t)m_parameters.substeps * slots * PX_MANIFOLD_POINTS;
        const uint64_t jointSlots = std::max<uint64_t>(1, m_jointCount);  // 0 個でも 1 個ぶん(空のバッファは作れない)
        const std::array<uint64_t, 18> uavBytes = {
            n * sizeof(PhysicsBody),                             // u0 物
            2 * slots * MANIFOLD_HEADER_BYTES,                   // u1 組の見出し
            (2 * (n + 1) + PAIR_ARGS_WORDS) * sizeof(uint32_t),  // u2 持ち主の組の始まり + 組の池の間接の引数(T-1637)
            (2 * slots + GridWords(n) + n * PAIR_SCRATCH_PER_BODY) *
                sizeof(uint32_t),  // u3 枠の相手と持ち主 + 広域の選別の格子(T-1627)+ 数える回の控え(T-1637)
            n * m_options.incidentPerBody * sizeof(uint32_t),  // u4 物の組の一覧
            n * sizeof(uint32_t),                              // u5 一覧の数
            n * sizeof(uint64_t),                              // u6 触れている質量
            (4 * n + 3) * sizeof(int32_t),  // u7 彩色の回ごとの色・剥がした回・残りの隣の数の最小(T-1524)
            STATS_BYTES,                    // u8 統計
            2 * slots * PX_MANIFOLD_POINTS * sizeof(PhysicsContactPoint),  // u9 組の点
            slots * sizeof(PxContactGeometry),  // u10 接触の幾何(GPU だけが読み書き。HLSL の間隔は C++ の大きさ以下)
            COLOR_DISPATCH_ARGS_OFFSET +
                COLOR_COUNT * COLOR_DISPATCH_ARGS_BYTES,  // u11 色ごとの GPU の入力 + 間接の引数
            COLOR_COUNT * n * sizeof(uint32_t),           // u12 色ごとの物の一覧
            COLOR_COUNT * sizeof(uint64_t),               // u13 その色の物がいる(述語)
            heatEntries * sizeof(PxHeatEntry),            // u14 熱の入口(T-0542)
            HEAT_BUFFER_BYTES,                            // u15 熱の帳簿
            jointSlots * sizeof(PhysicsJoint),            // u16 ジョイント(T-1556)
            (2 * n + 1 + 2 * (uint64_t)m_jointCount) *
                sizeof(uint32_t)};  // u17 物ごとのジョイントの一覧(詰めた一覧。T-1602)
        for (size_t i = 0; i < uavBytes.size(); ++i) {
            m_uavs[i] = gpu::CreateBuffer(device, uavBytes[i], gpu::BufferKind::UnorderedAccess);
            if (!m_uavs[i])
                return std::unexpected("物理のバッファを作れない");
        }

        m_pairArguments = gpu::CreateBuffer(device, PAIR_ARGS_WORDS * sizeof(uint32_t),
                                            gpu::BufferKind::UnorderedAccess);
        if (!m_pairArguments)
            return std::unexpected("組の池の間接の引数のバッファを作れない");

        std::vector<PhysicsBody> initialBodies;
        initialBodies.reserve(scene.bodies.size());
        const int64_t rate = PxStepRate(m_parameters);
        for (const PhysicsSceneBody& source : scene.bodies)
            initialBodies.push_back(MakePhysicsBody(source, rate));

        // 丸めた凸の池(T-1591。CPU の PhysicsWorld と同じ番号。凸の物が無ければ見出しだけ = 凸のパスは投げない)
        PhysicsConvexPool convexPool;
        const std::vector<uint32_t> bodyHull = AttachConvexHulls(scene, initialBodies, convexPool);
        m_hasConvex = !bodyHull.empty();
        m_convexPool = gpu::CreateResidentBuffer(device, ConvexPoolBytes(convexPool, bodyHull));
        m_convexPoolUploaded = false;
        if (!m_convexPool.Valid())
            return std::unexpected("丸めた凸の池のバッファを作れない");

        std::vector<PhysicsJoint> initialJoints(jointSlots);
        for (size_t index = 0; index < scene.joints.size(); ++index)
            initialJoints[index] = MakePhysicsJoint(scene.joints[index], initialBodies);

        const std::vector<uint32_t> jointListStarts = JointListStarts(
            std::span<const PhysicsJoint>(initialJoints).first(m_jointCount), initialBodies);
        m_jointListStartsUpload = gpu::CreateFilledUpload(device, std::as_bytes(std::span(jointListStarts)));
        m_jointListStartsUploaded = false;
        if (!m_jointListStartsUpload)
            return std::unexpected("ジョイントの一覧の始まりのバッファを作れない");

        const std::array<PxParameters, 1> parameterArray = {m_parameters};
        m_srvs = {CreateUploadBuffer(device, std::span<const PxParameters>(parameterArray)),
                  CreateUploadBuffer(device, std::span<const PhysicsBody>(initialBodies)),
                  CreateUploadBuffer(device, std::span<const PhysicsJoint>(initialJoints)), m_convexPool.buffer};
        m_bodiesReadback = gpu::CreateBuffer(device, uavBytes[0], gpu::BufferKind::Readback);
        m_statsReadback = gpu::CreateBuffer(device, STATS_BYTES, gpu::BufferKind::Readback);
        m_heatEntriesReadback = gpu::CreateBuffer(device, uavBytes[14], gpu::BufferKind::Readback);
        m_heatReadback = gpu::CreateBuffer(device, HEAT_BUFFER_BYTES, gpu::BufferKind::Readback);
        if (!m_srvs[0] || !m_srvs[1] || !m_srvs[2] || !m_srvs[3] || !m_bodiesReadback || !m_statsReadback ||
            !m_heatEntriesReadback || !m_heatReadback)
            return std::unexpected("物理のアップロード・読み戻しのバッファを作れない");

        return {};
    }

    GpuPhysics::Constants GpuPhysics::BaseConstants() const {
        return {.bodyCount = m_bodyCount,
                .pairCapacity = m_pairCapacity,
                .incidentPerBody = m_options.incidentPerBody,
                .currentHalf = m_half,
                .tickLow = (uint32_t)m_tick,
                .tickHigh = (uint32_t)(m_tick >> 32),
                .frictionQ16 = m_frictionQ16,
                .solveEntry = m_solveEntry,
                .colorBodiesLow = (uint32_t)m_uavs[12]->GetGPUVirtualAddress(),
                .colorBodiesHigh = (uint32_t)(m_uavs[12]->GetGPUVirtualAddress() >> 32),
                .gravityLow = (uint32_t)(uint64_t)m_gravity,
                .gravityHigh = (uint32_t)((uint64_t)m_gravity >> 32),
                .jointCount = m_jointCount};
    }

    // 1 つのパスを投げ、全部の UAV の書き込みを次のパスより前に終わらせる
    void GpuPhysics::RecordPass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, Pass pass,
                                const Constants& constants, uint32_t threadCount) {
        RecordPassGroups(list, debugRing, pass, constants, GroupsFor(threadCount));
    }

    // グループの数を直に決めるパス(1 グループが 64 スレッドでないパス)
    void GpuPhysics::RecordPassGroups(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, Pass pass,
                                      const Constants& constants, uint32_t groupCount) {
        RecordProfileStart(list);
        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_pipelines[(size_t)pass].Get());
        m_graphProgramSet = false;
        BindRoot(list, debugRing, constants);
        list->Dispatch(groupCount, 1, 1);
        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        list->ResourceBarrier(1, &barrier);
        RecordTimestamp(list, pass);
    }

    // 組の池のパス(T-1637): 今の小刻みの組の数だけの間接の Dispatch(PairScan が書いた引数 argumentsWord から)。
    // 丸めた凸の当たり(1 グループ = 組 1 つ。x を折り返す)・組ごと・組 + ジョイントごとの 3 種
    void GpuPhysics::RecordPairPass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, Pass pass,
                                    const Constants& constants, uint32_t argumentsWord) {
        RecordProfileStart(list);
        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_pipelines[(size_t)pass].Get());
        m_graphProgramSet = false;
        BindRoot(list, debugRing, constants);
        list->ExecuteIndirect(m_dispatchSignature.Get(), 1, m_pairArguments.Get(), argumentsWord * sizeof(uint32_t),
                              nullptr, 0);
        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        list->ResourceBarrier(1, &barrier);
        RecordTimestamp(list, pass);
    }

    // 組の池を作る(T-1637・ADR-0649): 持ち主ごとに数える(Broadphase)→ 前の和で始まり・間接の引数(PairScan。1 グループ)
    // → 引数を引数のバッファへ写す → 持ち主ごとに埋める(PairFill)。引数のバッファは小刻みの間だけ INDIRECT_ARGUMENT
    void GpuPhysics::RecordPairPool(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                    const Constants& constants) {
        const uint32_t broadphaseGroups = (m_bodyCount + BROADPHASE_GROUP_THREADS - 1) / BROADPHASE_GROUP_THREADS;
        RecordPassGroups(list, debugRing, Pass::Broadphase, constants, broadphaseGroups);
        RecordPassGroups(list, debugRing, Pass::PairScan, constants, 1);

        const D3D12_RESOURCE_STATES uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const D3D12_RESOURCE_STATES source = D3D12_RESOURCE_STATE_COPY_SOURCE;
        D3D12_RESOURCE_BARRIER barrier = gpu::Transition(m_uavs[2].Get(), uav, source);
        list->ResourceBarrier(1, &barrier);
        // 引数のバッファは COPY_DEST(前の小刻みの終わり)か COMMON(リストの初め。写しで COPY_DEST に暗黙に昇格する)
        const uint64_t argumentsOffset = 2 * ((uint64_t)m_bodyCount + 1) * sizeof(uint32_t);
        list->CopyBufferRegion(m_pairArguments.Get(), 0, m_uavs[2].Get(), argumentsOffset,
                               PAIR_ARGS_WORDS * sizeof(uint32_t));
        barrier = gpu::Transition(m_uavs[2].Get(), source, uav);
        list->ResourceBarrier(1, &barrier);
        RecordPairArgumentStates(list, true);

        RecordPassGroups(list, debugRing, Pass::PairFill, constants, broadphaseGroups);
    }

    // 組の池の間接の引数: 写した後 COPY_DEST → INDIRECT_ARGUMENT、小刻みの終わりに戻す(次の小刻みの写し・リストの終わりの COMMON)
    void GpuPhysics::RecordPairArgumentStates(ID3D12GraphicsCommandList10* list, bool toArguments) const {
        const D3D12_RESOURCE_STATES copy = D3D12_RESOURCE_STATE_COPY_DEST;
        const D3D12_RESOURCE_STATES arguments = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        const D3D12_RESOURCE_BARRIER barrier = gpu::Transition(m_pairArguments.Get(), toArguments ? copy : arguments,
                                                               toArguments ? arguments : copy);
        list->ResourceBarrier(1, &barrier);
    }

    // 広域の選別の格子を作る 5 パス(T-1627・ADR-0635)。GridScan は 1 グループ(GRID_SCAN_THREADS)
    void GpuPhysics::RecordBroadphaseGrid(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                          const Constants& constants) {
        static_assert(GRID_SCAN_THREADS % THREADS_PER_GROUP == 0);
        RecordPass(list, debugRing, Pass::GridClear, constants, (uint32_t)GridBucketCount(m_bodyCount));
        RecordPass(list, debugRing, Pass::GridMeasure, constants, m_bodyCount);
        RecordPass(list, debugRing, Pass::GridCount, constants, m_bodyCount);
        RecordPassGroups(list, debugRing, Pass::GridScan, constants, 1);
        RecordPass(list, debugRing, Pass::GridFill, constants, m_bodyCount);
    }

    // 広域の選別 → 接触の生成の Work Graph(Broadphase・Narrowphase の 2 パスの代わり)。CPU の入力 1 件 = グループの数
    void GpuPhysics::RecordBroadphaseGraph(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                           const Constants& constants) {
        RecordProfileStart(list);
        SetGraphProgram(list);
        BindRoot(list, debugRing, constants);

        const uint32_t groupCount = (m_pairCapacity + BROADPHASE_THREADS - 1) / BROADPHASE_THREADS;
        gpu::WorkGraph::DispatchFromCpu(list, m_broadphaseEntry, &groupCount, 1, sizeof(groupCount));
        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        list->ResourceBarrier(1, &barrier);
        RecordTimestamp(list, Pass::BroadphaseGraph);
    }

    // 色 color の物の一覧(FinishColoring が作った)を GPU の入力にして、その色の物だけを 1 グループずつ解く
    void GpuPhysics::RecordSolveColorGraph(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                           const Constants& constants, int32_t color) {
        RecordProfileStart(list);
        SetGraphProgram(list);
        BindRoot(list, debugRing, constants);

        const D3D12_GPU_VIRTUAL_ADDRESS input = m_uavs[11]->GetGPUVirtualAddress() +
                                                (uint64_t)color * sizeof(D3D12_NODE_GPU_INPUT);
        gpu::WorkGraph::DispatchFromGpu(list, input);
        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        list->ResourceBarrier(1, &barrier);
        RecordTimestamp(list, Pass::SolveColorGraph);
    }

    // 色 color の物の一覧を、その色の物の数のグループで解く(FinishColoring が数えた間接の引数。空の色は 0 グループ = 述語が要らない)
    void GpuPhysics::RecordSolveColorList(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                          const Constants& constants, int32_t color) {
        RecordProfileStart(list);
        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetPipelineState(m_pipelines[(size_t)Pass::SolveColorList].Get());
        m_graphProgramSet = false;
        BindRoot(list, debugRing, constants);
        list->ExecuteIndirect(m_dispatchSignature.Get(), 1, m_uavs[11].Get(),
                              COLOR_DISPATCH_ARGS_OFFSET + (uint64_t)color * COLOR_DISPATCH_ARGS_BYTES, nullptr, 0);
        const D3D12_RESOURCE_BARRIER barrier = gpu::UavBarrier(nullptr);
        list->ResourceBarrier(1, &barrier);
        RecordTimestamp(list, Pass::SolveColorList);
    }

    // 間接の引数(u11)は反復の間だけ INDIRECT_ARGUMENT(BeginSubstep と FinishColoring が UAV で書く)
    void GpuPhysics::RecordColorArgumentStates(ID3D12GraphicsCommandList10* list, bool toArguments) const {
        const D3D12_RESOURCE_STATES uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const D3D12_RESOURCE_STATES arguments = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        const D3D12_RESOURCE_BARRIER barrier = gpu::Transition(m_uavs[11].Get(), toArguments ? uav : arguments,
                                                               toArguments ? arguments : uav);
        list->ResourceBarrier(1, &barrier);
    }

    // 色ごとの GPU の入力と物の一覧は、DispatchGraph が読む間 NON_PIXEL_SHADER_RESOURCE(仕様の D3D12_NODE_GPU_INPUT)。
    // 反復の前に UAV から移し、反復の後で戻す(FinishColoring と次の小刻みの BeginSubstep が UAV で書く)
    void GpuPhysics::RecordColorListStates(ID3D12GraphicsCommandList10* list, bool toGraphInput) const {
        const D3D12_RESOURCE_STATES uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const D3D12_RESOURCE_STATES input = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const D3D12_RESOURCE_STATES before = toGraphInput ? uav : input;
        const D3D12_RESOURCE_STATES after = toGraphInput ? input : uav;
        const std::array<D3D12_RESOURCE_BARRIER, 2> barriers = {gpu::Transition(m_uavs[11].Get(), before, after),
                                                                gpu::Transition(m_uavs[12].Get(), before, after)};
        list->ResourceBarrier((uint32_t)barriers.size(), barriers.data());
    }

    // グラフを設定する(Compute のパスの後だけ)。裏のメモリの初期化は最初の 1 回だけ(リストは記録した順に実行される)。
    // 呼んだ後でルートの引数を結ぶ
    void GpuPhysics::SetGraphProgram(ID3D12GraphicsCommandList10* list) {
        if (m_graphProgramSet)
            return;

        list->SetComputeRootSignature(m_rootSignature.Get());
        m_graph->SetProgram(list, !m_graphInitialized);
        m_graphInitialized = true;
        m_graphProgramSet = true;
    }

    // ルートの引数(u0〜u17・b0・デバッグのリング・t0〜t2)
    void GpuPhysics::BindRoot(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                              const Constants& constants) const {
        static_assert(sizeof(Constants) == ROOT_CONSTANT_COUNT * sizeof(uint32_t));
        static_assert(std::tuple_size_v<decltype(m_uavs)> == ROOT_LAYOUT.uavCount);
        for (uint32_t i = 0; i < m_uavs.size(); ++i)
            list->SetComputeRootUnorderedAccessView(i, m_uavs[i]->GetGPUVirtualAddress());

        list->SetComputeRoot32BitConstants(ROOT_LAYOUT.RootConstantIndex(), ROOT_CONSTANT_COUNT, &constants, 0);
        list->SetComputeRootUnorderedAccessView(ROOT_LAYOUT.DebugRingIndex(), debugRing);
        for (uint32_t i = 0; i < m_srvs.size(); ++i)
            list->SetComputeRootShaderResourceView(ROOT_LAYOUT.SrvIndex(i), m_srvs[i]->GetGPUVirtualAddress());
    }

    // --- 計測(T-0092)---

    bool GpuPhysics::EnableProfiling(ID3D12Device* device) {
        const D3D12_QUERY_HEAP_DESC queryDesc{
            .Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = MAX_TIMESTAMPS + 1, .NodeMask = 0};
        if (FAILED(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&m_timestamps))))
            return false;

        m_timestampReadback = gpu::CreateBuffer(device, (uint64_t)(MAX_TIMESTAMPS + 1) * sizeof(uint64_t),
                                                gpu::BufferKind::Readback);

        return m_timestampReadback != nullptr;
    }

    // リストの最初のパスの前に 1 個
    void GpuPhysics::RecordProfileStart(ID3D12GraphicsCommandList10* list) const {
        if (m_timestamps && m_profiledPasses.empty())
            list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    }

    // パスの後ろ(UAV バリアの後)に打つ
    void GpuPhysics::RecordTimestamp(ID3D12GraphicsCommandList10* list, Pass pass) {
        if (!m_timestamps || m_profiledPasses.size() >= MAX_TIMESTAMPS)
            return;

        m_profiledPasses.push_back(pass);
        list->EndQuery(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, (uint32_t)m_profiledPasses.size());
    }

    // RecordReadback を含むリストが終わってから。打ったパスの時間を種類ごとに足す
    void GpuPhysics::AccumulateProfile() {
        if (!m_timestamps || m_profiledPasses.empty())
            return;

        std::vector<uint64_t> ticks(m_profiledPasses.size() + 1);
        if (!gpu::ReadBuffer(m_timestampReadback.Get(), std::as_writable_bytes(std::span(ticks))))
            return;

        for (size_t n = 0; n < m_profiledPasses.size(); ++n) {
            const auto pass = (size_t)m_profiledPasses[n];
            m_profileCounts[pass] += 1;
            m_profileTicks[pass] += ticks[n + 1] - ticks[n];
        }

        m_profiledPasses.clear();
    }

    std::vector<GpuPhysicsPassTime> GpuPhysics::ProfileResult() const {
        static_assert(PASS_NAMES.size() == (size_t)Pass::Count);
        static_assert(SHADER_NAMES.size() + 2 ==
                      (size_t)Pass::Count);  // BroadphaseGraph・SolveColorGraph は Work Graph

        std::vector<GpuPhysicsPassTime> result;
        for (size_t pass = 0; pass < PASS_NAMES.size(); ++pass) {
            if (m_profileCounts[pass] > 0)
                result.push_back(
                    {.name = PASS_NAMES[pass], .count = m_profileCounts[pass], .timestampTicks = m_profileTicks[pass]});
        }

        return result;
    }

    void GpuPhysics::RecordInitialize(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        m_tick = 0;
        m_half = 1;
        m_gravity = m_parameters.gravity;  // 作った時の重力から(T-0444)
        if (!m_convexPoolUploaded) {       // 丸めた凸の池を既定のヒープへ(変わらない表。1 度だけ。T-1591)
            gpu::RecordResidentUploads(list, std::span(&m_convexPool, 1));
            m_convexPoolUploaded = true;
        }

        if (!m_jointListStartsUploaded) {  // ジョイントの一覧の始まり(変わらない。作った直後の COMMON から写す。T-1602)
            const uint64_t bytes = ((uint64_t)m_bodyCount + 1) * sizeof(uint32_t);
            list->CopyBufferRegion(m_uavs[17].Get(), 0, m_jointListStartsUpload.Get(), 0, bytes);
            const D3D12_RESOURCE_BARRIER barrier = gpu::Transition(m_uavs[17].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &barrier);
            m_jointListStartsUploaded = true;
        }

        RecordPass(list, debugRing, Pass::Initialize, BaseConstants(), std::max(m_bodyCount, m_jointCount));
        if (m_options.broadphaseGrid)
            RecordPass(list, debugRing, Pass::GridPrepare, BaseConstants(), m_bodyCount);
        if (m_jointCount > 0)
            RecordPass(list, debugRing, Pass::BuildJointLists, BaseConstants(), m_jointCount);
    }

    void GpuPhysics::RecordStep(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        m_graphProgramSet = false;  // リストが変わったかもしれない
        for (uint32_t substep = 0; substep < m_parameters.substeps; ++substep)
            RecordSubstep(list, debugRing, substep);

        if (m_jointCount > 0)  // ジョイントの傷みと切れ(T-1570。ジョイントの無い場面はパスを足さない)
            RecordPass(list, debugRing, Pass::UpdateJointDamage, BaseConstants(), m_jointCount);

        RecordReturnHeat(list, debugRing);
        ++m_tick;
    }

    // PhysicsWorld::Substep と同じ順
    void GpuPhysics::RecordSubstep(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                   uint32_t substep) {
        m_half = 1 - m_half;
        Constants constants = BaseConstants();

        constants.resetStats = substep == 0 ? 1 : 0;
        RecordPass(list, debugRing, Pass::BeginSubstep, constants, m_bodyCount);
        constants.resetStats = 0;
        if (m_options.broadphaseGrid)
            RecordBroadphaseGrid(list, debugRing, constants);

        // 候補を集めるのはどちらも Compute の組の池のパス(T-1627・T-1637)。丸めた凸の組の当たりは、枠が決まった後・組を作る前に
        // 別のパスで g_geometry へ(float はそのパスだけ。T-1591)
        RecordPairPool(list, debugRing, constants);
        if (m_graph) {
            RecordBroadphaseGraph(list, debugRing, constants);
            if (m_hasConvex)
                RecordPairPass(list, debugRing, Pass::ConvexNarrowphase, constants, PAIR_ARGS_CONVEX);

            RecordPairPass(list, debugRing, Pass::BuildManifolds, constants, PAIR_ARGS_SLOTS);
        } else {
            if (m_hasConvex)
                RecordPairPass(list, debugRing, Pass::ConvexNarrowphase, constants, PAIR_ARGS_CONVEX);

            RecordPairPass(list, debugRing, Pass::Narrowphase, constants, PAIR_ARGS_SLOTS);
        }

        RecordPairPass(list, debugRing, Pass::PrepareManifolds, constants, PAIR_ARGS_JOINTS);  // 後ろはジョイント
        RecordColoring(list, debugRing, constants);
        if (SkipsEmptyColors())
            RecordColorPredicateStates(list, true);  // FinishColoring が書いた「その色の物がいる」を述語に

        RecordIterations(list, debugRing, constants, substep);
        if (SkipsEmptyColors())
            RecordColorPredicateStates(list, false);

        RecordPass(list, debugRing, Pass::Finish, constants, m_bodyCount);
        RecordPairArgumentStates(list, false);
    }

    // 彩色: 優先度を決める剥がし(PX_COLOR_PEEL_ROUNDS + 1 パス。T-1524)→ 回ごとに色の組を入れ替える並列の回(colorRounds)→
    // 残りを 1 グループで塗り切る(T-1638)→ 最後の組の結果を物に移す
    void GpuPhysics::RecordColoring(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                    Constants constants) {
        for (uint32_t pass = 0; pass <= (uint32_t)PX_COLOR_PEEL_ROUNDS; ++pass) {
            constants.colorIn = pass;
            RecordPass(list, debugRing, Pass::PeelRound, constants, m_bodyCount);
        }

        for (uint32_t colorRound = 0; colorRound < m_options.colorRounds; ++colorRound) {
            constants.colorIn = colorRound % 2;
            RecordPass(list, debugRing, Pass::ColorRound, constants, m_bodyCount);
        }

        constants.colorIn = m_options.colorRounds % 2;
        RecordPassGroups(list, debugRing, Pass::ColorRemaining, constants, 1);
        RecordPass(list, debugRing, Pass::FinishColoring, constants, m_bodyCount);
    }

    // 本反復は α = 1、最後の 1 回は α = 0。途中で接触を探し直し、最後の本反復の後で速度を決める
    void GpuPhysics::RecordIterations(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                      Constants constants, uint32_t substep) {
        const uint32_t iterations = m_parameters.iterations;
        const bool graph = m_options.solver == GpuPhysicsSolver::Graph;
        const bool colorList = m_options.solver == GpuPhysicsSolver::ComputeList;
        if (graph)
            RecordColorListStates(list, true);

        if (colorList)
            RecordColorArgumentStates(list, true);

        for (uint32_t iteration = 0; iteration <= iterations; ++iteration) {
            if (iteration == m_parameters.recollideIteration) {
                if (m_hasConvex)
                    RecordPairPass(list, debugRing, Pass::ConvexRecollide, constants, PAIR_ARGS_CONVEX);

                RecordPairPass(list, debugRing, Pass::Recollide, constants, PAIR_ARGS_JOINTS);  // 後ろはジョイント
            }

            constants.alphaQ16 = iteration < iterations ? (uint32_t)PX_ALPHA_ONE_Q16 : 0;
            RecordSolveColors(list, debugRing, constants);

            if (iteration < iterations)
                RecordPairPass(list, debugRing, Pass::UpdateDuals, constants, PAIR_ARGS_JOINTS);  // 後ろはジョイント

            if (iteration + 1 == iterations) {
                Constants heat = constants;
                heat.color = (int32_t)substep;  // CollectHeat は色を使わない。小刻みの番号を渡す(T-0542)
                RecordPass(list, debugRing, Pass::CollectHeat, heat,
                           m_pairCapacity * PX_MANIFOLD_POINTS);  // 池の全部の点(HeatShare が全部読む。T-1629)
                RecordPass(list, debugRing, Pass::UpdateVelocity, constants, m_bodyCount);
            }
        }

        if (graph)
            RecordColorListStates(list, false);

        if (colorList)
            RecordColorArgumentStates(list, false);
    }

    // 1 回の反復の色ごとの解。skipEmptyColors なら「その色の物がいる」(u13)の述語つき。
    // 述語をかけるときの色ごとの解は Compute(述語と DispatchGraph は組み合わせない。SkipsEmptyColors)
    void GpuPhysics::RecordSolveColors(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                       Constants constants) {
        const bool colorPredicates = SkipsEmptyColors();
        const int32_t colorCount = m_options.dispatchedColors == 0
                                       ? (int32_t)PX_GPU_MAX_COLORS
                                       : std::min((int32_t)PX_GPU_MAX_COLORS, (int32_t)m_options.dispatchedColors);
        for (int32_t color = 0; color < colorCount; ++color) {
            constants.color = color;
            if (colorPredicates) {
                list->SetPredication(m_uavs[COLOR_PREDICATE_UAV].Get(), (uint64_t)color * sizeof(uint64_t),
                                     D3D12_PREDICATION_OP_EQUAL_ZERO);  // 0 ならその色の解を飛ばす
            }

            if (m_options.solver == GpuPhysicsSolver::Graph)
                RecordSolveColorGraph(list, debugRing, constants, color);
            else if (m_options.solver == GpuPhysicsSolver::ComputeList)
                RecordSolveColorList(list, debugRing, constants, color);
            else
                RecordPass(list, debugRing, Pass::SolveColor, constants,
                           m_bodyCount * THREADS_PER_GROUP);  // 1 グループ = 1 物
        }

        if (colorPredicates)
            list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);  // 戻さないと後ろのパスが黙って飛ぶ
    }

    // 述語のバッファ(u13)の状態: BeginSubstep が UAV で 0 にし、FinishColoring が UAV で書く → 反復の間だけ PREDICATION →
    // 小刻みの終わりに UAV へ戻す(リストの終わりで COMMON に戻り、次のリストの BeginSubstep で UAV に昇格する)
    void GpuPhysics::RecordColorPredicateStates(ID3D12GraphicsCommandList10* list, bool toPredication) const {
        const D3D12_RESOURCE_STATES unordered = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const D3D12_RESOURCE_STATES predication = D3D12_RESOURCE_STATE_PREDICATION;
        const D3D12_RESOURCE_BARRIER barrier = gpu::Transition(m_uavs[COLOR_PREDICATE_UAV].Get(),
                                                               toPredication ? unordered : predication,
                                                               toPredication ? predication : unordered);
        list->ResourceBarrier(1, &barrier);
    }

    // 刻みの終わり: 返す元を入口の重みで分け、帳簿を進める(PhysicsWorld::ReturnHeat と同じ。T-0542)
    void GpuPhysics::RecordReturnHeat(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing) {
        const Constants constants = BaseConstants();
        RecordPass(list, debugRing, Pass::HeatSum, constants, m_bodyCount);
        RecordPass(list, debugRing, Pass::HeatShare, constants, HeatEntryCount());
        RecordPass(list, debugRing, Pass::HeatFinish, constants, 1);
    }

    uint32_t GpuPhysics::HeatEntryCount() const {
        return m_parameters.substeps * m_pairCapacity * PX_MANIFOLD_POINTS;
    }

    void GpuPhysics::RecordReadback(ID3D12GraphicsCommandList10* list) const {
        gpu::RecordCopyToReadback(list, m_uavs[0].Get(), m_bodiesReadback.Get());
        gpu::RecordCopyToReadback(list, m_uavs[8].Get(), m_statsReadback.Get());
        gpu::RecordCopyToReadback(list, m_uavs[14].Get(), m_heatEntriesReadback.Get());
        gpu::RecordCopyToReadback(list, m_uavs[15].Get(), m_heatReadback.Get());
        if (m_timestamps && !m_profiledPasses.empty()) {
            list->ResolveQueryData(m_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0,
                                   (uint32_t)m_profiledPasses.size() + 1, m_timestampReadback.Get(), 0);
        }
    }

    std::vector<PhysicsBody> GpuPhysics::ReadBodies() const {
        std::vector<PhysicsBody> bodies(m_bodyCount);
        if (!gpu::ReadBuffer(m_bodiesReadback.Get(), std::as_writable_bytes(std::span(bodies))))
            bodies.clear();

        return bodies;
    }

    std::vector<PxHeatEntry> GpuPhysics::ReadHeatEntries() const {
        std::vector<PxHeatEntry> entries(HeatEntryCount());
        if (!gpu::ReadBuffer(m_heatEntriesReadback.Get(), std::as_writable_bytes(std::span(entries))))
            return {};

        std::erase_if(entries, [](const PxHeatEntry& entry) { return entry.weight == 0; });
        return entries;
    }

    PxHeatLedger GpuPhysics::ReadHeatLedger() const {
        PxHeatLedger ledger{};
        if (!gpu::ReadBuffer(m_heatReadback.Get(), std::as_writable_bytes(std::span(&ledger, 1))))
            ledger.remainder = INT64_MIN;

        return ledger;
    }

    GpuPhysicsStats GpuPhysics::ReadStats() const {
        GpuPhysicsStats stats;
        if (!gpu::ReadBuffer(m_statsReadback.Get(), std::as_writable_bytes(std::span(&stats, 1))))
            stats.overflow = 0xFFFFFFFFu;

        return stats;
    }

    uint64_t GpuPhysics::StateHash(uint64_t tick, const std::vector<PhysicsBody>& bodies) {
        uint64_t hash = fx::FxMix64(tick);
        for (const PhysicsBody& body : bodies)
            hash = PxHashBody(hash, body);

        return hash;
    }

}  // namespace bicameral::sim
