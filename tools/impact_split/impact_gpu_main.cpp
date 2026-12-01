// impact_gpu_main.cpp — 物の列 O-4(T-1414)の試作: 当たった所からの分け直しを GPU の Compute のパス(impact_split_gpu.hlsl)で走らせ、
// 1 回の分け直しの時間を V(影響するボクセル)= 2 千 / 2 万 / 10 万 / 26 万で測り、CPU の試作(impact_split.cpp)と分かれ方を比べる。
// 使い方: impact_split_gpu [--repeat n(既定 21)] [--out フォルダ(既定は BICAMERAL_OUT か .)] [--warp]
// 書き出し: <out>/o4_bench.csv(場面ごとの中央値・パスごとの内訳・CPU との比べ)。標準出力に docs/perf.md 用の表の行。
// 捨てる試作(main の土台の共通部分に足さない)。点の衝撃だけ(線の刃の種と切る順は未移植)。
// 比べ方: GPU は float・CPU は double なので、種と境が等しい距離の近くで振り分けが分かれうる。同じ機械で決定的(D-709)なので許容で比べる:
//   ① 対象の外のボクセルの塊の番号が同じ ② 対象のボクセルの分かれ方(番号の付け替えを除いて)が違うボクセルの数
//   ③ つなぎ目(塊の対・面の数・切れた印)の一致 ④ 切れていないつなぎ目でつながった欠片の数と一番大きい欠片の割合。
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "impact_split.h"
#include "voxel_object.h"

using namespace bicameral;
using namespace bicameral::impact;
namespace fs = std::filesystem;

namespace {

    // --- impact_split_gpu.hlsl と同じ値 ---
    constexpr uint32_t GROUP_SIZE = 256;
    constexpr uint32_t HIST_CAPACITY = 1024;
    constexpr uint32_t SEED_CAPACITY = 4096;
    constexpr uint32_t NEW_CHUNK_CAPACITY = 8192;
    constexpr uint32_t HASH_CAPACITY = 16384;
    constexpr uint32_t HASH_STRIDE = 8;
    constexpr uint32_t PREV_CAPACITY = 4096;
    constexpr uint32_t JOINT_CAPACITY = 8192;
    constexpr uint32_t ACCUM_STRIDE = 20;
    constexpr uint32_t GROUP_CAPACITY = 8192;
    constexpr uint32_t COUNTER_COUNT = 16;
    constexpr uint32_t FLAG_CUT = 1;
    constexpr uint32_t FLAG_REMOVED = 2;

    enum Counter : uint32_t {
        C_SEEDS = 0,
        C_NEW_CHUNKS = 1,
        C_JOINTS = 2,
        C_TARGET_CHUNKS = 3,
        C_TARGET_VOXELS = 4,
        C_JOINTS_CUT = 5,
        C_OVERFLOW = 6,
        C_ENERGY_USED = 7,
        C_RADIUS = 8,
    };

    struct GpuParams {
        // --- 大きさ ---
        uint32_t sizeX = 0;
        uint32_t sizeY = 0;
        uint32_t sizeZ = 0;
        uint32_t gridCount = 0;
        uint32_t cellsX = 0;
        uint32_t cellsY = 0;
        uint32_t cellsZ = 0;
        uint32_t cellCount = 0;
        uint32_t chunkCount = 0;
        uint32_t oldJointCount = 0;
        uint32_t keyLo = 0;
        uint32_t keyHi = 0;
        uint32_t histBins = 0;
        uint32_t groupCount = 0;
        uint32_t pad0 = 0;
        uint32_t pad1 = 0;

        // --- 材料と衝撃 ---
        float voxelM = 0;
        float r0 = 0;
        float fractureG = 0;
        float coarseM = 0;
        std::array<float, 3> point{};
        float energyJ = 0;
        std::array<float, 3> direction{};
        float radiusFactor = 0;
        float maxRadius = 0;
        float directionBias = 0;
        float pad2 = 0;
        float pad3 = 0;
    };
    static_assert(sizeof(GpuParams) == 128);

    struct GpuChunk {
        std::array<float, 3> seed{};
        uint32_t origin = NO_CHUNK;
        std::array<float, 3> boundsMin{};
        uint32_t voxelCount = 0;
        std::array<float, 3> boundsMax{};
        uint32_t exposedFaces = 0;
        std::array<float, 3> centroid{};
        uint32_t isTarget = 0;
        std::array<float, 3> axis0{};
        float halfExtent0 = 0;
        std::array<float, 3> axis1{};
        float halfExtent1 = 0;
        std::array<float, 3> axis2{};
        float halfExtent2 = 0;
        std::array<float, 6> inertia{};
        uint32_t pad0 = 0;
        uint32_t pad1 = 0;
    };
    static_assert(sizeof(GpuChunk) == 144);

    struct GpuJoint {
        uint32_t chunkA = 0;
        uint32_t chunkB = 0;
        uint32_t faceCount = 0;
        uint32_t flags = 0;
        std::array<float, 3> centroid{};
        float damage = 0;
        std::array<float, 3> normal{};
        float area = 0;
        float cutKey = 0;
        uint32_t pad0 = 0;
        uint32_t pad1 = 0;
        uint32_t pad2 = 0;
    };
    static_assert(sizeof(GpuJoint) == 64);

    // --- パス(HLSL の入口)と、CPU の段(SplitTimings)との対応 ---
    enum class Stage : uint8_t { Target, Seeds, Assign, Connect, Info, Joints, Cut };
    constexpr std::array<const char*, 7> STAGE_NAMES = {"target", "seeds",  "assign", "connect",
                                                        "info",   "joints", "cut"};

    enum class Size : uint8_t { Grid, One, Clear, Scatter, NewChunks, Hash, JointPairs };

    struct Pass {
        const char* entry;
        Stage stage;
        Size size;
    };

    constexpr std::array<Pass, 19> PASSES = {{
        {"ClearPass", Stage::Target, Size::Clear},
        {"HistogramPass", Stage::Target, Size::Grid},
        {"SetupPass", Stage::Target, Size::One},
        {"ScatterPass", Stage::Seeds, Size::Scatter},
        {"SeedCompactPass", Stage::Seeds, Size::One},
        {"AssignPass", Stage::Assign, Size::Grid},
        {"UnionPass", Stage::Connect, Size::Grid},
        {"CompressPass", Stage::Connect, Size::Grid},
        {"CountRootsPass", Stage::Connect, Size::Grid},
        {"ScanGroupsPass", Stage::Connect, Size::One},
        {"RootIdsPass", Stage::Connect, Size::Grid},
        {"RelabelPass", Stage::Connect, Size::Grid},
        {"InfoSumPass", Stage::Info, Size::Grid},
        {"InfoFinishPass", Stage::Info, Size::NewChunks},
        {"ExtentPass", Stage::Info, Size::Grid},
        {"FacesPass", Stage::Joints, Size::Grid},
        {"HashCompactPass", Stage::Joints, Size::Hash},
        {"RankCountPass", Stage::Cut, Size::JointPairs},
        {"CutPass", Stage::Cut, Size::One},
    }};

    // ルートの UAV の並び(u0..u16)
    enum Slot : uint32_t {
        S_PARAMS,
        S_CHUNK_OF,
        S_CHUNKS,
        S_HIST,
        S_SEED_SLOTS,
        S_SEEDS,
        S_ASSIGN,
        S_PARENT,
        S_GROUP_SCAN,
        S_ACCUM,
        S_HASH_KEYS,
        S_HASH_SUMS,
        S_JOINTS,
        S_OLD_JOINTS,
        S_PREV_KEYS,
        S_ORDER,
        S_COUNTERS,
        SLOT_COUNT,
    };

    struct Options {
        fs::path outputDirectory = ".";
        int repeat = 21;
        gpu::AdapterKind adapter = gpu::AdapterKind::Hardware;
    };

    struct Case {
        std::string name;
        VoxelObject object;
        std::vector<Joint> joints;
        ImpactRecord impact;
    };

    struct GpuResult {
        std::vector<double> passMs;  // パスごとの中央値
        double totalMs = 0;          // 合計の中央値
        double minTotalMs = 0;
        double maxTotalMs = 0;
        std::vector<uint32_t> chunkOf;
        std::vector<GpuChunk> chunks;
        std::vector<GpuJoint> joints;
        std::vector<GpuJoint> oldJoints;
        std::array<uint32_t, COUNTER_COUNT> counters{};
    };

    fs::path EnvironmentOutput() {
        char* value = nullptr;
        size_t length = 0;
        if (_dupenv_s(&value, &length, "BICAMERAL_OUT") != 0 || value == nullptr)
            return ".";
        fs::path path = value;
        std::free(value);
        return path;
    }

    Options ParseOptions(int argc, char** argv) {
        Options options;
        options.outputDirectory = EnvironmentOutput();
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--out" && i + 1 < argc)
                options.outputDirectory = argv[++i];
            else if (arg == "--repeat" && i + 1 < argc)
                options.repeat = std::max(1, std::atoi(argv[++i]));
            else if (arg == "--warp")
                options.adapter = gpu::AdapterKind::Warp;
        }
        return options;
    }

    double Median(std::vector<double> values) {
        std::ranges::sort(values);
        return values[values.size() / 2];
    }

    std::array<float, 3> ToFloat3(Vec3 v) {
        return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)};
    }

    uint32_t DivideUp(uint64_t value, uint32_t by) {
        return static_cast<uint32_t>((value + by - 1) / by);
    }

    // ============================================================================================================
    // 入力を GPU の形へ
    // ============================================================================================================

    GpuParams MakeParams(const Case& scene, const Material& material, const SplitParameters& parameters) {
        const VoxelObject& object = scene.object;
        GpuParams params;
        params.sizeX = static_cast<uint32_t>(object.sizeX);
        params.sizeY = static_cast<uint32_t>(object.sizeY);
        params.sizeZ = static_cast<uint32_t>(object.sizeZ);
        params.gridCount = static_cast<uint32_t>(object.chunkOf.size());

        // 種の格子は物の箱の全部(CPU は半径の箱。外のセルは距離で落ちるので同じ種になる)
        const Vec3 extent = object.Extent();
        const double r0 = material.minFragmentM;
        params.cellsX = static_cast<uint32_t>(std::floor(extent.x / r0)) + 1;
        params.cellsY = static_cast<uint32_t>(std::floor(extent.y / r0)) + 1;
        params.cellsZ = static_cast<uint32_t>(std::floor(extent.z / r0)) + 1;
        params.cellCount = params.cellsX * params.cellsY * params.cellsZ;

        params.chunkCount = static_cast<uint32_t>(object.chunks.size());
        params.oldJointCount = static_cast<uint32_t>(scene.joints.size());
        params.keyLo = static_cast<uint32_t>(scene.impact.key & 0xFFFFFFFFu);
        params.keyHi = static_cast<uint32_t>(scene.impact.key >> 32);
        const double maxRadius = Length(extent);
        params.histBins = static_cast<uint32_t>(std::ceil(maxRadius / object.voxelM)) + 1;
        params.groupCount = DivideUp(params.gridCount, GROUP_SIZE);

        params.voxelM = static_cast<float>(object.voxelM);
        params.r0 = static_cast<float>(r0);
        params.fractureG = static_cast<float>(material.fractureEnergyJPerM2);
        params.coarseM = static_cast<float>(material.coarseChunkM);
        params.point = ToFloat3(scene.impact.pointM);
        params.energyJ = static_cast<float>(scene.impact.energyJ);
        params.direction = ToFloat3(scene.impact.direction);
        params.radiusFactor = static_cast<float>(parameters.radiusFactor);
        params.maxRadius = static_cast<float>(maxRadius);
        params.directionBias = static_cast<float>(parameters.directionBias);
        return params;
    }

    std::vector<GpuChunk> MakeChunks(const VoxelObject& object) {
        std::vector<GpuChunk> chunks;
        chunks.reserve(object.chunks.size());
        for (const Chunk& chunk : object.chunks) {
            GpuChunk g;
            g.seed = ToFloat3(chunk.seed);
            g.origin = chunk.origin;
            g.boundsMin = ToFloat3(chunk.boundsMin);
            g.voxelCount = chunk.voxelCount;
            g.boundsMax = ToFloat3(chunk.boundsMax);
            g.exposedFaces = chunk.exposedFaces;
            g.centroid = ToFloat3(chunk.centroid);
            chunks.push_back(g);
        }
        return chunks;
    }

    std::vector<GpuJoint> MakeJoints(const std::vector<Joint>& joints) {
        std::vector<GpuJoint> result;
        result.reserve(joints.size());
        for (const Joint& joint : joints) {
            GpuJoint g;
            g.chunkA = joint.chunkA;
            g.chunkB = joint.chunkB;
            g.faceCount = joint.faceCount;
            g.flags = joint.cut ? FLAG_CUT : 0;
            g.centroid = ToFloat3(joint.centroidM);
            g.damage = static_cast<float>(joint.damage);
            g.normal = ToFloat3(joint.normal);
            g.area = static_cast<float>(joint.areaM2);
            result.push_back(g);
        }
        if (result.empty())
            result.emplace_back();  // 0 の大きさのバッファを作らない
        return result;
    }

    template <typename T>
    std::span<const std::byte> Bytes(const std::vector<T>& values) {
        return std::as_bytes(std::span(values));
    }

    // ============================================================================================================
    // GPU で走らせる
    // ============================================================================================================

    class GpuSplitter {
    public:
        bool Create(ID3D12Device5* device, gpu::ImmediateQueue* queue) {
            m_device = device;
            m_queue = queue;
            m_rootSignature = gpu::CreateRootSignature(device, {.uavCount = SLOT_COUNT});
            if (!m_rootSignature)
                return false;

            for (const Pass& pass : PASSES) {
                const auto bytecode = gpu::LoadShader(std::string("impact_split/") + pass.entry + ".cso");
                if (!bytecode) {
                    std::printf("シェーダーを読めない: %s\n", bytecode.error().c_str());
                    return false;
                }
                ComPtr<ID3D12PipelineState> pipeline = gpu::CreateComputePipeline(device, m_rootSignature.Get(),
                                                                                  *bytecode);
                if (!pipeline)
                    return false;
                m_pipelines.push_back(pipeline);
            }

            const D3D12_QUERY_HEAP_DESC heapDesc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP,
                                                 .Count = static_cast<UINT>(PASSES.size() + 1)};
            if (FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&m_queryHeap))))
                return false;

            m_timestampReadback = gpu::CreateBuffer(device, (PASSES.size() + 1) * sizeof(uint64_t),
                                                    gpu::BufferKind::Readback);
            uint64_t frequency = 0;
            if (FAILED(queue->Native()->GetTimestampFrequency(&frequency)))
                return false;
            m_ticksPerMs = static_cast<double>(frequency) / 1000.0;
            return m_timestampReadback != nullptr;
        }

        std::optional<GpuResult> Run(const Case& scene, const Material& material, const SplitParameters& parameters,
                                     int repeat) {
            m_params = MakeParams(scene, material, parameters);
            if (!Prepare(scene))
                return std::nullopt;

            GpuResult result;
            std::vector<std::vector<double>> passRuns(PASSES.size());
            std::vector<double> totals;
            for (int r = 0; r <= repeat; ++r) {  // 1 回目は温め(数に入れない)
                const bool last = r == repeat;
                if (!Restore() || !Execute(last))
                    return std::nullopt;

                std::vector<uint64_t> stamps(PASSES.size() + 1);
                if (!gpu::ReadBuffer(m_timestampReadback.Get(), std::as_writable_bytes(std::span(stamps))))
                    return std::nullopt;
                if (r == 0)
                    continue;

                for (size_t i = 0; i < PASSES.size(); ++i)
                    passRuns[i].push_back(static_cast<double>(stamps[i + 1] - stamps[i]) / m_ticksPerMs);
                totals.push_back(static_cast<double>(stamps.back() - stamps.front()) / m_ticksPerMs);
            }

            for (const auto& runs : passRuns)
                result.passMs.push_back(Median(runs));
            result.totalMs = Median(totals);
            result.minTotalMs = *std::ranges::min_element(totals);
            result.maxTotalMs = *std::ranges::max_element(totals);
            if (!ReadResults(result))
                return std::nullopt;
            return result;
        }

    private:
        struct Buffer {
            ComPtr<ID3D12Resource> work;
            ComPtr<ID3D12Resource> upload;    // 毎回の始めに写す元(無ければ写さない)
            ComPtr<ID3D12Resource> readback;  // 最後の回に読み戻す先(無ければ読まない)
            uint64_t sizeBytes = 0;
            uint64_t uploadBytes = 0;  // 写す量(アップロードのバッファは切り上げた大きさで作られる)
        };

        bool MakeBuffer(Slot slot, uint64_t sizeBytes, std::span<const std::byte> initial, bool readBack) {
            Buffer& buffer = m_buffers[slot];
            buffer = {};
            buffer.sizeBytes = std::max<uint64_t>(sizeBytes, 16);
            buffer.work = gpu::CreateBuffer(m_device, buffer.sizeBytes, gpu::BufferKind::UnorderedAccess);
            if (!initial.empty()) {
                buffer.upload = gpu::CreateFilledUpload(m_device, initial);
                buffer.uploadBytes = initial.size();
            }
            if (readBack)
                buffer.readback = gpu::CreateBuffer(m_device, buffer.sizeBytes, gpu::BufferKind::Readback);
            return buffer.work && (initial.empty() || buffer.upload) && (!readBack || buffer.readback);
        }

        bool Prepare(const Case& scene) {
            const std::vector<GpuParams> params = {m_params};
            const std::vector<GpuChunk> chunks = MakeChunks(scene.object);
            m_oldJoints = MakeJoints(scene.joints);
            const uint64_t grid = m_params.gridCount;
            const uint64_t chunkBytes = (chunks.size() + NEW_CHUNK_CAPACITY) * sizeof(GpuChunk);
            return MakeBuffer(S_PARAMS, sizeof(GpuParams), Bytes(params), false) &&
                   MakeBuffer(S_CHUNK_OF, grid * 4, Bytes(scene.object.chunkOf), true) &&
                   MakeBuffer(S_CHUNKS, chunkBytes, Bytes(chunks), true) &&
                   MakeBuffer(S_HIST, HIST_CAPACITY * 4, {}, false) &&
                   MakeBuffer(S_SEED_SLOTS, uint64_t{m_params.cellCount} * 16, {}, false) &&
                   MakeBuffer(S_SEEDS, SEED_CAPACITY * 16, {}, false) && MakeBuffer(S_ASSIGN, grid * 4, {}, false) &&
                   MakeBuffer(S_PARENT, grid * 4, {}, false) &&
                   MakeBuffer(S_GROUP_SCAN, 2 * GROUP_CAPACITY * 4, {}, false) &&
                   MakeBuffer(S_ACCUM, uint64_t{NEW_CHUNK_CAPACITY} * ACCUM_STRIDE * 4, {}, false) &&
                   MakeBuffer(S_HASH_KEYS, HASH_CAPACITY * 4, {}, false) &&
                   MakeBuffer(S_HASH_SUMS, uint64_t{HASH_CAPACITY} * HASH_STRIDE * 4, {}, false) &&
                   MakeBuffer(S_JOINTS, uint64_t{JOINT_CAPACITY} * sizeof(GpuJoint), {}, true) &&
                   MakeBuffer(S_OLD_JOINTS, m_oldJoints.size() * sizeof(GpuJoint), Bytes(m_oldJoints), true) &&
                   MakeBuffer(S_PREV_KEYS, 2 * PREV_CAPACITY * 4, {}, false) &&
                   MakeBuffer(S_ORDER, JOINT_CAPACITY * 4, {}, false) &&
                   MakeBuffer(S_COUNTERS, COUNTER_COUNT * 4, {}, true);
        }

        // 分け直しの前の状態へ戻す(時間に入れない)
        bool Restore() {
            ID3D12GraphicsCommandList10* list = m_queue->Begin();
            if (list == nullptr)
                return false;

            for (const Buffer& buffer : m_buffers) {
                if (buffer.upload)
                    list->CopyBufferRegion(buffer.work.Get(), 0, buffer.upload.Get(), 0, buffer.uploadBytes);
            }
            return m_queue->ExecuteAndWait();
        }

        UINT GroupsFor(Size size) const {
            switch (size) {
                case Size::Grid: return m_params.groupCount;
                case Size::One: return 1;
                case Size::Clear: return DivideUp(HASH_CAPACITY, GROUP_SIZE);
                case Size::Scatter: return DivideUp(std::max(m_params.cellCount, m_params.oldJointCount), GROUP_SIZE);
                case Size::NewChunks: return DivideUp(NEW_CHUNK_CAPACITY, GROUP_SIZE);
                case Size::Hash: return DivideUp(std::max(HASH_CAPACITY, NEW_CHUNK_CAPACITY), GROUP_SIZE);
                case Size::JointPairs: return DivideUp(JOINT_CAPACITY, GROUP_SIZE);  // y も同じ数(Execute)
            }
            return 1;
        }

        bool Execute(bool readBack) {
            ID3D12GraphicsCommandList10* list = m_queue->Begin();
            if (list == nullptr)
                return false;

            list->SetComputeRootSignature(m_rootSignature.Get());
            for (uint32_t slot = 0; slot < SLOT_COUNT; ++slot)
                list->SetComputeRootUnorderedAccessView(slot, m_buffers[slot].work->GetGPUVirtualAddress());

            const D3D12_RESOURCE_BARRIER uavBarrier{.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
                                                    .UAV = {.pResource = nullptr}};
            list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
            for (size_t i = 0; i < PASSES.size(); ++i) {
                list->SetPipelineState(m_pipelines[i].Get());
                const UINT groups = GroupsFor(PASSES[i].size);
                list->Dispatch(groups, PASSES[i].size == Size::JointPairs ? groups : 1, 1);
                list->ResourceBarrier(1, &uavBarrier);
                list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(i + 1));
            }
            list->ResolveQueryData(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0,
                                   static_cast<UINT>(PASSES.size() + 1), m_timestampReadback.Get(), 0);

            if (readBack) {
                for (const Buffer& buffer : m_buffers) {
                    if (buffer.readback)
                        gpu::RecordCopyToReadback(list, buffer.work.Get(), buffer.readback.Get());
                }
            }
            return m_queue->ExecuteAndWait();
        }

        template <typename T>
        bool ReadInto(Slot slot, std::vector<T>& destination, size_t count) {
            std::vector<std::byte> bytes(m_buffers[slot].sizeBytes);
            if (!gpu::ReadBuffer(m_buffers[slot].readback.Get(), bytes))
                return false;
            destination.resize(count);
            std::memcpy(destination.data(), bytes.data(), count * sizeof(T));
            return true;
        }

        bool ReadResults(GpuResult& result) {
            std::vector<uint32_t> counters;
            if (!ReadInto(S_COUNTERS, counters, COUNTER_COUNT))
                return false;
            std::ranges::copy(counters, result.counters.begin());
            const size_t newChunks = result.counters[C_NEW_CHUNKS];
            const size_t joints = std::min<size_t>(result.counters[C_JOINTS], JOINT_CAPACITY);
            return ReadInto(S_CHUNK_OF, result.chunkOf, m_params.gridCount) &&
                   ReadInto(S_CHUNKS, result.chunks, m_params.chunkCount + newChunks) &&
                   ReadInto(S_JOINTS, result.joints, joints) &&
                   ReadInto(S_OLD_JOINTS, result.oldJoints, m_params.oldJointCount);
        }

        ID3D12Device5* m_device = nullptr;
        gpu::ImmediateQueue* m_queue = nullptr;
        ComPtr<ID3D12RootSignature> m_rootSignature;
        std::vector<ComPtr<ID3D12PipelineState>> m_pipelines;
        ComPtr<ID3D12QueryHeap> m_queryHeap;
        ComPtr<ID3D12Resource> m_timestampReadback;
        double m_ticksPerMs = 0;
        std::array<Buffer, SLOT_COUNT> m_buffers;
        GpuParams m_params;
        std::vector<GpuJoint> m_oldJoints;
    };

    // ============================================================================================================
    // CPU の結果と比べる
    // ============================================================================================================

    struct Comparison {
        uint32_t outsideMismatch = 0;    // 対象の外で番号が違うボクセル
        uint32_t partitionMismatch = 0;  // 対象の中で分かれ方が違うボクセル(付け替えを除く)
        uint32_t cpuChunks = 0;
        uint32_t gpuChunks = 0;
        uint32_t cpuJoints = 0;
        uint32_t gpuJoints = 0;
        uint32_t matchedJoints = 0;
        uint32_t sameFaces = 0;
        uint32_t sameCut = 0;
        uint32_t cpuCut = 0;
        uint32_t gpuCut = 0;
        uint32_t cpuPieces = 0;
        uint32_t gpuPieces = 0;
        double cpuLargest = 0;
        double gpuLargest = 0;
    };

    // 欠片の数と、一番大きい欠片のボクセルの割合
    void PieceSummary(const VoxelObject& object, const std::vector<Joint>& joints, uint32_t& pieces, double& largest) {
        const std::vector<uint32_t> pieceOf = FindPieces(object, joints, pieces);
        std::vector<uint64_t> voxels(pieces, 0);
        uint64_t all = 0;
        for (size_t c = 0; c < object.chunks.size(); ++c) {
            if (pieceOf[c] == NO_CHUNK)
                continue;
            voxels[pieceOf[c]] += object.chunks[c].voxelCount;
            all += object.chunks[c].voxelCount;
        }
        largest = all == 0 ? 0 : static_cast<double>(*std::ranges::max_element(voxels)) / static_cast<double>(all);
    }

    Comparison Compare(const VoxelObject& cpuObject, const std::vector<Joint>& cpuJoints, const VoxelObject& input,
                       const GpuResult& gpu) {
        Comparison result;
        const uint32_t firstNew = static_cast<uint32_t>(input.chunks.size());

        // --- ボクセルの分かれ方(GPU の新しい塊 → 一番重なる CPU の塊)---
        std::map<std::pair<uint32_t, uint32_t>, uint32_t> overlap;
        std::map<uint32_t, uint32_t> gpuSize;
        std::map<uint32_t, uint32_t> cpuSize;
        for (size_t v = 0; v < gpu.chunkOf.size(); ++v) {
            const uint32_t g = gpu.chunkOf[v];
            const uint32_t c = cpuObject.chunkOf[v];
            if (g == NO_CHUNK || g < firstNew) {
                result.outsideMismatch += g != c ? 1 : 0;
                continue;
            }
            overlap[{g, c}] += 1;
            gpuSize[g] += 1;
            cpuSize[c] += 1;
        }
        std::map<uint32_t, std::pair<uint32_t, uint32_t>> bestOfGpu;  // g → (c, 重なり)
        std::map<uint32_t, uint32_t> bestOfCpu;                       // c → 重なり
        for (const auto& [key, count] : overlap) {
            auto& best = bestOfGpu[key.first];
            if (count > best.second)
                best = {key.second, count};
            bestOfCpu[key.second] = std::max(bestOfCpu[key.second], count);
        }
        uint32_t mismatchGpu = 0;
        uint32_t mismatchCpu = 0;
        for (const auto& [g, size] : gpuSize)
            mismatchGpu += size - bestOfGpu[g].second;
        for (const auto& [c, size] : cpuSize)
            mismatchCpu += size - bestOfCpu[c];
        result.partitionMismatch = std::max(mismatchGpu, mismatchCpu);

        // --- GPU の結果を CPU の形へ(塊の数とつなぎ目)---
        VoxelObject gpuObject = input;
        gpuObject.chunkOf = gpu.chunkOf;
        gpuObject.chunks.resize(gpu.chunks.size());
        for (size_t c = 0; c < gpu.chunks.size(); ++c)
            gpuObject.chunks[c].voxelCount = gpu.chunks[c].voxelCount;
        result.cpuChunks = static_cast<uint32_t>(cpuObject.AliveChunks());
        result.gpuChunks = static_cast<uint32_t>(gpuObject.AliveChunks());

        std::vector<Joint> gpuJoints;
        auto toJoint = [](const GpuJoint& g) {
            Joint joint;
            joint.chunkA = g.chunkA;
            joint.chunkB = g.chunkB;
            joint.faceCount = g.faceCount;
            joint.cut = (g.flags & FLAG_CUT) != 0;
            joint.damage = g.damage;
            return joint;
        };
        for (const GpuJoint& g : gpu.oldJoints) {
            if ((g.flags & FLAG_REMOVED) == 0)
                gpuJoints.push_back(toJoint(g));
        }
        for (const GpuJoint& g : gpu.joints)
            gpuJoints.push_back(toJoint(g));

        // --- つなぎ目を CPU の番号で突き合わせる ---
        auto mapChunk = [&](uint32_t g) {
            return g < firstNew ? g : bestOfGpu[g].first;
        };
        std::map<uint64_t, const Joint*> cpuByPair;
        for (const Joint& joint : cpuJoints) {
            cpuByPair[PairKey(joint.chunkA, joint.chunkB)] = &joint;
            result.cpuCut += joint.cut ? 1 : 0;
        }
        result.cpuJoints = static_cast<uint32_t>(cpuJoints.size());
        result.gpuJoints = static_cast<uint32_t>(gpuJoints.size());
        for (const Joint& joint : gpuJoints) {
            result.gpuCut += joint.cut ? 1 : 0;
            const auto found = cpuByPair.find(PairKey(mapChunk(joint.chunkA), mapChunk(joint.chunkB)));
            if (found == cpuByPair.end())
                continue;
            result.matchedJoints += 1;
            result.sameFaces += found->second->faceCount == joint.faceCount ? 1 : 0;
            result.sameCut += found->second->cut == joint.cut ? 1 : 0;
        }

        PieceSummary(cpuObject, cpuJoints, result.cpuPieces, result.cpuLargest);
        PieceSummary(gpuObject, gpuJoints, result.gpuPieces, result.gpuLargest);
        return result;
    }

    // ============================================================================================================
    // 場面(T-1413 の impact_main.cpp と同じ物と衝撃。点だけ)
    // ============================================================================================================

    ImpactRecord MakeImpact(Vec3 point, Vec3 direction, uint64_t key, double energyJ) {
        ImpactRecord impact;
        impact.pointM = point;
        impact.direction = Normalize(direction);
        impact.key = key;
        impact.energyJ = energyJ;
        return impact;
    }

    Vec3 RockTop(const VoxelObject& rock) {
        const int x = rock.sizeX / 2 + 3;
        const int y = rock.sizeY / 2;
        for (int z = rock.sizeZ - 1; z >= 0; --z) {
            if (rock.ChunkAt(x, y, z) != NO_CHUNK)
                return rock.Center(x, y, z) + Vec3{0, 0, rock.voxelM * 0.5};
        }
        return rock.Center(x, y, 0);
    }

    std::vector<Case> MakeCases(const Material& material) {
        std::vector<Case> cases;
        Workspace workspace;

        // --- 費用(o3_bench.csv と同じ: 岩をまるごと分け直す + 26 万の岩に 60 J・240 J)---
        struct BenchCase {
            int targetVoxels;
            double energyJ;
        };
        const std::array<BenchCase, 6> benches = {
            {{2000, 1e7}, {20000, 1e7}, {100000, 1e7}, {260000, 1e7}, {260000, 60}, {260000, 240}}};
        constexpr double ROCK_VOLUME_M3 = 0.62;
        for (const BenchCase& bench : benches) {
            Case scene;
            scene.name = std::format("rock_{}k_{:.0f}J", bench.targetVoxels / 1000, bench.energyJ);
            scene.object = MakeRock(0.6, std::cbrt(ROCK_VOLUME_M3 / bench.targetVoxels), 11);
            SplitCoarse(scene.object, material, 7000, workspace);
            scene.joints = BuildAllJoints(scene.object);
            scene.impact = MakeImpact(RockTop(scene.object), {0.25, 0.1, -1}, 101, bench.energyJ);
            cases.push_back(std::move(scene));
        }

        // --- 見た目の場面の点(o3_cases.csv の点の 8 つ)---
        constexpr double VOXEL_M = 0.025;
        struct Shape {
            const char* name;
            VoxelObject object;
            Vec3 point;
            Vec3 direction;
            uint64_t key;
            std::array<double, 2> energiesJ;
            uint64_t seed;
        };
        VoxelObject rock = MakeRock(0.6, VOXEL_M, 11);
        const Vec3 top = RockTop(rock);
        std::vector<Shape> shapes;
        shapes.push_back({"rock", std::move(rock), top, {0.25, 0.1, -1}, 101, {60, 240}, 7000});
        shapes.push_back(
            {"plate", MakeBox("plate", {2.0, 1.0, 0.1}, VOXEL_M), {1.0, 0.5, 0.1}, {0, 0, -1}, 201, {10, 40}, 7001});
        shapes.push_back(
            {"beam", MakeBox("beam", {3.0, 0.2, 0.3}, VOXEL_M), {1.5, 0.1, 0.3}, {0, 0, -1}, 301, {6, 24}, 7002});
        shapes.push_back(
            {"column", MakeBox("column", {0.4, 0.4, 2.4}, VOXEL_M), {0.4, 0.2, 1.0}, {-1, 0, 0}, 401, {16, 64}, 7003});
        for (Shape& shape : shapes) {
            SplitCoarse(shape.object, material, shape.seed, workspace);
            const std::vector<Joint> joints = BuildAllJoints(shape.object);
            for (const double energy : shape.energiesJ) {
                Case scene;
                scene.name = std::format("{}_point_{:.0f}J", shape.name, energy);
                scene.object = shape.object;
                scene.joints = joints;
                scene.impact = MakeImpact(shape.point, shape.direction, shape.key, energy);
                cases.push_back(std::move(scene));
            }
        }
        return cases;
    }

    // 2 回打つ(o3_plate_point_twice_40J と同じ: 板の真ん中に 40 J → 0.25 m 横に 40 J)の 2 回目を GPU で。
    // 1 回目の切れたつなぎ目の引き継ぎ(ADR-0550 の 3)を確かめる
    Case MakeTwiceCase(const Material& material, const SplitParameters& parameters) {
        Workspace workspace;
        Case scene;
        scene.name = "plate_point_twice_40J";
        scene.object = MakeBox("plate", {2.0, 1.0, 0.1}, 0.025);
        SplitCoarse(scene.object, material, 7001, workspace);
        scene.joints = BuildAllJoints(scene.object);
        const ImpactRecord first = MakeImpact({1.0, 0.5, 0.1}, {0, 0, -1}, 201, 40);
        SplitAtImpact(scene.object, scene.joints, first, material, parameters, workspace);
        scene.impact = MakeImpact({1.25, 0.5, 0.1}, {0, 0, -1}, 203, 40);
        return scene;
    }

    // ============================================================================================================
    // 1 つの場面を走らせて書き出す
    // ============================================================================================================

    bool RunCase(GpuSplitter& splitter, const Case& scene, const Material& material, const SplitParameters& parameters,
                 int repeat, std::ofstream& csv) {
        // CPU(同じ入力の写し)
        VoxelObject cpuObject = scene.object;
        std::vector<Joint> cpuJoints = scene.joints;
        Workspace workspace;
        const SplitReport cpu = SplitAtImpact(cpuObject, cpuJoints, scene.impact, material, parameters, workspace);

        const auto gpu = splitter.Run(scene, material, parameters, repeat);
        if (!gpu) {
            std::printf("%s: GPU の実行に失敗\n", scene.name.c_str());
            return false;
        }

        const Comparison compare = Compare(cpuObject, cpuJoints, scene.object, *gpu);
        std::array<double, STAGE_NAMES.size()> stageMs{};
        for (size_t i = 0; i < PASSES.size(); ++i)
            stageMs[static_cast<size_t>(PASSES[i].stage)] += gpu->passMs[i];

        const auto& n = gpu->counters;
        const float radius = std::bit_cast<float>(n[C_RADIUS]);
        const float energyUsed = std::bit_cast<float>(n[C_ENERGY_USED]);
        std::string row = std::format("{},{},{},{},{:.4f},{:.4f},{},{},{},{},{},{},{:.4f},{:.4f},{:.4f},{:.3f}",
                                      scene.name, scene.object.SolidCount(), cpu.targetVoxels, n[C_TARGET_VOXELS],
                                      cpu.radiusM, radius, cpu.seeds, n[C_SEEDS], n[C_NEW_CHUNKS], n[C_JOINTS],
                                      n[C_JOINTS_CUT], n[C_OVERFLOW], gpu->totalMs, gpu->minTotalMs, gpu->maxTotalMs,
                                      cpu.timings.TotalMs());
        for (const double ms : stageMs)
            row += std::format(",{:.4f}", ms);
        row += std::format(",{},{},{},{},{},{},{},{},{},{},{},{},{:.3f},{:.3f},{:.1f},{:.1f}", compare.outsideMismatch,
                           compare.partitionMismatch, compare.cpuChunks, compare.gpuChunks, compare.cpuJoints,
                           compare.gpuJoints, compare.matchedJoints, compare.sameFaces, compare.sameCut, compare.cpuCut,
                           compare.gpuCut, compare.cpuPieces, compare.cpuLargest, compare.gpuLargest, cpu.energyUsedJ,
                           energyUsed);
        row += std::format(",{}", compare.gpuPieces);
        for (const double ms : gpu->passMs)
            row += std::format(",{:.4f}", ms);
        csv << row << "\n";
        std::printf("case %s\n", row.c_str());
        return true;
    }

    void WriteHeader(std::ofstream& csv) {
        csv << "case,solid_voxels,cpu_target_voxels,gpu_target_voxels,cpu_radius_m,gpu_radius_m,cpu_seeds,gpu_seeds,"
               "gpu_new_chunks,gpu_new_joints,gpu_joints_cut,gpu_overflow,gpu_ms_median,gpu_ms_min,gpu_ms_max,cpu_ms";
        for (const char* stage : STAGE_NAMES)
            csv << ",gpu_" << stage << "_ms";
        csv << ",outside_mismatch,partition_mismatch_voxels,cpu_chunks,gpu_chunks,cpu_joints,gpu_joints,"
               "matched_joints,same_faces,same_cut,cpu_cut,gpu_cut,cpu_pieces,cpu_largest,gpu_largest,"
               "cpu_energy_used,gpu_energy_used,gpu_pieces";
        for (const Pass& pass : PASSES)
            csv << ",ms_" << pass.entry;
        csv << "\n";
    }

    int Run(int argc, char** argv) {
        const Options options = ParseOptions(argc, argv);
        fs::create_directories(options.outputDirectory);

        auto device = gpu::Device::Create(options.adapter);
        if (!device) {
            std::printf("デバイスを作れない: %s\n", device.error().c_str());
            return 1;
        }
        auto queue = gpu::ImmediateQueue::Create(device->Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE);
        if (!queue)
            return 1;

        GpuSplitter splitter;
        if (!splitter.Create(device->Get(), &*queue)) {
            std::printf("パイプラインを作れない\n");
            return 1;
        }

        const Material material;
        const SplitParameters parameters;
        std::ofstream csv(options.outputDirectory / "o4_bench.csv");
        WriteHeader(csv);

        std::vector<Case> cases = MakeCases(material);
        cases.push_back(MakeTwiceCase(material, parameters));
        for (const Case& scene : cases) {
            if (!RunCase(splitter, scene, material, parameters, options.repeat, csv))
                return 1;
        }
        std::printf("done -> %s\n", (options.outputDirectory / "o4_bench.csv").string().c_str());
        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(argc, argv);
    SingletonFinalizer::Finalize();  // ログを閉じる
    return exitCode;
}
