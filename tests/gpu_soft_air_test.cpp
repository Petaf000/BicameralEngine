// gpu_soft_air_test.cpp — 気体の柔らかい圧の式の芯(shaders/common/soft_air.hlsli・T-1645・ADR-0642)を GPU で走らせて CPU と比べる。
// shaders/bench/soft_air_check.hlsl が件ごとに SaCheckRun(bench/soft_air_check.hlsli)の出力 8 語を書き、CPU の同じ関数とビット単位で比べる。
// 式は整数だけなので、RTX と WARP(gpu_soft_air・gpu_soft_air_warp)の両方で CPU と同じ = 端末をまたいで法則が同じ(D-755 の物差し)。
// 引数は gpu_test_options.h。
#include "bench/soft_air_check.hlsli"
#include "core/log.h"
#include "core/singleton.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"

#include <array>

using namespace bicameral;
using namespace bicameral::soft_air;

namespace {

    constexpr uint32_t THREADS_PER_GROUP = 64;  // soft_air_check.hlsl の numthreads
    constexpr size_t WORD_COUNT = size_t{SA_CHECK_CASES} * SA_CHECK_OUTPUTS;
    constexpr int MAX_REPORTED = 10;
    constexpr gpu::RootSignatureLayout ROOT_LAYOUT{.uavCount = 1};

    using GpuWords = std::expected<std::vector<uint32_t>, std::string>;

    // --- GPU で走らせる ---

    GpuWords RunOnGpu(ID3D12Device5* device, D3D12_COMMAND_LIST_TYPE queueType) {
        auto queue = gpu::ImmediateQueue::Create(device, queueType);
        if (!queue)
            return std::unexpected(queue.error());

        const auto bytecode = gpu::LoadShader("bench/soft_air_check.cso");
        if (!bytecode)
            return std::unexpected(bytecode.error());

        const ComPtr<ID3D12RootSignature> rootSignature = gpu::CreateRootSignature(device, ROOT_LAYOUT);
        if (!rootSignature)
            return std::unexpected("ルート署名を作れない");

        const ComPtr<ID3D12PipelineState> pipeline = gpu::CreateComputePipeline(device, rootSignature.Get(), *bytecode);
        const ComPtr<ID3D12Resource> output = gpu::CreateBuffer(device, WORD_COUNT * sizeof(uint32_t),
                                                                gpu::BufferKind::UnorderedAccess);
        const ComPtr<ID3D12Resource> readback = gpu::CreateBuffer(device, WORD_COUNT * sizeof(uint32_t),
                                                                  gpu::BufferKind::Readback);
        if (!pipeline || !output || !readback)
            return std::unexpected("パイプラインかバッファを作れない");

        ID3D12GraphicsCommandList10* list = queue->Begin();
        if (list == nullptr)
            return std::unexpected("コマンドリストを始められない");

        list->SetComputeRootSignature(rootSignature.Get());
        list->SetPipelineState(pipeline.Get());
        list->SetComputeRootUnorderedAccessView(0, output->GetGPUVirtualAddress());
        list->Dispatch(SA_CHECK_CASES / THREADS_PER_GROUP, 1, 1);
        gpu::RecordCopyToReadback(list, output.Get(), readback.Get());
        if (!queue->ExecuteAndWait())
            return std::unexpected("GPU での実行に失敗");

        std::vector<uint32_t> words(WORD_COUNT);
        if (!gpu::ReadBuffer(readback.Get(), std::as_writable_bytes(std::span(words))))
            return std::unexpected("読み戻せない");

        return words;
    }

    // --- CPU と比べる ---

    bool CompareWithCpu(std::span<const uint32_t> words) {
        int mismatch = 0;
        for (uint32_t caseIndex = 0; caseIndex < SA_CHECK_CASES; ++caseIndex) {
            const SaCheckResult result = SaCheckRun(caseIndex);
            const std::array<uint32_t, SA_CHECK_OUTPUTS> expected{
                result.face,     result.acceleration, result.courant, result.flux,
                result.pressure, result.oscillation,  result.change,  result.temperature};
            for (uint32_t word = 0; word < SA_CHECK_OUTPUTS; ++word) {
                const uint32_t actual = words[size_t{caseIndex} * SA_CHECK_OUTPUTS + word];
                if (actual == expected[word])
                    continue;

                if (mismatch++ < MAX_REPORTED)
                    Log(Channel::Gpu, Level::Error, "食い違う: 件 {} 語 {} gpu {:08x} cpu {:08x}", caseIndex, word,
                        actual, expected[word]);
            }
        }

        Log(Channel::Gpu, Level::Info, "soft_air: {} 件 × {} 語・食い違い {}", SA_CHECK_CASES, SA_CHECK_OUTPUTS,
            mismatch);

        return mismatch == 0;
    }

    int Run(std::span<char*> arguments) {
        const auto options = test::ParseGpuTestOptions(arguments);
        if (!options) {
            Log(Channel::Gpu, Level::Error, "使い方: gpu_soft_air_test [--warp] [--queue direct|compute]");
            return 2;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_soft_air_test: FAILED ({})", device.error());
            return 1;
        }

        Log(Channel::Gpu, Level::Info, "gpu_soft_air_test: adapter {}", gpu::AdapterKindName(options->adapter));
        const GpuWords words = RunOnGpu(device->Get(), options->queueType);
        if (!words) {
            Log(Channel::Gpu, Level::Error, "gpu_soft_air_test: FAILED ({})", words.error());
            return 1;
        }

        if (!CompareWithCpu(*words)) {
            Log(Channel::Gpu, Level::Error, "gpu_soft_air_test: FAILED");
            return 1;
        }

        if (!test::PassesValidation(*device, "gpu_soft_air_test"))
            return 1;

        Log(Channel::Gpu, Level::Info, "gpu_soft_air_test: OK");

        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::span(argv, static_cast<size_t>(argc)));
    SingletonFinalizer::Finalize();  // ログを閉じる

    return exitCode;
}
