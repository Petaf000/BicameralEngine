// gpu_f16_pack_test.cpp — f16 に詰める決まり(shaders/common/f16_pack.hlsli・ADR-0604)を GPU で走らせて CPU と比べる(T-1560)。
// shaders/bench/f16_pack_check.hlsl が入力ごとに 3 つの形で詰める: 決まり・液体の前の形(T-1476 の ToHalfNearest)・f32tof16 のまま。
//   - 決まり: CPU の同じ関数とビット単位で一致(合否)。
//   - 液体の前の形: 決まりと違う所が「ちょうど真ん中」と「f16 の最大を越える」だけか(合否。液体のハッシュが変わりうる所の範囲)。
//   - f32tof16 のまま: この機械の丸め方(0 へ向かう / 最も近い / ほか)を数えて出す(合否なし。T-1476 の「未確認」の答え)。
//   - 固定小数点 ↔ f16(T-1651・ADR-0644): F16NearestFromFixed・FixedFromF16Bits・詰めて戻した値が CPU の同じ関数とビット単位で一致(合否)。
// 引数は gpu_test_options.h。
#include "core/log.h"
#include "core/singleton.h"
#include "f16_pack_reference.h"
#include "gpu/com_ptr.h"
#include "gpu/device.h"
#include "gpu/immediate_queue.h"
#include "gpu/resources.h"
#include "gpu_test_options.h"

using namespace bicameral;
using namespace bicameral::f16_pack;

namespace {

    constexpr uint32_t THREADS_PER_GROUP = 64;  // f16_pack_check.hlsl の numthreads
    constexpr size_t WORD_COUNT = size_t{F16_CHECK_CASES} * F16_CHECK_OUTPUTS;
    constexpr int MAX_REPORTED = 10;
    constexpr gpu::RootSignatureLayout ROOT_LAYOUT{.uavCount = 1};

    using GpuWords = std::expected<std::vector<uint32_t>, std::string>;

    // --- GPU で走らせる ---

    GpuWords RunOnGpu(ID3D12Device5* device, D3D12_COMMAND_LIST_TYPE queueType) {
        auto queue = gpu::ImmediateQueue::Create(device, queueType);
        if (!queue)
            return std::unexpected(queue.error());

        const auto bytecode = gpu::LoadShader("bench/f16_pack_check.cso");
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
        list->Dispatch(F16_CHECK_CASES / THREADS_PER_GROUP, 1, 1);
        gpu::RecordCopyToReadback(list, output.Get(), readback.Get());
        if (!queue->ExecuteAndWait())
            return std::unexpected("GPU での実行に失敗");

        std::vector<uint32_t> words(WORD_COUNT);
        if (!gpu::ReadBuffer(readback.Get(), std::as_writable_bytes(std::span(words))))
            return std::unexpected("読み戻せない");

        return words;
    }

    // --- CPU と比べる ---

    struct Tally {
        int ruleMismatch = 0;       // 決まりが CPU と違う(失敗)
        int previousAtTie = 0;      // 液体の前の形が決まりと違う: ちょうど真ん中
        int previousBeyondMax = 0;  // 同: f16 の最大を越える
        int previousOther = 0;      // 同: それ以外(失敗)
        int rawTowardZero = 0;      // f32tof16 のまま: 0 へ向かう丸めと同じ(最も近いと違う所だけ数える)
        int rawNearest = 0;         // 同: 最も近い値と同じ
        int rawOther = 0;           // 同: どちらでもない(真ん中・NaN を除く)
        int fixedMismatch = 0;      // 固定小数点 ↔ f16 が CPU と違う(失敗)
    };

    void CountRaw(const test::F16Reference& reference, uint32_t raw, Tally& tally) {
        if (reference.tie || reference.nearest == reference.towardZero)
            return;

        if (raw == reference.towardZero)
            ++tally.rawTowardZero;
        else if (raw == reference.nearest)
            ++tally.rawNearest;
        else
            ++tally.rawOther;
    }

    void CompareCase(uint32_t caseIndex, std::span<const uint32_t> words, Tally& tally) {
        const uint32_t input = F16CheckInput(caseIndex);
        const test::F16Reference reference = test::ReferenceF16(input);
        const uint32_t rule = words[0];
        const uint32_t previous = words[1];
        if (rule != F16NearestFromF32Bits(input) && tally.ruleMismatch++ < MAX_REPORTED)
            Log(Channel::Gpu, Level::Error, "決まりが食い違う: f32 {:08x} gpu {:04x} cpu {:04x}", input, rule,
                F16NearestFromF32Bits(input));

        const int32_t fixedValue = F16FixedCheckValue(caseIndex);
        const uint32_t fraction = F16FixedCheckFraction(caseIndex);
        const uint32_t packed = F16NearestFromFixed(fixedValue, fraction);
        const bool fixedSame = words[3] == packed &&
                               words[4] == static_cast<uint32_t>(FixedFromF16Bits(caseIndex & 0xFFFFu, fraction)) &&
                               words[5] == static_cast<uint32_t>(FixedFromF16Bits(packed, fraction));
        if (!fixedSame && tally.fixedMismatch++ < MAX_REPORTED)
            Log(Channel::Gpu, Level::Error,
                "固定小数点 ↔ f16 が食い違う: 件 {} 値 {} 小数 {} gpu {:04x} {} {} cpu {:04x}", caseIndex, fixedValue,
                fraction, words[3], static_cast<int32_t>(words[4]), static_cast<int32_t>(words[5]), packed);

        const bool nan = std::isnan(std::bit_cast<float>(input));
        if (!nan)
            CountRaw(reference, words[2], tally);
        if (previous == rule || nan)
            return;

        if (reference.tie) {
            ++tally.previousAtTie;
        } else if (reference.beyondMax) {
            ++tally.previousBeyondMax;
        } else if (tally.previousOther++ < MAX_REPORTED) {
            Log(Channel::Gpu, Level::Error,
                "液体の前の形が真ん中でも最大越えでもない所で違う: f32 {:08x} 前 {:04x} 決まり {:04x}", input, previous,
                rule);
        }
    }

    bool CompareWithCpu(std::span<const uint32_t> words) {
        Tally tally;
        for (uint32_t caseIndex = 0; caseIndex < F16_CHECK_CASES; ++caseIndex)
            CompareCase(caseIndex, words.subspan(size_t{caseIndex} * F16_CHECK_OUTPUTS, F16_CHECK_OUTPUTS), tally);

        Log(Channel::Gpu, Level::Info, "f16_pack: {} 件・決まりの食い違い {}・固定小数点 ↔ f16 の食い違い {}",
            F16_CHECK_CASES, tally.ruleMismatch, tally.fixedMismatch);
        Log(Channel::Gpu, Level::Info, "液体の前の形と違う所: 真ん中 {}・最大越え {}・ほか {}", tally.previousAtTie,
            tally.previousBeyondMax, tally.previousOther);
        Log(Channel::Gpu, Level::Info,
            "f32tof16 のまま(最も近い値と 0 へ向かう丸めが違う所): 0 へ向かう {}・最も近い {}・ほか {}",
            tally.rawTowardZero, tally.rawNearest, tally.rawOther);

        return tally.ruleMismatch == 0 && tally.previousOther == 0 && tally.fixedMismatch == 0;
    }

    int Run(std::span<char*> arguments) {
        const auto options = test::ParseGpuTestOptions(arguments);
        if (!options) {
            Log(Channel::Gpu, Level::Error, "使い方: gpu_f16_pack_test [--warp] [--queue direct|compute]");
            return 2;
        }

        const auto device = gpu::Device::Create(options->adapter);
        if (!device) {
            Log(Channel::Gpu, Level::Error, "gpu_f16_pack_test: FAILED ({})", device.error());
            return 1;
        }

        Log(Channel::Gpu, Level::Info, "gpu_f16_pack_test: adapter {}", gpu::AdapterKindName(options->adapter));
        const GpuWords words = RunOnGpu(device->Get(), options->queueType);
        if (!words) {
            Log(Channel::Gpu, Level::Error, "gpu_f16_pack_test: FAILED ({})", words.error());
            return 1;
        }

        if (!CompareWithCpu(*words)) {
            Log(Channel::Gpu, Level::Error, "gpu_f16_pack_test: FAILED");
            return 1;
        }

        if (!test::PassesValidation(*device, "gpu_f16_pack_test"))
            return 1;

        Log(Channel::Gpu, Level::Info, "gpu_f16_pack_test: OK");

        return 0;
    }

}  // namespace

int main(int argc, char** argv) {
    const int exitCode = Run(std::span(argv, static_cast<size_t>(argc)));
    SingletonFinalizer::Finalize();  // ログを閉じる

    return exitCode;
}
