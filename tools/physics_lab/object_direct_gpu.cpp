// object_direct_gpu.cpp — 物の列 O-2c(T-1425)の試作: 物の中のつなぎ目の直接の解き(整数の LDLᵀ)を GPU の Compute で
// 1 物 = 1 スレッドグループで走らせ、時間と精度を測る。
// 入力: physics_lab の梁(両端ピンの柔らかい石・塊 16 / 32 / 64 / 256、ほかに木・片持ち)を 30 刻み走らせた次の刻みの物の連立
//       (beam_lab の CaptureBeamObject。左辺・右辺・double の解)。
// 比べるもの: ① GPU と CPU の手本(object_fixed.cpp)の語がビット単位で同じか(全部の物・2 回走らせて同じか)
//            ② 整数の解と double の解の差(並進・回りごとに、一番大きい成分に対する比)
// 時間: 分解 1 回・代入 1 回のタイムスタンプの中央値。物 1 / 100 / 1000 個を 1 回の発行で並べる。
// 使い方: object_direct_gpu [--repeat n(既定 21)] [--warp] [--blocks a,b,...] [--variants v2,lanes64,...] [--levels-only]
//         [--timed-only](形は CMakeLists の OBJECT_DIRECT_VARIANTS。T-1437)
// 捨てる試作(main の土台の共通部分に足さない)。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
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

    struct Options {
        int repeat = 21;
        gpu::AdapterKind adapter = gpu::AdapterKind::Hardware;
        std::vector<int> blocks = {16, 32, 64, 256};
        std::vector<std::string> variants = {"v2"};
        bool levelsOnly = false;
        bool timedOnly = false;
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

    struct GpuTimes {
        double factorMs = 0;
        double solveMs = 0;
        double factorMinMs = 0;
        double solveMinMs = 0;
    };

    class GpuObjectSolver {
    public:
        bool Create(ID3D12Device5* device, gpu::ImmediateQueue* queue, const std::string& variant) {
            m_device = device;
            m_queue = queue;
            m_rootSignature = gpu::CreateRootSignature(device, {.uavCount = 2, .rootConstantCount = 2});
            if (!m_rootSignature)
                return false;

            // 「分解の形/代入の形」と書けば、2 つのパスを別の形で走らせる(T-1437)
            const size_t slash = variant.find('/');
            const std::string factorVariant = variant.substr(0, slash);
            const std::string solveVariant = slash == std::string::npos ? variant : variant.substr(slash + 1);
            for (const char* entry : {"FactorPass", "SolvePass"}) {
                const std::string& entryVariant = std::string(entry) == "FactorPass" ? factorVariant : solveVariant;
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

            const D3D12_QUERY_HEAP_DESC heapDesc{.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = 3};
            if (FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&m_queryHeap))))
                return false;

            m_timestampReadback = gpu::CreateBuffer(device, 3 * sizeof(uint64_t), gpu::BufferKind::Readback);
            uint64_t frequency = 0;
            if (FAILED(queue->Native()->GetTimestampFrequency(&frequency)))
                return false;
            m_ticksPerMs = static_cast<double>(frequency) / 1000.0;
            return m_timestampReadback != nullptr;
        }

        // 物 count 個(同じ連立の写し)を並べて走らせる。最後の回の語を読み戻す
        std::optional<GpuTimes> Run(const ObjectPlan& plan, const std::vector<int64_t>& words, int count, int repeat,
                                    std::vector<int64_t>& first, std::vector<int64_t>& last) {
            const std::vector<uint32_t> schedule = plan.Schedule();
            const uint64_t objectBytes = words.size() * sizeof(int64_t);
            const uint64_t totalBytes = objectBytes * count;
            ComPtr<ID3D12Resource> work = gpu::CreateBuffer(m_device, totalBytes, gpu::BufferKind::UnorderedAccess);
            ComPtr<ID3D12Resource> scheduleBuffer = gpu::CreateBuffer(m_device, schedule.size() * 4,
                                                                      gpu::BufferKind::UnorderedAccess);
            ComPtr<ID3D12Resource> upload = gpu::CreateFilledUpload(m_device, Bytes(words));
            ComPtr<ID3D12Resource> scheduleUpload = gpu::CreateFilledUpload(m_device, Bytes(schedule));
            ComPtr<ID3D12Resource> readback = gpu::CreateBuffer(m_device, totalBytes, gpu::BufferKind::Readback);
            if (!work || !scheduleBuffer || !upload || !scheduleUpload || !readback)
                return std::nullopt;

            {
                ID3D12GraphicsCommandList10* list = m_queue->Begin();
                if (list == nullptr)
                    return std::nullopt;
                for (int i = 0; i < count; ++i)
                    list->CopyBufferRegion(work.Get(), objectBytes * i, upload.Get(), 0, objectBytes);
                list->CopyBufferRegion(scheduleBuffer.Get(), 0, scheduleUpload.Get(), 0, schedule.size() * 4);
                if (!m_queue->ExecuteAndWait())
                    return std::nullopt;
            }

            std::vector<double> factorRuns;
            std::vector<double> solveRuns;
            for (int r = 0; r <= repeat; ++r) {  // 1 回目は温め(数に入れない)
                const bool lastRun = r == repeat;
                ID3D12GraphicsCommandList10* list = m_queue->Begin();
                if (list == nullptr)
                    return std::nullopt;

                list->SetComputeRootSignature(m_rootSignature.Get());
                list->SetComputeRootUnorderedAccessView(0, work->GetGPUVirtualAddress());
                list->SetComputeRootUnorderedAccessView(1, scheduleBuffer->GetGPUVirtualAddress());
                list->SetComputeRoot32BitConstant(2, static_cast<UINT>(schedule.size()), 0);
                list->SetComputeRoot32BitConstant(2, static_cast<UINT>(count), 1);
                const D3D12_RESOURCE_BARRIER uavBarrier{.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
                                                        .UAV = {.pResource = nullptr}};
                list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
                list->SetPipelineState(m_pipelines[0].Get());
                list->Dispatch(static_cast<UINT>(count), 1, 1);
                list->ResourceBarrier(1, &uavBarrier);
                list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
                list->SetPipelineState(m_pipelines[1].Get());
                list->Dispatch(static_cast<UINT>(count), 1, 1);
                list->ResourceBarrier(1, &uavBarrier);
                list->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2);
                list->ResolveQueryData(m_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 3, m_timestampReadback.Get(),
                                       0);
                if (lastRun)
                    gpu::RecordCopyToReadback(list, work.Get(), readback.Get());
                if (!m_queue->ExecuteAndWait())
                    return std::nullopt;

                std::vector<uint64_t> stamps(3);
                if (!gpu::ReadBuffer(m_timestampReadback.Get(), std::as_writable_bytes(std::span(stamps))))
                    return std::nullopt;
                if (r == 0)
                    continue;
                factorRuns.push_back(static_cast<double>(stamps[1] - stamps[0]) / m_ticksPerMs);
                solveRuns.push_back(static_cast<double>(stamps[2] - stamps[1]) / m_ticksPerMs);
            }

            std::vector<int64_t> all(words.size() * count);
            if (!gpu::ReadBuffer(readback.Get(), std::as_writable_bytes(std::span(all))))
                return std::nullopt;
            first.assign(all.begin(), all.begin() + (ptrdiff_t)words.size());
            last.assign(all.end() - (ptrdiff_t)words.size(), all.end());
            // 全部の物が同じか(同じ入力なので同じはず)
            m_allSame = true;
            for (int i = 1; i < count && m_allSame; ++i)
                m_allSame = std::memcmp(all.data() + words.size() * i, all.data(), objectBytes) == 0;

            return GpuTimes{.factorMs = Median(factorRuns),
                            .solveMs = Median(solveRuns),
                            .factorMinMs = *std::ranges::min_element(factorRuns),
                            .solveMinMs = *std::ranges::min_element(solveRuns)};
        }

        [[nodiscard]] bool AllSame() const { return m_allSame; }

    private:
        ID3D12Device5* m_device = nullptr;
        gpu::ImmediateQueue* m_queue = nullptr;
        ComPtr<ID3D12RootSignature> m_rootSignature;
        std::vector<ComPtr<ID3D12PipelineState>> m_pipelines;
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
                std::vector<int64_t> lastObject;
                const std::optional<GpuTimes> times = solver.Run(plan, input, count, repeat, firstRun, lastObject);
                if (!times) {
                    std::printf("GPU で走らせられない\n");
                    return false;
                }
                const bool allSame = solver.AllSame();
                std::vector<int64_t> secondRun;
                std::vector<int64_t> unused;
                if (!solver.Run(plan, input, 1, 1, secondRun, unused)) {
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
