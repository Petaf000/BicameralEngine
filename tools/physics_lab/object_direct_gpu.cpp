// object_direct_gpu.cpp — 物の列 O-2c(T-1425)の試作: 物の中のつなぎ目の直接の解き(整数の LDLᵀ)を GPU の Compute で
// 1 物 = 1 スレッドグループで走らせ、時間と精度を測る。
// 入力: physics_lab の梁(両端ピンの柔らかい石・塊 16 / 32 / 64 / 256、ほかに木・片持ち)を 30 刻み走らせた次の刻みの物の連立
//       (beam_lab の CaptureBeamObject。左辺・右辺・double の解)。
// 比べるもの: ① GPU と CPU の手本(object_fixed.cpp)の語がビット単位で同じか(全部の物・2 回走らせて同じか)
//            ② 整数の解と double の解の差(並進・回りごとに、一番大きい成分に対する比)
// 時間: 分解 1 回・代入 1 回のタイムスタンプの中央値。物 1 / 100 / 1000 個を 1 回の発行で並べる。
// 使い方: object_direct_gpu [--repeat n(既定 21)] [--warp] [--blocks a,b,...] [--variants v2,lanes64,...] [--levels-only]
//         [--timed-only](形は CMakeLists の OBJECT_DIRECT_VARIANTS。T-1437)
//         T-1444: --mixed [--count n] [--min-blocks a] [--max-blocks b] [--tree-shapes k] [--extra 塊 個数]
//         [--orders sorted,shuffled,ascending] = 塊 a〜b の列と木を半分ずつ混ぜた物 n 個を 1 回の発行で(物ごとに段取りが違う)
//         T-1492: --mixed に --tick-iterations n を付けると、1 ティックの物の解きを 2 つの形で並べて測る(ADR-0586):
//         (A) 反復ごとに 分解 + 代入 / (B2) 分解 1 回 + 反復ごとに代入。左辺の組み立て・接触の項は入らない(同じ語の上で
//         分解をくり返すので値は意味を持たない。時間だけ見る)
// 捨てる試作(main の土台の共通部分に足さない)。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "beam_lab.h"
#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "object_fixed.h"

using namespace bicameral;
using namespace bicameral::lab;

namespace {

    constexpr std::array<int, 4> INSTANCE_COUNTS = {1, 100, 300, 1000};
    constexpr size_t SCHEDULE_CAPACITY = 7680;  // object_direct_gpu.hlsl と同じ

    struct MixedOptions {
        int count = 1000;
        int minBlocks = 2;
        int maxBlocks = 64;
        int treeShapes = 0;   // 0 = 木は全部違う形 / k = k 種類の形から選ぶ
        int extraBlocks = 0;  // 長い物(列)を足す: 塊の数と個数
        int extraCount = 0;
        std::vector<std::string> orders = {"sorted", "shuffled"};
    };

    struct Options {
        int repeat = 21;
        gpu::AdapterKind adapter = gpu::AdapterKind::Hardware;
        std::vector<int> blocks = {16, 32, 64, 256};
        std::vector<std::string> variants = {"v2"};
        bool levelsOnly = false;
        bool timedOnly = false;
        bool mixed = false;      // 大きさの違う物を並べる(T-1444)
        int tickIterations = 0;  // 0 より大きければ 1 ティックの (A)・(B2) の時間も測る(T-1492)
        MixedOptions mixedOptions;
    };

    std::vector<std::string> SplitList(const std::string& list) {
        std::vector<std::string> items;
        size_t start = 0;
        while (start <= list.size()) {
            const size_t comma = list.find(',', start);
            items.push_back(list.substr(start, comma - start));
            if (comma == std::string::npos)
                break;
            start = comma + 1;
        }
        return items;
    }

    Options ParseOptions(int argc, char** argv) {
        Options options;
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--repeat" && i + 1 < argc)
                options.repeat = std::max(1, std::atoi(argv[++i]));
            else if (arg == "--warp")
                options.adapter = gpu::AdapterKind::Warp;
            else if (arg == "--blocks" && i + 1 < argc) {
                options.blocks.clear();
                for (const std::string& item : SplitList(argv[++i]))
                    options.blocks.push_back(std::atoi(item.c_str()));
            } else if (arg == "--variants" && i + 1 < argc)
                options.variants = SplitList(argv[++i]);
            else if (arg == "--levels-only")
                options.levelsOnly = true;
            else if (arg == "--timed-only")
                options.timedOnly = true;
            else if (arg == "--mixed")
                options.mixed = true;
            else if (arg == "--tick-iterations" && i + 1 < argc)
                options.tickIterations = std::max(0, std::atoi(argv[++i]));
            else if (arg == "--count" && i + 1 < argc)
                options.mixedOptions.count = std::atoi(argv[++i]);
            else if (arg == "--min-blocks" && i + 1 < argc)
                options.mixedOptions.minBlocks = std::atoi(argv[++i]);
            else if (arg == "--max-blocks" && i + 1 < argc)
                options.mixedOptions.maxBlocks = std::atoi(argv[++i]);
            else if (arg == "--tree-shapes" && i + 1 < argc)
                options.mixedOptions.treeShapes = std::atoi(argv[++i]);
            else if (arg == "--extra" && i + 2 < argc) {
                options.mixedOptions.extraBlocks = std::atoi(argv[++i]);
                options.mixedOptions.extraCount = std::atoi(argv[++i]);
            } else if (arg == "--orders" && i + 1 < argc)
                options.mixedOptions.orders = SplitList(argv[++i]);
        }
        return options;
    }

    double Median(std::vector<double> values) {
        std::ranges::sort(values);
        return values[values.size() / 2];
    }

    template <typename T>
    std::span<const std::byte> Bytes(const std::vector<T>& values) {
        return std::as_bytes(std::span(values));
    }

    // 整数の解と double の解の差(並進 0〜2・回り 3〜5 ごとに、一番大きい成分に対する比)
    struct Error {
        double linear = 0;
        double angular = 0;
    };

    Error Compare(const std::vector<Vec6>& fixed, const std::vector<Vec6>& reference) {
        double largest[2] = {0, 0};
        double difference[2] = {0, 0};
        for (size_t k = 0; k < reference.size(); ++k) {
            for (int r = 0; r < 6; ++r) {
                largest[r / 3] = std::max(largest[r / 3], std::abs(reference[k][r]));
                difference[r / 3] = std::max(difference[r / 3], std::abs(fixed[k][r] - reference[k][r]));
            }
        }
        return {.linear = largest[0] > 0 ? difference[0] / largest[0] : 0,
                .angular = largest[1] > 0 ? difference[1] / largest[1] : 0};
    }

    // 1 回の発行で並べる物(T-1444)。objects は物ごとに 4 語: 段取りの始まり・語の始まり・分解と代入のグループの段の数
    struct Batch {
        std::vector<uint32_t> schedule;
        std::vector<uint32_t> objects;
        std::vector<int64_t> words;
        int count = 0;
        bool replicate = false;  // words は物 1 個ぶんで、count 個に写す
    };

    // 形の名前から 1 グループに詰める物の数(packN x T = T / N。ほかは 1。CMakeLists の OBJECT_DIRECT_DEFINES_* と同じ)
    int ObjectsPerGroup(const std::string& variant) {
        if (!variant.starts_with("pack"))
            return 1;

        const size_t x = variant.find('x');
        const int lanes = std::atoi(variant.substr(4, x - 4).c_str());
        const int threads = std::atoi(variant.substr(x + 1).c_str());
        return std::max(1, threads / std::max(1, lanes));
    }

    struct GpuTimes {
        double factorMs = 0;
        double solveMs = 0;
        double factorMinMs = 0;
        double solveMinMs = 0;
        double fusedMs = 0;  // T-1522: (B2) の右辺の組み立てと代入を 1 パスにした 1 ティック
        double fusedMinMs = 0;
    };

    class GpuObjectSolver {
    public:
        bool Create(ID3D12Device5* device, gpu::ImmediateQueue* queue, const std::string& variant) {
            m_device = device;
            m_queue = queue;
            m_rootSignature = gpu::CreateRootSignature(device, {.uavCount = 3, .rootConstantCount = 2});
            if (!m_rootSignature)
                return false;

            // 「分解の形/代入の形」と書けば、2 つのパスを別の形で走らせる(T-1437)
            const size_t slash = variant.find('/');
            const std::string factorVariant = variant.substr(0, slash);
            const std::string solveVariant = slash == std::string::npos ? variant : variant.substr(slash + 1);
            // 0 分解・1 代入・2 右辺 + 代入・3 右辺・4 左辺(後ろ 3 つは T-1522 の 1 ティックの測り。代入の形で走らせる)
            for (const char* entry : {"FactorPass", "SolvePass", "SolveFusedPass", "RhsPass", "LhsPass"}) {
                const std::string& entryVariant = std::string(entry) == "FactorPass" ? factorVariant : solveVariant;
                m_objectsPerGroup.push_back(ObjectsPerGroup(entryVariant));
                const auto bytecode = gpu::LoadShader(std::string("object_direct/") + entry + "_" + entryVariant +
                                                      ".cso");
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

            const D3D12_QUERY_HEAP_DESC heapDesc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = 4};
            if (FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&m_queryHeap))))
                return false;

            m_timestampReadback = gpu::CreateBuffer(device, 4 * sizeof(uint64_t), gpu::BufferKind::Readback);
            uint64_t frequency = 0;
            if (FAILED(queue->Native()->GetTimestampFrequency(&frequency)))
                return false;
            m_ticksPerMs = static_cast<double>(frequency) / 1000.0;
            return m_timestampReadback != nullptr;
        }

        // 物を並べて走らせる(batch の物の表・段取り・語。T-1444 で物ごとに段取りが違ってよい形にした)。最後の回の語を all に読み戻す
        // tickIterations > 0 なら、分解・代入の代わりに 1 ティックの (A)・(B2) を測り、factorMs = (A)・solveMs = (B2) に入れる(T-1492)
        std::optional<GpuTimes> Run(const Batch& batch, int repeat, std::vector<int64_t>& all, int tickIterations = 0) {
            const uint64_t uploadBytes = batch.words.size() * sizeof(int64_t);
            const uint64_t totalBytes = batch.replicate ? uploadBytes * batch.count : uploadBytes;
            ComPtr<ID3D12Resource> work = gpu::CreateBuffer(m_device, totalBytes, gpu::BufferKind::UnorderedAccess);
            ComPtr<ID3D12Resource> scheduleBuffer = gpu::CreateBuffer(m_device, batch.schedule.size() * 4,
                                                                      gpu::BufferKind::UnorderedAccess);
            ComPtr<ID3D12Resource> objectBuffer = gpu::CreateBuffer(m_device, batch.objects.size() * 4,
                                                                    gpu::BufferKind::UnorderedAccess);
            ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(m_device, Bytes(batch.words));
            ComPtr<ID3D12Resource> scheduleUpload = gpu::CreateFilledUpload(m_device, Bytes(batch.schedule));
            ComPtr<ID3D12Resource> objectUpload = gpu::CreateFilledUpload(m_device, Bytes(batch.objects));
            ComPtr<ID3D12Resource> readback = gpu::CreateBuffer(m_device, totalBytes, gpu::BufferKind::Readback);
            if (!work || !scheduleBuffer || !objectBuffer || !upload || !scheduleUpload || !objectUpload || !readback)
                return std::nullopt;

            {
                ID3D12GraphicsCommandList10* list = m_queue->Begin();
                if (list == nullptr)
                    return std::nullopt;
                const int copies = batch.replicate ? batch.count : 1;
                for (int i = 0; i < copies; ++i)
                    list->CopyBufferRegion(work.Get(), uploadBytes * i, upload.Get(), 0, uploadBytes);
                list->CopyBufferRegion(scheduleBuffer.Get(), 0, scheduleUpload.Get(), 0, batch.schedule.size() * 4);
                list->CopyBufferRegion(objectBuffer.Get(), 0, objectUpload.Get(), 0, batch.objects.size() * 4);
                if (!m_queue->ExecuteAndWait())
                    return std::nullopt;
            }

            // グループの数(1 グループに詰める物の数は形で違う)
            const auto groupsFor = [&](int pipeline) {
                return static_cast<UINT>((batch.count + m_objectsPerGroup[pipeline] - 1) / m_objectsPerGroup[pipeline]);
            };
            std::vector<double> factorRuns;
            std::vector<double> solveRuns;
            std::vector<double> fusedRuns;
            for (int r = 0; r <= repeat; ++r) {  // 1 回目は温め(数に入れない)
                const bool lastRun = r == repeat;
                ID3D12GraphicsCommandList10* list = m_queue->Begin();
                if (list == nullptr)
                    return std::nullopt;

                list->SetComputeRootSignature(m_rootSignature.Get());
                list->SetComputeRootUnorderedAccessView(0, work->GetGPUVirtualAddress());
                list->SetComputeRootUnorderedAccessView(1, scheduleBuffer->GetGPUVirtualAddress());
                list->SetComputeRootUnorderedAccessView(2, objectBuffer->GetGPUVirtualAddress());
                list->SetComputeRoot32BitConstant(3, static_cast<UINT>(batch.schedule.size()), 0);
                list->SetComputeRoot32BitConstant(3, static_cast<UINT>(batch.count), 1);
                const D3D12_RESOURCE_BARRIER uavBarrier{.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
                                                        .UAV = {.pResource = nullptr}};
                const auto pass = [&](int pipeline) {
                    list->SetPipelineState(m_pipelines[pipeline].Get());
                    list->Dispatch(groupsFor(pipeline), 1, 1);
                    list->ResourceBarrier(1, &uavBarrier);
                };
                list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
                if (tickIterations > 0) {
                    // --- (A) 反復ごとに 左辺の組み立て + 分解 + 右辺の組み立て + 代入(T-1522 で組み立てを足した)---
                    for (int iteration = 0; iteration < tickIterations; ++iteration) {
                        pass(4);
                        pass(0);
                        pass(3);
                        pass(1);
                    }

                    list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);

                    // --- (B2) 左辺の組み立て + 分解 1 回 + 反復ごとに右辺の組み立て + 代入 ---
                    pass(4);
                    pass(0);
                    for (int iteration = 0; iteration < tickIterations; ++iteration) {
                        pass(3);
                        pass(1);
                    }

                    list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2);

                    // --- (B2) の右辺と代入を 1 パスに(T-1522 の案 2)---
                    pass(4);
                    pass(0);
                    for (int iteration = 0; iteration < tickIterations; ++iteration)
                        pass(2);
                } else {
                    pass(0);
                    list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
                    pass(1);
                    list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2);
                }

                list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 3);
                list->ResolveQueryData(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 4, m_timestampReadback.Get(),
                                       0);
                if (lastRun)
                    gpu::RecordCopyToReadback(list, work.Get(), readback.Get());
                if (!m_queue->ExecuteAndWait())
                    return std::nullopt;

                std::vector<uint64_t> stamps(4);
                if (!gpu::ReadBuffer(m_timestampReadback.Get(), std::as_writable_bytes(std::span(stamps))))
                    return std::nullopt;
                if (r == 0)
                    continue;
                factorRuns.push_back(static_cast<double>(stamps[1] - stamps[0]) / m_ticksPerMs);
                solveRuns.push_back(static_cast<double>(stamps[2] - stamps[1]) / m_ticksPerMs);
                fusedRuns.push_back(static_cast<double>(stamps[3] - stamps[2]) / m_ticksPerMs);
            }

            all.resize(totalBytes / sizeof(int64_t));
            if (!gpu::ReadBuffer(readback.Get(), std::as_writable_bytes(std::span(all))))
                return std::nullopt;

            return GpuTimes{.factorMs = Median(factorRuns),
                            .solveMs = Median(solveRuns),
                            .factorMinMs = *std::ranges::min_element(factorRuns),
                            .solveMinMs = *std::ranges::min_element(solveRuns),
                            .fusedMs = Median(fusedRuns),
                            .fusedMinMs = *std::ranges::min_element(fusedRuns)};
        }

        // 同じ連立の写しを count 個(全部同じ段取り)。first = 1 個目の物の語・allSame = 全部の物が同じ語か
        std::optional<GpuTimes> RunUniform(const ObjectPlan& plan, const std::vector<int64_t>& words, int count,
                                           int repeat, std::vector<int64_t>& first) {
            Batch batch{.schedule = plan.Schedule(), .words = words, .count = count, .replicate = true};
            for (int i = 0; i < count; ++i) {
                const uint32_t offset = static_cast<uint32_t>(words.size() * i);
                const uint32_t levels = static_cast<uint32_t>(plan.levelCount);
                batch.objects.insert(batch.objects.end(), {0u, offset, levels, levels});
            }

            std::vector<int64_t> all;
            const std::optional<GpuTimes> times = Run(batch, repeat, all);
            if (!times)
                return std::nullopt;

            first.assign(all.begin(), all.begin() + (ptrdiff_t)words.size());
            m_allSame = true;
            for (int i = 1; i < count && m_allSame; ++i)
                m_allSame = std::memcmp(all.data() + words.size() * i, all.data(), words.size() * sizeof(int64_t)) == 0;

            return times;
        }

        [[nodiscard]] bool AllSame() const { return m_allSame; }
        [[nodiscard]] int ObjectsPerGroupOf(int pipeline) const { return m_objectsPerGroup[pipeline]; }

    private:
        ID3D12Device5* m_device = nullptr;
        gpu::ImmediateQueue* m_queue = nullptr;
        ComPtr<ID3D12RootSignature> m_rootSignature;
        std::vector<ComPtr<ID3D12PipelineState>> m_pipelines;
        std::vector<int> m_objectsPerGroup;  // 分解・代入
        ComPtr<ID3D12QueryHeap> m_queryHeap;
        ComPtr<ID3D12Resource> m_timestampReadback;
        double m_ticksPerMs = 0;
        bool m_allSame = true;
    };

    struct Case {
        const char* name;
        bool stiff;
        bool cantilever;
        int blocks;
        bool timed;  // 物 1 / 100 / 1000 個の時間も測る
    };

    std::vector<std::pair<int, int>> Edges(const ObjectMatrix& matrix) {
        std::vector<std::pair<int, int>> edges;
        for (const auto& entry : matrix.offDiagonal)
            edges.emplace_back(entry.row, entry.column);
        return edges;
    }

    int PivotBits(const ObjectPlan& plan, const int64_t* words) {
        int bits = 0;
        for (int k = 0; k < plan.n; ++k)
            bits = std::max(bits, MaxBits(words + plan.OffsetD() + (size_t)k * 12, 6));
        return bits;
    }

    bool RunCase(GpuObjectSolver& solver, const Case& scene, const Options& options, const std::string& variant) {
        const int repeat = options.repeat;
        ObjectCapture capture;
        if (!CaptureBeamObject(scene.stiff, scene.cantilever, scene.blocks, 30, capture)) {
            std::printf("%s: 連立を写し取れない\n", scene.name);
            return false;
        }

        const std::vector<std::pair<int, int>> edges = Edges(capture.matrix);
        for (const ObjectOrder order : {ObjectOrder::Sequential, ObjectOrder::Levels}) {
            if (options.levelsOnly && order == ObjectOrder::Sequential)
                continue;

            const char* orderName = order == ObjectOrder::Sequential ? "逐次" : "段";
            const ObjectPlan plan = BuildObjectPlan(capture.matrix.n, edges, order);
            FixedObject fixed;
            LoadFixedMatrix(plan, capture.matrix, fixed);
            LoadFixedRhs(plan, capture.rhs, fixed);
            const std::vector<int64_t> input = fixed.words;

            // CPU の手本
            FixedObject reference = fixed;
            const auto started = std::chrono::steady_clock::now();
            FactorFixed(plan, reference.words.data());
            const auto factored = std::chrono::steady_clock::now();
            SolveFixed(plan, reference.words.data());
            const auto solved = std::chrono::steady_clock::now();
            const double cpuFactorUs = std::chrono::duration<double, std::micro>(factored - started).count();
            const double cpuSolveUs = std::chrono::duration<double, std::micro>(solved - factored).count();
            const Error error = Compare(ReadFixedSolution(plan, reference), capture.solution);
            const int64_t* w = reference.words.data();
            std::printf(
                "%s 塊 %d %s: 段 %d・ブロック %d(埋まり %d)・寄与 %zu・1 物 %.1f KB / 整数と double の解の差 並進 "
                "%.2e・回り "
                "%.2e / 語のビット数 A %d・L %d・W %d・D %d・Z %d・X %d / CPU の手本 分解 %.0f µs・代入 %.0f µs\n",
                scene.name, scene.blocks, orderName, plan.levelCount, plan.blockCount, plan.fillBlocks,
                plan.contributions.size(), plan.Words() * 8 / 1024.0, error.linear, error.angular,
                MaxBits(w, plan.OffsetL()), MaxBits(w + plan.OffsetL(), plan.OffsetW() - plan.OffsetL()),
                MaxBits(w + plan.OffsetW(), plan.OffsetD() - plan.OffsetW()), PivotBits(plan, w),
                MaxBits(w + plan.OffsetZ(), (size_t)plan.n * 6), MaxBits(w + plan.OffsetX(), (size_t)plan.n * 6),
                cpuFactorUs, cpuSolveUs);

            if (plan.Schedule().size() > SCHEDULE_CAPACITY) {
                std::printf("  段取り %zu 語が groupshared(%zu 語)に入らないので GPU は走らせない\n",
                            plan.Schedule().size(), SCHEDULE_CAPACITY);
                continue;
            }

            for (const int count : INSTANCE_COUNTS) {
                if (!scene.timed && count > 1)
                    break;

                std::vector<int64_t> firstRun;
                const std::optional<GpuTimes> times = solver.RunUniform(plan, input, count, repeat, firstRun);
                if (!times) {
                    std::printf("GPU で走らせられない\n");
                    return false;
                }
                const bool allSame = solver.AllSame();
                std::vector<int64_t> secondRun;
                if (!solver.RunUniform(plan, input, 1, 1, secondRun)) {
                    std::printf("GPU で走らせられない\n");
                    return false;
                }
                const bool sameAsCpu = firstRun == reference.words;
                const bool sameTwice = firstRun == secondRun;
                size_t mismatched = 0;
                for (size_t i = 0; i < firstRun.size(); ++i)
                    mismatched += firstRun[i] != reference.words[i] ? 1 : 0;

                std::printf(
                    "  GPU[%s] %s 塊 %d %s・物 %4d 個: 分解 %.4f ms(最小 %.4f)・代入 %.4f ms(最小 %.4f)/ 1 刻み(分解 + "
                    "代入 1)%.4f "
                    "ms・(分解 + 代入 2)%.4f ms / CPU とビット単位で同じ %s(違う語 %zu)・2 回同じ %s・全部の物が同じ "
                    "%s\n",
                    variant.c_str(), scene.name, scene.blocks, orderName, count, times->factorMs, times->factorMinMs,
                    times->solveMs, times->solveMinMs, times->factorMs + times->solveMs,
                    times->factorMs + 2 * times->solveMs, sameAsCpu ? "はい" : "いいえ", mismatched,
                    sameTwice ? "はい" : "いいえ", allSame ? "はい" : "いいえ");
            }
        }
        return true;
    }

    // --- 大きさの違う物を 1 回の発行で並べる(T-1444)---
    // 物ごとに段取り(塊の数・つながり方)が違う。段取りは同じ中身なら 1 つにまとめて、物の表から始まりを引く。
    // 並べ方: sorted = 段の数・塊の数の多い順(1 グループに詰める物の段の数が揃い、重い物が先に走る)/ ascending = 少ない順 /
    //         shuffled = 作った順(混ざったまま)
    struct MixedObject {
        int blocks = 0;
        bool tree = false;
        std::shared_ptr<const ObjectPlan> plan;
        std::shared_ptr<const FixedObject> input;           // 整数の連立(右辺まで)
        std::shared_ptr<const FixedObject> reference;       // CPU の手本の分解と代入の後
        std::shared_ptr<const std::vector<Vec6>> solution;  // double の解(呼ぶ側の並び)
    };

    // 同じ形(列の塊の数と支え・木の種)は 1 度だけ写し取って、手本まで作る
    class MixedCatalog {
    public:
        std::optional<MixedObject> Chain(int blocks, bool cantilever) {
            return Make(
                std::format("chain {} {}", blocks, cantilever ? 1 : 0), blocks, false,
                [&](ObjectCapture& capture) { return CaptureBeamObject(false, cantilever, blocks, 30, capture); });
        }

        std::optional<MixedObject> Tree(int blocks, uint32_t seed) {
            return Make(std::format("tree {} {}", blocks, seed), blocks, true,
                        [&](ObjectCapture& capture) { return CaptureTreeObject(blocks, seed, 30, capture); });
        }

    private:
        template <typename Capture>
        std::optional<MixedObject> Make(const std::string& key, int blocks, bool tree, Capture&& capture) {
            if (const auto found = m_made.find(key); found != m_made.end())
                return found->second;

            ObjectCapture captured;
            if (!capture(captured) || captured.matrix.n != blocks) {
                std::printf("%s: 連立を写し取れない(塊 %d)\n", key.c_str(), captured.matrix.n);
                return std::nullopt;
            }

            auto plan = std::make_shared<ObjectPlan>(
                BuildObjectPlan(captured.matrix.n, Edges(captured.matrix), ObjectOrder::Levels));
            auto input = std::make_shared<FixedObject>();
            LoadFixedMatrix(*plan, captured.matrix, *input);
            LoadFixedRhs(*plan, captured.rhs, *input);
            auto reference = std::make_shared<FixedObject>(*input);
            FactorFixed(*plan, reference->words.data());
            SolveFixed(*plan, reference->words.data());
            MixedObject made{.blocks = blocks,
                             .tree = tree,
                             .plan = plan,
                             .input = input,
                             .reference = reference,
                             .solution = std::make_shared<std::vector<Vec6>>(captured.solution)};
            m_made.emplace(key, made);
            return made;
        }

        std::map<std::string, MixedObject> m_made;
    };

    std::optional<std::vector<MixedObject>> MakeMixedObjects(const MixedOptions& options) {
        MixedCatalog catalog;
        std::mt19937 random(1444);
        std::uniform_int_distribution<int> blockCount(options.minBlocks, options.maxBlocks);
        std::vector<std::pair<int, uint32_t>> treeShapes;
        for (int s = 0; s < options.treeShapes; ++s)
            treeShapes.emplace_back(blockCount(random), (uint32_t)s);

        std::vector<MixedObject> objects;
        for (int i = 0; i < options.count; ++i) {
            const bool tree = i % 2 == 1;
            std::optional<MixedObject> made;
            if (!tree)
                made = catalog.Chain(blockCount(random), random() % 2 == 1);
            else if (options.treeShapes > 0) {
                const auto& [shapeBlocks, shapeSeed] = treeShapes[random() % treeShapes.size()];
                made = catalog.Tree(shapeBlocks, shapeSeed);
            } else
                made = catalog.Tree(blockCount(random), (uint32_t)(1000 + i));

            if (!made)
                return std::nullopt;
            objects.push_back(*made);
        }

        for (int i = 0; i < options.extraCount; ++i) {
            const std::optional<MixedObject> made = catalog.Chain(options.extraBlocks, false);
            if (!made)
                return std::nullopt;
            objects.push_back(*made);
        }

        return objects;
    }

    // 並べた順に、物の表・段取り(同じ中身は 1 つ)・語を作る
    Batch MakeMixedBatch(const std::vector<MixedObject>& objects, const GpuObjectSolver& solver,
                         std::vector<size_t>& wordOffsets, int& distinctSchedules) {
        Batch batch{.count = (int)objects.size()};
        std::map<std::vector<uint32_t>, uint32_t> scheduleOffsets;
        wordOffsets.clear();
        for (const MixedObject& object : objects) {
            const std::vector<uint32_t> schedule = object.plan->Schedule();
            auto [found, added] = scheduleOffsets.emplace(schedule, (uint32_t)batch.schedule.size());
            if (added)
                batch.schedule.insert(batch.schedule.end(), schedule.begin(), schedule.end());

            wordOffsets.push_back(batch.words.size());
            batch.objects.insert(batch.objects.end(),
                                 {found->second, (uint32_t)batch.words.size(), (uint32_t)object.plan->levelCount, 0u});
            batch.words.insert(batch.words.end(), object.input->words.begin(), object.input->words.end());
        }

        // グループの段の数(分解・代入で詰める物の数が違う)= 同じグループの物の段の数の最大
        for (int pipeline = 0; pipeline < 2; ++pipeline) {
            const int perGroup = solver.ObjectsPerGroupOf(pipeline);
            for (size_t begin = 0; begin < objects.size(); begin += perGroup) {
                const size_t end = std::min(objects.size(), begin + perGroup);
                uint32_t levels = 0;
                for (size_t i = begin; i < end; ++i)
                    levels = std::max(levels, (uint32_t)objects[i].plan->levelCount);

                for (size_t i = begin; i < end; ++i)
                    batch.objects[i * 4 + 2 + pipeline] = levels;
            }
        }

        distinctSchedules = (int)scheduleOffsets.size();
        return batch;
    }

    void SortObjects(std::vector<MixedObject>& objects, const std::string& order) {
        if (order == "shuffled")
            return;

        const bool descending = order == "sorted";
        std::ranges::stable_sort(objects, [&](const MixedObject& a, const MixedObject& b) {
            const auto keyA = std::make_pair(a.plan->levelCount, a.blocks);
            const auto keyB = std::make_pair(b.plan->levelCount, b.blocks);
            return descending ? keyA > keyB : keyA < keyB;
        });
    }

    bool RunMixed(GpuObjectSolver& solver, const MixedOptions& mixed, const Options& options,
                  const std::string& variant) {
        const auto made = MakeMixedObjects(mixed);
        if (!made)
            return false;

        // 温め: GPU の時計が上がるまで(最初の形は 1 回の温めでは 10 倍以上遅く出た)
        {
            std::vector<size_t> unusedOffsets;
            int unusedCount = 0;
            std::vector<int64_t> unused;
            if (!solver.Run(MakeMixedBatch(*made, solver, unusedOffsets, unusedCount), 40, unused))
                return false;
        }

        for (const std::string& order : mixed.orders) {
            std::vector<MixedObject> objects = *made;
            SortObjects(objects, order);
            std::vector<size_t> wordOffsets;
            int distinctSchedules = 0;
            const Batch batch = MakeMixedBatch(objects, solver, wordOffsets, distinctSchedules);
            std::vector<int64_t> firstRun;
            const std::optional<GpuTimes> times = solver.Run(batch, options.repeat, firstRun);
            std::vector<int64_t> secondRun;
            if (!times || !solver.Run(batch, 1, secondRun)) {
                std::printf("GPU で走らせられない\n");
                return false;
            }

            // CPU の手本と比べる(ビット単位と、double の解との差)
            int sameAsCpu = 0;
            int totalBlocks = 0;
            int trees = 0;
            int largestLevels = 0;
            Error worst;
            for (size_t i = 0; i < objects.size(); ++i) {
                const MixedObject& object = objects[i];
                const std::span<const int64_t> words(firstRun.data() + wordOffsets[i], object.input->words.size());
                sameAsCpu += std::ranges::equal(words, object.reference->words) ? 1 : 0;
                totalBlocks += object.blocks;
                trees += object.tree ? 1 : 0;
                largestLevels = std::max(largestLevels, object.plan->levelCount);
                FixedObject result = *object.input;
                result.words.assign(words.begin(), words.end());
                const Error error = Compare(ReadFixedSolution(*object.plan, result), *object.solution);
                worst.linear = std::max(worst.linear, error.linear);
                worst.angular = std::max(worst.angular, error.angular);
            }

            std::printf(
                "  GPU[%s] 混ぜた物 %zu 個(塊 %d〜%d・長い物 %d × %d・列 %zu・木 %d・木の形 %s・塊の合計 %d・段取り %d "
                "種・"
                "段の最大 %d・語 %.1f MB)並べ方 %s: 分解 %.4f ms(最小 %.4f)・代入 %.4f ms(最小 %.4f)/ 1 刻み %.4f ms / "
                "CPU とビット単位で同じ物 %d / %zu・2 回同じ %s・double の解との差の最大 並進 %.2e・回り %.2e\n",
                variant.c_str(), objects.size(), mixed.minBlocks, mixed.maxBlocks, mixed.extraCount, mixed.extraBlocks,
                objects.size() - trees, trees,
                mixed.treeShapes > 0 ? std::format("{} 種", mixed.treeShapes).c_str() : "全部違う", totalBlocks,
                distinctSchedules, largestLevels, batch.words.size() * 8 / 1048576.0, order.c_str(), times->factorMs,
                times->factorMinMs, times->solveMs, times->solveMinMs, times->factorMs + times->solveMs, sameAsCpu,
                objects.size(), firstRun == secondRun ? "はい" : "いいえ", worst.linear, worst.angular);

            // --- 1 ティックの (A)・(B2)(T-1492・ADR-0586)---
            if (options.tickIterations > 0) {
                std::vector<int64_t> unused;
                const std::optional<GpuTimes> tick = solver.Run(batch, options.repeat, unused, options.tickIterations);
                if (!tick)
                    return false;

                std::printf(
                    "  1 ティック(反復 %d・物 %zu 個・塊 %d・組み立てを含む): (A) 毎反復の分解 %.4f ms(最小 %.4f)/ "
                    "(B2) "
                    "分解 1 回 %.4f ms(最小 %.4f)/ (B2) 右辺 + 代入を 1 パス %.4f ms(最小 %.4f)/ A÷B2 %.2f\n",
                    options.tickIterations, objects.size(), totalBlocks, tick->factorMs, tick->factorMinMs,
                    tick->solveMs, tick->solveMinMs, tick->fusedMs, tick->fusedMinMs,
                    tick->factorMs / std::max(tick->solveMs, 1e-9));
            }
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

        std::vector<Case> cases;
        for (const int blocks : options.blocks)
            cases.push_back(
                {.name = "A ピン・柔らかい", .stiff = false, .cantilever = false, .blocks = blocks, .timed = true});
        if (!options.timedOnly) {
            cases.push_back({.name = "A ピン・木", .stiff = true, .cantilever = false, .blocks = 32, .timed = false});
            cases.push_back(
                {.name = "B 片持ち・柔らかい", .stiff = false, .cantilever = true, .blocks = 32, .timed = false});
            cases.push_back({.name = "B 片持ち・木", .stiff = true, .cantilever = true, .blocks = 32, .timed = false});
        }

        for (const std::string& variant : options.variants) {
            GpuObjectSolver solver;
            if (!solver.Create(device->Get(), &*queue, variant)) {
                std::printf("パイプラインを作れない(形 %s)\n", variant.c_str());
                return 1;
            }

            if (options.mixed) {
                if (!RunMixed(solver, options.mixedOptions, options, variant))
                    return 1;

                continue;
            }

            for (const Case& scene : cases) {
                if (!RunCase(solver, scene, options, variant))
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
