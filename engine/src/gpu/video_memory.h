// video_memory.h — このプロセスが使える VRAM の予算(budget)と今の使用量(DXGI の QueryVideoMemoryInfo。ローカル = GPU の専用メモリ。T-1479)。
//
// budget は OS がほかのアプリの使用量に合わせて決める値で、超えると OS がリソースを VRAM から追い出し(ページング)、GPU の処理が
// 桁で遅くなる(2026-12-02: エディタの --play でティックが 63 ms → 0.8〜0.9 s。D-468 の「負荷で遅れる」)。
// 使う側: 足すと超えるもの(エディタのツールが作る別の世界など)を作る前に確かめる(frame/frame_loop)。
#pragma once

#include <cstdint>
#include <optional>

struct ID3D12Device;

namespace bicameral::gpu {

    struct VideoMemoryInfo {
        uint64_t budgetBytes = 0;  // このプロセスに OS が許す量
        uint64_t usageBytes = 0;   // このプロセスが今使っている量

        // budget の headroomPercent % を空けたまま、あと何バイト使えるか
        [[nodiscard]] uint64_t AvailableBytes(uint32_t headroomPercent) const {
            const uint64_t limit = budgetBytes / 100 * (100 - headroomPercent);
            return limit > usageBytes ? limit - usageBytes : 0;
        }
    };

    // device のアダプタのローカルのメモリ。取れなければ無し(WARP など)
    [[nodiscard]] std::optional<VideoMemoryInfo> QueryLocalVideoMemory(ID3D12Device* device);

}  // namespace bicameral::gpu
