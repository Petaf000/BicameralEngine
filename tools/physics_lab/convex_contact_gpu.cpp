// convex_contact_gpu.cpp — 丸めた凸の当たり(T-1503 の roundedpc)の GPU の費用の測り(T-1546。捨てる試作)。
// 入力: physics_lab --impact --fix roundedpc の 1 場面を CPU の手本で走らせ、手本が実際に当てた凸の組(外接球を通った組)を
//       ティックごとに記録する(convex_collision の SetConvexPairRecorder。結果は変えない)。
// 比べるもの: GPU(convex_contact_gpu.hlsl・float)と CPU(double)の当たりの有無・法線・一番深い離れ。
// 時間: (1) 一番組の多いティックの組を 1 回の発行で (2) 同じ組を並べて 1000〜64000 組にした時(タイムスタンプの中央値)。
// 使い方: convex_contact_gpu [--scenes 0,1,...(既定 0〜6)] [--repeat n(既定 21)] [--counts 1000,4000,...] [--warp]
// 浮動小数点で書く(ツール。エンジンの本番は整数。換算は T-1546 のチケット)。main の土台の共通部分に足さない。
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <format>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "convex_collision.h"
#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "impact_lab.h"

using namespace bicameral;
using namespace bicameral::lab;

namespace {

    // convex_contact_gpu.hlsl と同じ上限
    constexpr int MAX_VERTICES = 32;
    constexpr int MAX_FACES = 64;
    constexpr int MAX_EDGES = 96;
    constexpr int MAX_LOOP = 32;
    constexpr uint32_t NO_FACE = 0xffffffffu;
    constexpr int SCENE_COUNT = 7;
    constexpr int WARMUP_RUNS = 20;

    // --- GPU の並び(hlsl の構造体と同じ)---
    struct GpuHull {
        uint32_t vertexStart = 0;
        uint32_t vertexCount = 0;
        uint32_t faceStart = 0;
        uint32_t faceCount = 0;
        uint32_t edgeStart = 0;
        uint32_t edgeCount = 0;
        uint32_t pad0 = 0;
        uint32_t pad1 = 0;
        std::array<float, 3> center{};
        float rounding = 0;
    };

    struct GpuFace {
        std::array<float, 3> normal{};
        float offset = 0;
        uint32_t loopStart = 0;
        uint32_t loopCount = 0;
        uint32_t pad0 = 0;
        uint32_t pad1 = 0;
    };

    struct GpuPair {
        uint32_t hullA = 0;
        uint32_t hullB = 0;
        float margin = 0;
        float pad = 0;
        std::array<float, 4> positionA{};
        std::array<std::array<float, 4>, 3> rotationA{};
        std::array<float, 4> positionB{};
        std::array<std::array<float, 4>, 3> rotationB{};
    };

    struct GpuContact {
        std::array<float, 4> normalCount{};
        std::array<float, 4> deepest{};
        std::array<std::array<float, 4>, 4> pointA{};
        std::array<std::array<float, 4>, 4> pointB{};
    };

    static_assert(sizeof(GpuHull) == 48 && sizeof(GpuFace) == 32 && sizeof(GpuPair) == 144 &&
                  sizeof(GpuContact) == 160);

    // --- 記録 ---
    struct RecordedPair {
        GpuPair gpu;
        int tick = 0;
        int pointCount = 0;
        Vec3 normal;
        double separation = 0;
    };

    struct Recording {
        std::vector<std::array<float, 4>> vertices;
        std::vector<GpuFace> faces;
        std::vector<std::array<uint32_t, 4>> edges;
        std::vector<uint32_t> loops;
        std::vector<GpuHull> hulls;
        std::vector<RecordedPair> pairs;
        std::map<std::pair<const ConvexHull*, int>, uint32_t> hullIndex;
        int run = 0;  // ティックが戻ったら次の走り(凸のアドレスの使い回しを分ける)
        int lastTick = -1;
        int maxVertices = 0;
        int maxFaces = 0;
        int maxEdges = 0;
        int maxLoop = 0;
        int skipped = 0;  // 上限を超えて GPU に載せない組
    };

    std::array<float, 3> ToFloat(const Vec3& v) {
        return {(float)v.x, (float)v.y, (float)v.z};
    }

    std::optional<uint32_t> AddHull(Recording& recording, const ConvexHull& hull) {
        const auto key = std::pair{&hull, recording.run};
        if (const auto found = recording.hullIndex.find(key); found != recording.hullIndex.end())
            return found->second;

        recording.maxVertices = std::max(recording.maxVertices, (int)hull.vertices.size());
        recording.maxFaces = std::max(recording.maxFaces, (int)hull.faces.size());
        recording.maxEdges = std::max(recording.maxEdges, (int)hull.edges.size());
        for (const ConvexHull::Face& face : hull.faces)
            recording.maxLoop = std::max(recording.maxLoop, (int)face.loop.size());

        if ((int)hull.vertices.size() > MAX_VERTICES || (int)hull.faces.size() > MAX_FACES ||
            (int)hull.edges.size() > MAX_EDGES)
            return std::nullopt;

        GpuHull gpu{.vertexStart = (uint32_t)recording.vertices.size(),
                    .vertexCount = (uint32_t)hull.vertices.size(),
                    .faceStart = (uint32_t)recording.faces.size(),
                    .faceCount = (uint32_t)hull.faces.size(),
                    .edgeStart = (uint32_t)recording.edges.size(),
                    .edgeCount = (uint32_t)hull.edges.size(),
                    .center = ToFloat(hull.centroid),
                    .rounding = (float)hull.rounding};
        for (const Vec3& vertex : hull.vertices) {
            const auto v = ToFloat(vertex);
            recording.vertices.push_back({v[0], v[1], v[2], 0});
        }

        for (const ConvexHull::Face& face : hull.faces) {
            if ((int)face.loop.size() > MAX_LOOP)
                return std::nullopt;

            recording.faces.push_back({.normal = ToFloat(face.normal),
                                       .offset = (float)face.offset,
                                       .loopStart = (uint32_t)recording.loops.size(),
                                       .loopCount = (uint32_t)face.loop.size()});
            for (const int vertex : face.loop)
                recording.loops.push_back((uint32_t)vertex);
        }

        for (const ConvexHull::Edge& edge : hull.edges) {
            recording.edges.push_back({(uint32_t)edge.from, (uint32_t)edge.to, (uint32_t)edge.faceA,
                                       edge.faceB < 0 ? NO_FACE : (uint32_t)edge.faceB});
        }

        const uint32_t index = (uint32_t)recording.hulls.size();
        recording.hulls.push_back(gpu);
        recording.hullIndex[key] = index;
        return index;
    }

    std::array<std::array<float, 4>, 3> ToRows(const Mat3& rotation) {
        std::array<std::array<float, 4>, 3> rows{};
        for (int r = 0; r < 3; ++r)
            rows[(size_t)r] = {(float)rotation.row[(size_t)r].x, (float)rotation.row[(size_t)r].y,
                               (float)rotation.row[(size_t)r].z, 0};
        return rows;
    }

    void Record(Recording& recording, const ConvexPairQuery& query) {
        if (query.tick < recording.lastTick)
            ++recording.run;
        recording.lastTick = query.tick;

        const std::optional<uint32_t> a = AddHull(recording, *query.a);
        const std::optional<uint32_t> b = AddHull(recording, *query.b);
        if (!a || !b) {
            ++recording.skipped;
            return;
        }

        const auto positionA = ToFloat(query.positionA);
        const auto positionB = ToFloat(query.positionB);
        recording.pairs.push_back({.gpu = {.hullA = *a,
                                           .hullB = *b,
                                           .margin = (float)query.margin,
                                           .positionA = {positionA[0], positionA[1], positionA[2], 0},
                                           .rotationA = ToRows(query.rotationA),
                                           .positionB = {positionB[0], positionB[1], positionB[2], 0},
                                           .rotationB = ToRows(query.rotationB)},
                                   .tick = query.tick + recording.run * 100000,
                                   .pointCount = query.pointCount,
                                   .normal = query.normal,
                                   .separation = query.separation});
    }

    // --- 選び ---
    struct Options {
        int repeat = 21;
        gpu::AdapterKind adapter = gpu::AdapterKind::Hardware;
        std::vector<int> scenes = {0, 1, 2, 3, 4, 5, 6};
        std::vector<int> counts = {1000, 4000, 12000, 16000, 64000};
    };

    std::vector<int> ParseList(const std::string& list) {
        std::vector<int> values;
        size_t start = 0;
        while (start <= list.size()) {
            const size_t comma = list.find(',', start);
            const std::string item = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!item.empty())
                values.push_back(std::stoi(item));

            if (comma == std::string::npos)
                break;

            start = comma + 1;
        }

        return values;
    }

    Options ParseOptions(int argc, char** argv) {
        Options options;
        for (int i = 1; i < argc; ++i) {
            const std::string name = argv[i];
            if (name == "--repeat" && i + 1 < argc)
                options.repeat = std::stoi(argv[++i]);
            else if (name == "--scenes" && i + 1 < argc)
                options.scenes = ParseList(argv[++i]);
            else if (name == "--counts" && i + 1 < argc)
                options.counts = ParseList(argv[++i]);
            else if (name == "--warp")
                options.adapter = gpu::AdapterKind::Warp;
        }

        return options;
    }

    double Median(std::vector<double> values) {
        std::ranges::sort(values);
        return values.empty() ? 0 : values[values.size() / 2];
    }

    template <typename T>
    std::span<const std::byte> Bytes(const std::vector<T>& values) {
        return std::as_bytes(std::span(values));
    }

    // --- GPU ---
    class GpuConvexContact {
    public:
        bool Create(ID3D12Device5* device, gpu::ImmediateQueue* queue) {
            m_device = device;
            m_queue = queue;
            m_rootSignature = gpu::CreateRootSignature(device, {.uavCount = 7, .rootConstantCount = 2});
            if (!m_rootSignature)
                return false;

            const auto bytecode = gpu::LoadShader("convex_contact/CollidePass.cso");
            if (!bytecode) {
                std::printf("シェーダーを読めない: %s\n", bytecode.error().c_str());
                return false;
            }

            m_pipeline = gpu::CreateComputePipeline(device, m_rootSignature.Get(), *bytecode);
            const D3D12_QUERY_HEAP_DESC heapDesc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = 2};
            if (!m_pipeline || FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&m_queryHeap))))
                return false;

            m_timestampReadback = gpu::CreateBuffer(device, 2 * sizeof(uint64_t), gpu::BufferKind::Readback);
            uint64_t frequency = 0;
            if (FAILED(queue->Native()->GetTimestampFrequency(&frequency)))
                return false;

            m_ticksPerMs = (double)frequency / 1000.0;
            return m_timestampReadback != nullptr;
        }

        // 凸の表を載せる(場面ごとに 1 回)
        bool Upload(const Recording& recording) {
            m_tables.clear();
            const auto add = [&](std::span<const std::byte> bytes) {
                const uint64_t size = std::max<uint64_t>(bytes.size(), 16);
                ComPtr<ID3D12Resource> buffer = gpu::CreateBuffer(m_device, size, gpu::BufferKind::UnorderedAccess);
                if (!buffer || !CopyIn(buffer.Get(), bytes))
                    return false;

                m_tables.push_back(buffer);
                return true;
            };
            return add(Bytes(recording.vertices)) && add(Bytes(recording.faces)) && add(Bytes(recording.edges)) &&
                   add(Bytes(recording.loops)) && add(Bytes(recording.hulls));
        }

        // 組の表 pairs を count 組ぶん並べて(くり返して)1 回の発行で当てる。時間の中央値(ms)と最後の回の結果
        std::optional<double> Run(const std::vector<GpuPair>& pairs, int count, int repeat,
                                  std::vector<GpuContact>* contacts) {
            ComPtr<ID3D12Resource> pairBuffer = gpu::CreateBuffer(m_device, pairs.size() * sizeof(GpuPair),
                                                                  gpu::BufferKind::UnorderedAccess);
            ComPtr<ID3D12Resource> contactBuffer = gpu::CreateBuffer(m_device, (uint64_t)count * sizeof(GpuContact),
                                                                     gpu::BufferKind::UnorderedAccess);
            if (!pairBuffer || !contactBuffer || !CopyIn(pairBuffer.Get(), Bytes(pairs)))
                return std::nullopt;

            ComPtr<ID3D12Resource> readback;
            if (contacts != nullptr) {
                readback = gpu::CreateBuffer(m_device, (uint64_t)count * sizeof(GpuContact), gpu::BufferKind::Readback);
                if (!readback)
                    return std::nullopt;
            }

            // 温めは WARMUP_RUNS 回(GPU のクロックが上がるまで。1 回だと組の少ない時に 2〜10 倍に出た)
            std::vector<double> runs;
            for (int r = 0; r < repeat + WARMUP_RUNS; ++r) {
                ID3D12GraphicsCommandList10* list = m_queue->Begin();
                if (list == nullptr)
                    return std::nullopt;

                list->SetComputeRootSignature(m_rootSignature.Get());
                for (UINT i = 0; i < 5; ++i)
                    list->SetComputeRootUnorderedAccessView(i, m_tables[i]->GetGPUVirtualAddress());
                list->SetComputeRootUnorderedAccessView(5, pairBuffer->GetGPUVirtualAddress());
                list->SetComputeRootUnorderedAccessView(6, contactBuffer->GetGPUVirtualAddress());
                list->SetComputeRoot32BitConstant(7, (UINT)count, 0);
                list->SetComputeRoot32BitConstant(7, (UINT)pairs.size(), 1);
                list->SetPipelineState(m_pipeline.Get());
                list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
                list->Dispatch((UINT)count, 1, 1);
                list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
                list->ResolveQueryData(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, m_timestampReadback.Get(),
                                       0);
                if (r == repeat + WARMUP_RUNS - 1 && contacts != nullptr)
                    gpu::RecordCopyToReadback(list, contactBuffer.Get(), readback.Get());
                if (!m_queue->ExecuteAndWait())
                    return std::nullopt;

                std::array<uint64_t, 2> stamps{};
                if (!gpu::ReadBuffer(m_timestampReadback.Get(), std::as_writable_bytes(std::span(stamps))))
                    return std::nullopt;
                if (r >= WARMUP_RUNS)
                    runs.push_back((double)(stamps[1] - stamps[0]) / m_ticksPerMs);
            }

            if (contacts != nullptr) {
                contacts->resize((size_t)count);
                if (!gpu::ReadBuffer(readback.Get(), std::as_writable_bytes(std::span(*contacts))))
                    return std::nullopt;
            }

            return Median(runs);
        }

    private:
        bool CopyIn(ID3D12Resource* buffer, std::span<const std::byte> bytes) {
            if (bytes.empty())
                return true;

            ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(m_device, bytes);
            ID3D12GraphicsCommandList10* list = upload ? m_queue->Begin() : nullptr;
            if (list == nullptr)
                return false;

            list->CopyBufferRegion(buffer, 0, upload.Get(), 0, bytes.size());
            return m_queue->ExecuteAndWait();
        }

        ID3D12Device5* m_device = nullptr;
        gpu::ImmediateQueue* m_queue = nullptr;
        ComPtr<ID3D12RootSignature> m_rootSignature;
        ComPtr<ID3D12PipelineState> m_pipeline;
        ComPtr<ID3D12QueryHeap> m_queryHeap;
        ComPtr<ID3D12Resource> m_timestampReadback;
        std::vector<ComPtr<ID3D12Resource>> m_tables;
        double m_ticksPerMs = 1;
    };

    // --- GPU と CPU を比べる ---
    struct Agreement {
        int both = 0;             // 両方当たり
        int neither = 0;          // 両方当たり無し
        int onlyCpu = 0;          // CPU だけ当たり
        int onlyGpu = 0;          // GPU だけ当たり
        int normalOff = 0;        // 両方当たりで法線が 0.999 より離れる
        double maxDepthDiff = 0;  // 両方当たりで法線も合う組の、一番深い離れの差の最大(m)
    };

    Agreement Compare(const Recording& recording, const std::vector<GpuContact>& contacts) {
        Agreement agreement;
        for (size_t i = 0; i < recording.pairs.size(); ++i) {
            const RecordedPair& cpu = recording.pairs[i];
            const GpuContact& gpu = contacts[i];
            const bool cpuHit = cpu.pointCount > 0;
            const bool gpuHit = gpu.normalCount[3] > 0;
            if (cpuHit != gpuHit) {
                ++(cpuHit ? agreement.onlyCpu : agreement.onlyGpu);
                continue;
            }

            if (!cpuHit) {
                ++agreement.neither;
                continue;
            }

            ++agreement.both;
            const double along = cpu.normal.x * gpu.normalCount[0] + cpu.normal.y * gpu.normalCount[1] +
                                 cpu.normal.z * gpu.normalCount[2];
            if (along < 0.999) {
                ++agreement.normalOff;
                continue;
            }

            agreement.maxDepthDiff = std::max(agreement.maxDepthDiff, std::abs(cpu.separation - gpu.deepest[0]));
        }

        return agreement;
    }

    std::vector<GpuPair> PairsOf(const Recording& recording, int tick) {
        std::vector<GpuPair> pairs;
        for (const RecordedPair& pair : recording.pairs) {
            if (tick < 0 || pair.tick == tick)
                pairs.push_back(pair.gpu);
        }

        return pairs;
    }

    bool RunScene(GpuConvexContact& gpu, int scene, const Options& options) {
        // --- CPU の手本を 1 場面走らせて、当てた凸の組を記録する ---
        Recording recording;
        SetConvexPairRecorder([&](const ConvexPairQuery& query) { Record(recording, query); });
        std::string sceneText = std::to_string(scene);
        std::array<std::string, 6> texts = {"convex_contact_gpu", "--impact", "--fix",
                                            "roundedpc",          "--scene",  sceneText};
        std::array<char*, 6> arguments{};
        for (size_t i = 0; i < texts.size(); ++i)
            arguments[i] = texts[i].data();
        const int impactExit = RunImpactLab(std::span(arguments));
        SetConvexPairRecorder({});

        if (recording.pairs.empty()) {
            std::printf("場面 %d: 凸の組が無い(手本の終わり %d)\n", scene, impactExit);
            return true;
        }

        // --- ティックごとの組の数 ---
        std::map<int, int> perTick;
        for (const RecordedPair& pair : recording.pairs)
            ++perTick[pair.tick];

        int peakTick = perTick.begin()->first;
        for (const auto& [tick, count] : perTick) {
            if (count > perTick[peakTick])
                peakTick = tick;
        }

        const double meanPerTick = (double)recording.pairs.size() / (double)perTick.size();
        std::printf("場面 %d(手本の終わり %d): 凸 %zu・頂点 ≤ %d・面 ≤ %d・辺 ≤ %d・面の輪 ≤ %d・載せない組 %d\n",
                    scene, impactExit, recording.hulls.size(), recording.maxVertices, recording.maxFaces,
                    recording.maxEdges, recording.maxLoop, recording.skipped);
        std::printf("  組: 全部 %zu・ティック %zu・平均 %.1f 組/ティック・最多 %d 組(ティック %d)\n",
                    recording.pairs.size(), perTick.size(), meanPerTick, perTick[peakTick], peakTick % 100000);

        // --- 合っているか(全部の組を 1 回で)---
        if (!gpu.Upload(recording))
            return false;

        const std::vector<GpuPair> all = PairsOf(recording, -1);
        std::vector<GpuContact> contacts;
        if (!gpu.Run(all, (int)all.size(), 1, &contacts))
            return false;

        const Agreement agreement = Compare(recording, contacts);
        std::printf(
            "  CPU と比べ: 両方当たり %d・両方無し %d・CPU だけ %d・GPU だけ %d・法線が違う %d・深さの差の最大 %.3g "
            "mm\n",
            agreement.both, agreement.neither, agreement.onlyCpu, agreement.onlyGpu, agreement.normalOff,
            agreement.maxDepthDiff * 1000);

        // --- 時間: 一番組の多いティックそのまま・それを並べた数 ---
        const std::vector<GpuPair> peak = PairsOf(recording, peakTick);
        const std::optional<double> peakMs = gpu.Run(peak, (int)peak.size(), options.repeat, nullptr);
        if (!peakMs)
            return false;

        std::printf("  時間: 最多のティック %zu 組 %.4f ms\n", peak.size(), *peakMs);
        for (const int count : options.counts) {
            const std::optional<double> ms = gpu.Run(peak, count, options.repeat, nullptr);
            if (!ms)
                return false;

            std::printf("  時間: %d 組 %.4f ms(%.3f µs/組)\n", count, *ms, *ms * 1000 / count);
        }

        return true;
    }

    int Run(int argc, char** argv) {
        const Options options = ParseOptions(argc, argv);
        auto device = gpu::Device::Create(options.adapter);
        if (!device) {
            std::printf("デバイスを作れない: %s\n", device.error().c_str());
            return 1;
        }

        auto queue = gpu::ImmediateQueue::Create(device->Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE);
        if (!queue)
            return 1;

        GpuConvexContact gpu;
        if (!gpu.Create(device->Get(), &*queue)) {
            std::printf("パイプラインを作れない\n");
            return 1;
        }

        for (const int scene : options.scenes) {
            if (scene < 0 || scene >= SCENE_COUNT)
                continue;

            if (!RunScene(gpu, scene, options)) {
                std::printf("場面 %d の GPU の走りに失敗\n", scene);
                return 1;
            }
        }

        std::printf("done\n");
        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(argc, argv);
    SingletonFinalizer::Finalize();
    return exitCode;
}
