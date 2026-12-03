// gpu_world_save.hlsl — 新しい世界(GpuWorld)の保存点の段(R-8a・T-1512・ADR-0583。置き場の並びは common/gpu_world.hlsli の「保存点の置き場」)。
//   InitSaveStore:    置き場を空にする(表は全部 GW_SAVE_NO_SLOT・参照の数 0・空きのスタックに全部のスロット)
//   ReleaseSaveRow:   保存点 1 つを捨てる(表の参照の数を減らし、0 になったスロットを空きへ返す)
//   SaveChunks:       世界の状態の置き場 1 つを、チャンクごとに参照の保存点と比べて写す(同じなら共有・違えば新しいスロット)
//   RestoreChunks:    保存点の表を引いて、世界の状態の置き場 1 つへ書き戻す
//   FinishSaveStore:  写す段が負まで下げた空きの頂を 0 に戻し、使っているスロットの数を見出しへ
// ルート署名は多重解像度のもの(multires_bindings.hlsli)に外のバッファ u4 = 置き場・u5 = 世界の状態の置き場(GpuMultires::SaveSpans の 1 つ)を
// 足して使う(gpu_world.hlsl と同じ形)。u5 はルートの UAV なので大きさを持たない: 語の数は定数で渡す(CLAUDE.md §4 の GetDimensions)。
//
// 決定性(D-709): スロットの場所は原子的な取り合いで決まる(順は決まらない)が、戻す時は表を引くので世界の状態はビット単位で同じに戻る。
// 浮動小数点は使わない。
#include "common/gpu_world.hlsli"
#include "sim/multires_bindings.hlsli"

RWStructuredBuffer<uint32_t> g_saveStore : register(u4);
RWStructuredBuffer<uint32_t> g_saveSpan : register(u5);

// 置き場の大きさ(見出し。InitSaveStore が書く)
struct GwSaveLayout {
    uint32_t pool;
    uint32_t chunks;
    uint32_t rows;
};

GwSaveLayout LoadSaveLayout() {
    GwSaveLayout layout;
    layout.pool = g_saveStore[GW_SAVE_POOL_SLOTS];
    layout.chunks = g_saveStore[GW_SAVE_CHUNKS];
    layout.rows = g_saveStore[GW_SAVE_ROWS];

    return layout;
}

// --- 空にする(g_external0 = スロットの数・1 = 状態のチャンクの数・2 = 保存点の数・3 = この起動の最初の番号。
//     スレッド i が表・参照の数・空きの i 番目)---

[numthreads(GW_GROUP_THREADS, 1, 1)] void InitSaveStore(uint32_t3 dispatch : SV_DispatchThreadID) {
    const uint32_t pool = g_external0;
    const uint32_t chunks = g_external1;
    const uint32_t rows = g_external2;
    const uint32_t i = g_external3 + dispatch.x;
    if (i < rows * chunks)
        g_saveStore[GW_SAVE_HEADER_WORDS + i] = GW_SAVE_NO_SLOT;

    if (i < pool) {
        g_saveStore[GwSaveRefWord(rows, chunks, i)] = 0;
        g_saveStore[GwSaveFreeWord(rows, chunks, pool, i)] = i;
    }

    if (i < GW_SAVE_HEADER_WORDS) {
        uint32_t value = 0;
        if (i == GW_SAVE_POOL_SLOTS)
            value = pool;
        else if (i == GW_SAVE_CHUNKS)
            value = chunks;
        else if (i == GW_SAVE_ROWS)
            value = rows;
        else if (i == GW_SAVE_TOP)
            value = pool;

        g_saveStore[i] = value;
    }
}

    // --- 捨てる(g_external0 = 保存点・1 = 最初のチャンク。スレッドごとに 1 チャンク)---

    [numthreads(GW_GROUP_THREADS, 1, 1)] void ReleaseSaveRow(uint32_t3 dispatch : SV_DispatchThreadID) {
    const GwSaveLayout layout = LoadSaveLayout();
    const uint32_t row = g_external0;
    const uint32_t chunk = g_external1 + dispatch.x;
    if (chunk == 0)
        g_saveStore[GW_SAVE_FAILED_BASE + row] = 0;

    if (chunk >= layout.chunks)
        return;

    const uint32_t tableWord = GwSaveTableWord(layout.chunks, row, chunk);
    const uint32_t slot = g_saveStore[tableWord];
    if (slot == GW_SAVE_NO_SLOT)
        return;

    g_saveStore[tableWord] = GW_SAVE_NO_SLOT;
    uint32_t previous = 0;
    InterlockedAdd(g_saveStore[GwSaveRefWord(layout.rows, layout.chunks, slot)], 0xFFFFFFFFu, previous);
    if (previous != 1)
        return;

    // 誰も使わなくなった: 空きのスタックへ積む(同じ起動の中では積むだけ = 取る段と重ならない)
    uint32_t top = 0;
    InterlockedAdd(g_saveStore[GW_SAVE_TOP], 1, top);
    g_saveStore[GwSaveFreeWord(layout.rows, layout.chunks, layout.pool, top)] = slot;
}

// --- 写す(g_external0 = 状態の置き場の語の数・1 = この置き場の最初のチャンクの通し番号・2 = 写す保存点 | 参照の保存点 << 16・
//     3 = この起動の最初のチャンクの、置き場の中の番号。1 グループ = 1 チャンク・スレッドごとに GW_SAVE_WORDS_PER_THREAD 語)---

groupshared uint32_t gs_differs;
groupshared uint32_t gs_slot;

[numthreads(GW_GROUP_THREADS, 1, 1)] void SaveChunks(uint32_t3 group : SV_GroupID, uint32_t thread : SV_GroupIndex) {
    const GwSaveLayout layout = LoadSaveLayout();
    const uint32_t spanWords = g_external0;
    const uint32_t localChunk = g_external3 + group.x;
    const uint32_t chunk = g_external1 + localChunk;
    const uint32_t row = g_external2 & 0xFFFFu;
    const uint32_t referenceRow = g_external2 >> 16;
    const uint32_t firstWord = localChunk * GW_SAVE_CHUNK_WORDS;

    // --- 参照の保存点の同じチャンク(無ければ全部違う扱い)---
    const uint32_t referenceSlot = referenceRow == GW_SAVE_NO_ROW
                                       ? GW_SAVE_NO_SLOT
                                       : g_saveStore[GwSaveTableWord(layout.chunks, referenceRow, chunk)];
    if (thread == 0)
        gs_differs = referenceSlot == GW_SAVE_NO_SLOT ? 1u : 0u;

    GroupMemoryBarrierWithGroupSync();

    // --- 比べる ---
    if (referenceSlot != GW_SAVE_NO_SLOT) {
        bool differs = false;

        FX_UNROLL
        for (uint32_t k = 0; k < GW_SAVE_WORDS_PER_THREAD; ++k) {
            const uint32_t word = (thread * GW_SAVE_WORDS_PER_THREAD) + k;
            if (firstWord + word < spanWords) {
                const uint32_t
                    kept = g_saveStore[GwSavePoolWord(layout.rows, layout.chunks, layout.pool, referenceSlot, word)];
                differs = differs || kept != g_saveSpan[firstWord + word];
            }
        }

        if (differs)
            InterlockedOr(gs_differs, 1u);
    }

    GroupMemoryBarrierWithGroupSync();

    // --- 同じなら共有、違えば空きからスロットを取る(尽きたら失敗の印)---
    if (thread == 0) {
        uint32_t slot = referenceSlot;
        if (gs_differs == 0) {
            InterlockedAdd(g_saveStore[GwSaveRefWord(layout.rows, layout.chunks, slot)], 1);
        } else {
            uint32_t top = 0;
            InterlockedAdd(g_saveStore[GW_SAVE_TOP], 0xFFFFFFFFu, top);
            if ((int32_t)top <= 0) {
                slot = GW_SAVE_NO_SLOT;
                g_saveStore[GW_SAVE_FAILED_BASE + row] = 1;
            } else {
                slot = g_saveStore[GwSaveFreeWord(layout.rows, layout.chunks, layout.pool, top - 1)];
                g_saveStore[GwSaveRefWord(layout.rows, layout.chunks, slot)] = 1;
            }
        }

        g_saveStore[GwSaveTableWord(layout.chunks, row, chunk)] = slot;
        gs_slot = gs_differs != 0 ? slot : GW_SAVE_NO_SLOT;
    }

    GroupMemoryBarrierWithGroupSync();

    const uint32_t newSlot = gs_slot;
    if (newSlot == GW_SAVE_NO_SLOT)
        return;

    FX_UNROLL
    for (uint32_t k = 0; k < GW_SAVE_WORDS_PER_THREAD; ++k) {
        const uint32_t word = (thread * GW_SAVE_WORDS_PER_THREAD) + k;
        if (firstWord + word < spanWords) {
            g_saveStore[GwSavePoolWord(layout.rows, layout.chunks, layout.pool, newSlot, word)] = g_saveSpan[firstWord +
                                                                                                             word];
        }
    }
}

    // --- 戻す(g_external0 = 状態の置き場の語の数・1 = この置き場の最初のチャンクの通し番号・2 = 戻す保存点・
    //     3 = この起動の最初のチャンクの、置き場の中の番号)---

    [numthreads(GW_GROUP_THREADS, 1, 1)] void RestoreChunks(uint32_t3 group : SV_GroupID,
                                                            uint32_t thread : SV_GroupIndex) {
    const GwSaveLayout layout = LoadSaveLayout();
    const uint32_t spanWords = g_external0;
    const uint32_t localChunk = g_external3 + group.x;
    const uint32_t chunk = g_external1 + localChunk;
    const uint32_t slot = g_saveStore[GwSaveTableWord(layout.chunks, g_external2, chunk)];
    if (slot == GW_SAVE_NO_SLOT)
        return;  // CPU は失敗した保存点へ戻さない(GpuWorld::SavePointTick)

    const uint32_t firstWord = localChunk * GW_SAVE_CHUNK_WORDS;

    FX_UNROLL
    for (uint32_t k = 0; k < GW_SAVE_WORDS_PER_THREAD; ++k) {
        const uint32_t word = (thread * GW_SAVE_WORDS_PER_THREAD) + k;
        if (firstWord + word < spanWords)
            g_saveSpan[firstWord +
                       word] = g_saveStore[GwSavePoolWord(layout.rows, layout.chunks, layout.pool, slot, word)];
    }
}

// --- 締め(1 スレッド)---

[numthreads(1, 1, 1)] void FinishSaveStore() {
    const uint32_t top = g_saveStore[GW_SAVE_TOP];
    const uint32_t kept = (int32_t)top < 0 ? 0u : top;
    g_saveStore[GW_SAVE_TOP] = kept;
    g_saveStore[GW_SAVE_USED] = g_saveStore[GW_SAVE_POOL_SLOTS] - kept;
}
