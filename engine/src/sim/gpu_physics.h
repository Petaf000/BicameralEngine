// gpu_physics.h — 整数の AVBD の 1 刻み(08 §2)を GPU の Compute で走らせる(T-0090)。
// パスは shaders/sim/physics_step.hlsl、物ごと・組ごとの手順は shaders/common/physics_step.hlsli(CPU の sim::PhysicsWorld と共通)。
// CPU の世界とビット一致することを tests/gpu_physics_test.cpp が確かめる。Work Graphs 版と測って比べるのは T-0092。
//
// 使い方:
//   auto physics = GpuPhysics::Create(device, scene, PxDefaultParameters());
//   physics->RecordInitialize(list, debugRingAddress);       // 初めの 1 回
//   physics->RecordStep(list, debugRingAddress);             // 1 刻み(何刻みでも続けて記録してよい)
//   physics->RecordReadback(list);  → 投げて待つ →  physics->ReadBodies() / ReadStats()
// 使わない色(どの物もその色でない)の解の Dispatch は述語(SetPredication)で飛ばす(T-0094。GpuPhysicsOptions::skipEmptyColors)。
// 計測(T-0092): EnableProfiling の後は、パスごとにタイムスタンプを打ち、RecordReadback で読み戻しに入れる。
//   リストが終わってから AccumulateProfile → ProfileResult でパスの種類ごとの GPU 時間。
// debugRingAddress は debug のビルドでシェーダーの FX_ASSERT が書くデバッグのリング(gpu::DebugRing。必ず結ぶ)。
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "gpu/com_ptr.h"
#include "gpu/resources.h"
#include "gpu/work_graph.h"
#include "sim/physics_world.h"

namespace bicameral::sim {

    // 色ごとの解き方(T-0092 で測って Compute にした。ADR-0002「計測」。T-1627 で測って ComputeList を既定に。ADR-0635)
    enum class GpuPhysicsSolver : uint8_t {
        Compute,      // 色ごとに Dispatch、1 グループ = 1 物、1 スレッド = 1 接触点(physics_step.hlsl の SolveColor)
        Graph,        // 同じ解き方を、色ごとの物の一覧を入力にした Work Graph で(physics_graph.hlsl の SolveBodyNode)
        ComputeList,  // 色ごとの物の一覧を、その色の物の数の間接の Dispatch で(physics_step.hlsl の SolveColorList。T-1627)
    };

    // 数は固定(足りなければ GpuPhysicsStats::overflow に印が付く)
    struct GpuPhysicsOptions {
        // 組の池の大きさ = 物の数 × これ(平均。持ち主の物 1 つの組の数に上限は無い。T-1637・ADR-0649)。
        // 足りない時は overflow に印が付き、GpuPhysicsStats::pairsNeeded に要った数が出る
        uint32_t pairsPerBody = 16;
        uint32_t incidentPerBody = 24;  // 動く物 1 つあたりの、入っている組の数
        // 彩色(Jones-Plassmann)の並列の回の数(剥がしの PX_COLOR_PEEL_ROUNDS + 1 パスは別)。残りは ColorRemaining が 1 グループで
        // 塗り切るので、どの数でも同じ色になる(費用だけが変わる。1000 個の山で 8 が最も安かった。T-1638・ADR-0653)
        uint32_t colorRounds = 8;

        // 広域の選別 → 接触の幾何を Work Graph(physics_graph.hlsl)で走らせる。false なら Compute の 2 パス(T-0092。ADR-0002「計測」)
        bool broadphaseGraph = true;
        GpuPhysicsSolver solver = GpuPhysicsSolver::ComputeList;

        // 広域の選別の候補を一様な格子のハッシュから探す(T-1627・ADR-0635)。false なら総当たり(持ち主ごとに全部の物)。
        // どちらも同じ候補・同じ結果(CPU とビット一致)。測り比べのための口
        bool broadphaseGrid = true;

        // どの物も使わない色の解の Dispatch を述語(SetPredication)で飛ばす(T-0094。solver = Compute のとき。
        // ComputeList は空の色が 0 グループの間接の Dispatch になるので述語は要らない)
        bool skipEmptyColors = true;

        // 測りの口(T-1523): 色の解を投げる色の数の上限。使う色より少ないと結果が変わる(CPU とのビット一致で落ちる)。
        // 空の色の発行(述語で飛ばす Dispatch と UAV の壁)の費用を測るためだけに使う
        uint32_t dispatchedColors = 0;  // 0 = 全部(PX_GPU_MAX_COLORS)
    };

    // shaders/sim/physics_step.hlsl の統計の並び(g_stats)
    struct GpuPhysicsStats {
        int64_t maxPenetration = 0;  // 2^-20 m
        uint32_t contactCount = 0;
        uint32_t colorCount = 0;
        uint32_t solveFailures = 0;
        uint32_t overflow =
            0;  // 1 組の池 / 2 一覧 / 4 塗れなかった物 / 8 色が多すぎる / 16 ジョイントの一覧。0 でなければ結果は信用できない

        // 計器: 小刻みの組の数(池の全体)の、これまでの最大(あふれても要った数。T-1637)。PairCapacity 以下なら足りている
        uint32_t pairsNeeded = 0;
        // 計器(T-1602): あふれた物が要った組の一覧の数の最大(あふれなければ 0)。incidentPerBody をこれ以上にすれば収まる
        uint32_t incidentNeeded = 0;
    };
    static_assert(sizeof(GpuPhysicsStats) == 32);

    // パスの種類ごとの GPU 時間の合計(計測。T-0092)。時間はタイムスタンプの刻み(キューの GetTimestampFrequency で割る。
    // シミュのコードに浮動小数点を置かないため、ミリ秒にするのは呼ぶ側)
    struct GpuPhysicsPassTime {
        const char* name = "";
        uint64_t count = 0;  // 投げた回数
        uint64_t timestampTicks = 0;
    };

    // 記録の進み(CPU 側の控え)。巻き戻し(T-0143)で保存点と一緒に写し、戻すときに戻す
    struct GpuPhysicsCursor {
        uint64_t tick = 0;
        uint32_t currentHalf = 1;  // 今の小刻みの組の枠
        int64_t gravity = 0;       // その刻みの重力(2^-20 m/s²。環境の値のホットリロードで替わる。T-0444)
    };

    class GpuPhysics {
    public:
        [[nodiscard]] static std::expected<GpuPhysics, std::string> Create(ID3D12Device5* device,
                                                                           const PhysicsScene& scene,
                                                                           const physics::PxParameters& parameters,
                                                                           const GpuPhysicsOptions& options = {});

        void RecordInitialize(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);
        void RecordStep(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);
        void RecordReadback(ID3D12GraphicsCommandList10* list) const;

        // RecordReadback を含むリストが終わってから
        [[nodiscard]] std::vector<PhysicsBody> ReadBodies() const;
        [[nodiscard]] GpuPhysicsStats ReadStats() const;

        // 直近の刻みの熱の入口(重みが 0 でないものだけ。並びは枠の順)と熱の帳簿(T-0542。PhysicsWorld::HeatEntries・HeatLedger と比べる)
        [[nodiscard]] std::vector<physics::PxHeatEntry> ReadHeatEntries() const;
        [[nodiscard]] physics::PxHeatLedger ReadHeatLedger() const;

        // 熱の入口のバッファ(PxHeatEntry × HeatEntryCount。u14)。仮の世界の適用が読む(T-0561)
        [[nodiscard]] ID3D12Resource* HeatEntries() const { return m_uavs[14].Get(); }
        [[nodiscard]] uint32_t HeatEntryCount() const;

        [[nodiscard]] uint64_t Tick() const { return m_tick; }
        [[nodiscard]] uint32_t BodyCount() const { return m_bodyCount; }

        // 組の池の枠の数(u1・u9 の 1 組の大きさ。T-1637)
        [[nodiscard]] uint32_t PairCapacity() const { return m_pairCapacity; }

        // 物のバッファ(PhysicsBody × BodyCount。physics_bindings.hlsli の u0)。仮の世界の刻みが押す・ハッシュ・抽出で読み書きする(T-0098)
        [[nodiscard]] ID3D12Resource* Bodies() const { return m_uavs[0].Get(); }

        // --- 巻き戻し(T-0143。sim/probe_save_point.cpp)---
        // 刻みをまたいで残る GPU の状態(u0〜u17。一時的なものも含めて全部写す。リストの間は COMMON)
        [[nodiscard]] std::span<const ComPtr<ID3D12Resource>> StateBuffers() const { return m_uavs; }
        [[nodiscard]] GpuPhysicsCursor Cursor() const {
            return {.tick = m_tick, .currentHalf = m_half, .gravity = m_gravity};
        }
        void SetCursor(const GpuPhysicsCursor& cursor) {
            m_tick = cursor.tick;
            m_half = cursor.currentHalf;
            m_gravity = cursor.gravity;
        }

        // --- 環境の値のホットリロード(T-0444・ADR-0194)---
        // 次に記録する刻みから重力を替える(2^-20 m/s²。PxGravityFromMicrometers で作る。0 以上)。刻みの境目でだけ呼ぶ
        // (RecordStep の間)。記録の順 = 刻みの順なので、前に記録した刻みは前の重力のまま。RecordInitialize で作った時の重力に戻る
        void SetGravity(int64_t gravity) { m_gravity = gravity; }
        [[nodiscard]] int64_t Gravity() const { return m_gravity; }

        // --- 計測(T-0092)---
        [[nodiscard]] bool EnableProfiling(ID3D12Device* device);
        void AccumulateProfile();
        [[nodiscard]] std::vector<GpuPhysicsPassTime> ProfileResult() const;

        // 物の状態のハッシュ(PhysicsWorld::StateHash と同じ式)
        [[nodiscard]] static uint64_t StateHash(uint64_t tick, const std::vector<PhysicsBody>& bodies);

    private:
        // shaders/sim/physics_step.hlsl の入口(.cso の名前と同じ順)
        enum class Pass : uint8_t {
            Initialize,
            BeginSubstep,
            Broadphase,
            Narrowphase,
            PrepareManifolds,
            ColorRound,
            FinishColoring,
            Recollide,
            SolveColor,
            UpdateDuals,
            UpdateVelocity,
            Finish,
            BuildManifolds,  // Work Graph の後で組を作る(broadphaseGraph のとき)
            CollectHeat,     // 熱の入口(T-0542)
            HeatSum,
            HeatShare,
            HeatFinish,
            PeelRound,          // 彩色の優先度を決める剥がし(T-1524)
            BuildJointLists,    // 物ごとのジョイントの一覧(初めに 1 回。T-1556)
            UpdateJointDamage,  // ジョイントの傷みと切れ(刻みの終わり。T-1570)
            ConvexNarrowphase,  // 丸めた凸の組の当たり(接触の生成の前。physics_convex.hlsl。T-1591)
            ConvexRecollide,    // 丸めた凸の組の探し直し(Recollide の前)
            GridPrepare,        // 広域の選別の格子: 動く物の半径の最大(初めに 1 回。T-1627)
            GridClear,          // 格子: 箱を空に(小刻みごと)
            GridMeasure,        // 格子: 物の箱と、動く物の箱の幅の最大
            GridCount,          // 格子: 物の範囲と箱ごとの数
            GridScan,           // 格子: 箱の始まり(1 グループ)
            GridFill,           // 格子: 物を箱へ
            SolveColorList,     // 色ごとの物の一覧を間接の Dispatch で解く(GpuPhysicsSolver::ComputeList。T-1627)
            ColorRemaining,     // 彩色の残りを 1 グループで塗り切る(T-1638)
            PairScan,           // 組の池: 持ち主ごとの数の前の和と間接の引数(1 グループ。T-1637)
            PairFill,           // 組の池: 持ち主ごとに池へ埋める
            BroadphaseGraph,    // Work Graph(Pipeline は無い。m_graph)
            SolveColorGraph,    // Work Graph(GpuPhysicsSolver::Graph)
            Count,
        };

        // b0 のルート定数(physics_step.hlsl の RootConstants と同じ順)
        struct Constants {
            uint32_t bodyCount = 0;
            uint32_t pairCapacity = 0;
            uint32_t incidentPerBody = 0;
            uint32_t currentHalf = 0;
            uint32_t tickLow = 0;
            uint32_t tickHigh = 0;
            uint32_t frictionQ16 = 0;
            int32_t color = 0;
            uint32_t alphaQ16 = 0;
            uint32_t colorIn = 0;
            uint32_t resetStats = 0;
            uint32_t solveEntry = 0;
            uint32_t colorBodiesLow = 0;
            uint32_t colorBodiesHigh = 0;
            uint32_t gravityLow = 0;  // 今の重力(T-0444)
            uint32_t gravityHigh = 0;
            uint32_t jointCount = 0;  // T-1556
        };

        [[nodiscard]] std::expected<void, std::string> CreatePipelines(ID3D12Device5* device);
        [[nodiscard]] std::expected<void, std::string> CreateBuffers(ID3D12Device5* device, const PhysicsScene& scene);
        void RecordSubstep(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, uint32_t substep);
        void RecordColoring(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                            Constants constants);
        void RecordIterations(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                              Constants constants, uint32_t substep);
        void RecordReturnHeat(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing);
        void RecordSolveColors(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                               Constants constants);
        void RecordColorPredicateStates(ID3D12GraphicsCommandList10* list, bool toPredication) const;
        [[nodiscard]] bool SkipsEmptyColors() const {
            return m_options.skipEmptyColors && m_options.solver == GpuPhysicsSolver::Compute;
        }
        void RecordPass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, Pass pass,
                        const Constants& constants, uint32_t threadCount);
        void RecordPassGroups(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, Pass pass,
                              const Constants& constants, uint32_t groupCount);
        void RecordPairPass(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing, Pass pass,
                            const Constants& constants, uint32_t argumentsWord);
        void RecordPairPool(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                            const Constants& constants);
        void RecordPairArgumentStates(ID3D12GraphicsCommandList10* list, bool toArguments) const;
        void RecordSolveColorGraph(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                   const Constants& constants, int32_t color);
        void RecordColorListStates(ID3D12GraphicsCommandList10* list, bool toGraphInput) const;
        void RecordColorArgumentStates(ID3D12GraphicsCommandList10* list, bool toArguments) const;
        void RecordSolveColorList(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                  const Constants& constants, int32_t color);
        void SetGraphProgram(ID3D12GraphicsCommandList10* list);
        void RecordBroadphaseGrid(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                  const Constants& constants);
        void RecordBroadphaseGraph(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                                   const Constants& constants);
        void BindRoot(ID3D12GraphicsCommandList10* list, D3D12_GPU_VIRTUAL_ADDRESS debugRing,
                      const Constants& constants) const;
        void RecordProfileStart(ID3D12GraphicsCommandList10* list) const;
        void RecordTimestamp(ID3D12GraphicsCommandList10* list, Pass pass);
        [[nodiscard]] Constants BaseConstants() const;

        physics::PxParameters m_parameters{};
        GpuPhysicsOptions m_options;
        uint32_t m_bodyCount = 0;
        uint32_t m_jointCount = 0;
        uint32_t m_pairCapacity = 0;  // 組の池の枠の数 = 物の数 × pairsPerBody(T-1637)
        uint32_t m_frictionQ16 = 0;
        uint64_t m_tick = 0;
        uint32_t m_half = 1;    // 今の小刻みの組の枠(小刻みの初めに入れ替える)
        int64_t m_gravity = 0;  // 今の重力(ルート定数で渡す。作った時は m_parameters.gravity。T-0444)

        ComPtr<ID3D12RootSignature> m_rootSignature;
        ComPtr<ID3D12CommandSignature> m_dispatchSignature;  // 色ごとの間接の Dispatch(ComputeList)・組の池のパス
        // 組の池のパスの間接の引数(PairScan が u2 の後ろに書いたものを小刻みごとに写す。結び付けは足さない。T-1637)
        ComPtr<ID3D12Resource> m_pairArguments;
        std::array<ComPtr<ID3D12PipelineState>, (size_t)Pass::Count> m_pipelines;  // BroadphaseGraph は空
        std::unique_ptr<gpu::WorkGraph> m_graph;  // broadphaseGraph か solver == Graph のときだけ(physics_graph.hlsl)
        uint32_t m_broadphaseEntry = 0;
        uint32_t m_solveEntry = 0;
        bool m_graphInitialized = false;                // 裏のメモリを初期化する SetProgram を記録したか
        bool m_graphProgramSet = false;                 // 今のリストの状態がグラフか(Compute のパスが PSO に戻す)
        std::array<ComPtr<ID3D12Resource>, 18> m_uavs;  // u0〜u17(physics_bindings.hlsli の結び付け)
        std::array<ComPtr<ID3D12Resource>, 4>
            m_srvs;                         // t0 パラメータ・t1 初めの物・t2 初めのジョイント・t3 丸めた凸の池
        gpu::ResidentBuffer m_convexPool;   // t3 の既定のヒープの写し(T-1591)
        bool m_convexPoolUploaded = false;  // 写しを記録したか(RecordInitialize の初めの 1 回)
        bool m_hasConvex = false;           // 丸めた凸の物がある(凸のパスを投げる)
        ComPtr<ID3D12Resource> m_jointListStartsUpload;  // u17 の頭のジョイントの一覧の始まり(CPU が数える。T-1602)
        bool m_jointListStartsUploaded = false;          // 写しを記録したか(RecordInitialize の初めの 1 回)
        ComPtr<ID3D12Resource> m_bodiesReadback;
        ComPtr<ID3D12Resource> m_heatEntriesReadback;
        ComPtr<ID3D12Resource> m_heatReadback;
        ComPtr<ID3D12Resource> m_statsReadback;

        // --- 計測(T-0092)---
        ComPtr<ID3D12QueryHeap> m_timestamps;  // [0] リストの始め、[1 + n] n 番目のパスの後
        ComPtr<ID3D12Resource> m_timestampReadback;
        std::vector<Pass> m_profiledPasses;  // 今のリストで打ったパスの順
        std::array<uint64_t, (size_t)Pass::Count> m_profileCounts{};
        std::array<uint64_t, (size_t)Pass::Count> m_profileTicks{};
    };

}  // namespace bicameral::sim
