// liquid_pressure.hlsl — 液体の陰解法の圧力(C3)の入口(T-1476・T-1454 §1。式は liquid_pressure.hlsli)。
// 1 グループ = 1 ページ = 512 スレッド(LqSettle だけ 1 スレッド = 1 柱)。ウェイクしている液体のページの一覧(awakeList)で回す。
// 1 ティック: Height → Resolve(局所の水面 η_run)→ Predict(②)→ Assemble → Residual(+ ページの縦 8 の前処理)→ Reduce →(Direction → Reduce → Update → Reduce)× 回数
//             → Velocity(L4: 面 E の f16・面 C の P の暖めた始まり・面 D の写し)→ Outflow(③)→ Apply(④ + 運動量の移流 3 軸。ADR-0587)
//             → Settle(オーバーフロー・A・B)。
// 初め: Capture → Settle → 読みと書きを入れ替える。float_check の例外のファイル(ADR-0567・liquid_pressure.hlsli の頭)。
// スリープ(T-1535): ティックの初めに Split が一覧を「内側」と「境」に分け、Predict・Assemble・Velocity・Apply は 2 つの版
// (LQ_LIST。内側は境のコードが無い)を間接の Dispatch で回す(ADR-0613)。
// 眠る段(T-1535 3 本目・ADR-0625): Split は器の液体のページの一覧からスリープしていないページを集め(全部の一覧も間接の Dispatch)、
// Velocity・Apply・Settle が変わった量をページの見出しへ、ティックの終わりの Sleep が静かなティックを数えて眠らせる(LQ_FLAG_SLEEP の時だけ)。
// 起きる段(T-1535 4 本目・ADR-0628): ティックの初め(Split の前)に WakeList がウェイクの要求のあるスリープしたページを起こし、
// 直後の Wake が速さのスクラッチを面 E へ戻して眠っていた間の預かりをそのページのセルへ配る(LQ_FLAG_SLEEP の時だけ)。
// 時間幅を場所で変える(T-1622・ADR-0632・D-765。LQ_FLAG_MULTIRATE の時だけ): WakeList がページの時間幅の窓を決め、窓の途中のページに
// 待つ印(CP_FLAG_WAITING)を立てる = Split が一覧から外し、各パスからはスリープした隣と同じ。待っていたページが進むティックは
// 起きるのと同じ(Wake が面 E を戻し預かりを配る)、時間幅が 1 より長いページは進んだティックの終わりに Sleep が 2 枚を揃えて凍らせる。
// 各パスは面の時間幅(進む側の短い方 = FaceStepTicks)× dt で進む: Predict の摩擦と重さ・Assemble の行列の重み(係数 × 面の時間幅)・
// Velocity の P の差・Outflow と Apply の移す量(T-1623・ADR-0650)。
#include "sim/liquid_pressure.hlsli"

// 細かいセルの − 側の境目の面(粗い隣 = k 0)が使えるか(T-1544。持ち主 = 細かい側 = このセル)
bool MinusBoundary(LqThread self, uint axis) {
    return NeedsBoundary(self.p, self.level, axis, false) &&
           BoundaryAt(self.cell, self.p, self.level, axis, false, 0u).found;
}

bool PlusBoundary(LqThread self, uint axis) {
    return NeedsBoundary(self.p, self.level, axis, true) &&
           BoundaryAt(self.cell, self.p, self.level, axis, true, 0u).found;
}

// --- 初め: 移す前の量に今の量を置く(勘定の単位)・スクラッチを 0 に・部分和を 0 に ---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqCapture(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    amountNext[self.cell] = HeldUnits(self.cell, self.level);
    velocity.Store3(self.cell * 12u, asuint(float3(StateVelocity(self.cell, 0), StateVelocity(self.cell, 1),
                                                   StateVelocity(self.cell, 2))));

    [unroll] for (uint axis = 0; axis < 3u; axis += 2u) {
        if (MinusBoundary(self, axis))
            velocity.Store(MinusVelocityAddress(self.cell, axis), asuint(StateMinusVelocity(self.cell, self.p, axis)));
    }

    pressure[self.cell] = 0;
    directionOld[self.cell] = 0;
    directionNew[self.cell] = 0;
    if (thread.x == 0u)
        partials[self.slot] = 0;
    if (group.x == 0u && thread.x < LQ_STATS)
        stats[thread.x] = 0;
}

// --- 局所の水面 η_run(T-1454 §3)---
// η_run(c) = c から上へ満ちたセル(IsFull = 空きが濡れの線より薄い)を辿り、最初の満ちていないセル t の 下端 + 満ち具合 × h(壁は 0)。
// 「満ち」を量の一致(60000)で決めると、丸めで 1 単位欠けたセルの上の水が連なりから外れ、η が 1 セル近く跳ぶ(T-1477 で定在波が壊れた)。
// 空のセルは下のセルが部分的に満ちていればその水面(柱の和の時と同じ θ)、そうでなければ自分の下端。
#define LQ_WALL_AMOUNT 0xFFFFFFFFu
groupshared uint s_runAmount[LQ_PAGE_CELLS];
groupshared uint s_aboveAmount[64];  // 上のページの下端のセル(柱ごと)

// 連なりが通るセル = 満ちている、または濡れていて上が満ちている(満ちた水の中の空き = 丸めで欠けた内側のセル。空きは水面から引く)
bool RunPasses(uint amount, uint upper, float edge) {
    const bool upperFull = upper != LQ_WALL_AMOUNT && IsFull(upper, edge);
    return amount != LQ_WALL_AMOUNT && (IsFull(amount, edge) || (IsWet(amount, edge) && upperFull));
}

uint RunColumn(uint thread) {
    return (thread & 7u) | ((thread >> 6u) << 3u);
}

float SurfaceOf(int y, uint amount, float edge) {
    const float fill = amount == LQ_WALL_AMOUNT ? 0.0f : (float)amount / (float)LQ_FULL;
    return ((float)y + fill) * edge;
}

// 下のセルが部分的に満ちていれば、その水面(空のセル用)。下が無い・壁・空・満ち = 負
float SurfaceBelow(LqThread self, uint localY) {
    uint below = 0;
    if (localY > 0u) {
        below = s_runAmount[((self.cell & 511u) & ~(7u << 3u)) | ((localY - 1u) << 3u)];
    } else {
        const uint cell = CellAt(self.p - int3(0, 1, 0), self.level);
        if (cell != LQ_NONE)
            below = IsSolid(cell) ? LQ_WALL_AMOUNT : LiquidOf(cell);
    }

    const bool partial = below != 0u && below != LQ_WALL_AMOUNT && !IsFull(below, self.edge);
    return partial ? SurfaceOf(self.p.y - 1, below, self.edge) : -1.0f;
}

// 1 段目: ページの中だけで上へ辿る。上端まで満ちていれば、上のページの前のティックの値(LQ_FLAG_HEIGHT_LAGGED)か
// LQ_RUN_CONTINUES(LqResolve が同じティックの上のページを辿る)
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqHeight(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const LqCell data = LoadCell(self.cell);
    const uint own = data.solid ? LQ_WALL_AMOUNT : data.liquid;
    s_runAmount[thread.x] = own;
    if (((thread.x >> 3u) & 7u) == 7u) {
        const uint upperCell = CellAt(self.p + int3(0, 1, 0), self.level);
        s_aboveAmount[RunColumn(thread.x)] = upperCell == LQ_NONE
                                                 ? 0u
                                                 : (IsSolid(upperCell) ? LQ_WALL_AMOUNT : LiquidOf(upperCell));
    }

    GroupMemoryBarrierWithGroupSync();

    const uint localY = (thread.x >> 3u) & 7u;
    const uint column = RunColumn(thread.x);
    const int pageBottom = self.p.y - (int)localY;
    float eta = LQ_RUN_CONTINUES;
    bool found = false;
    uint deficit = 0;  // 辿った満ちたセルの空き(線より薄い)の和 = 連なりの体積で水面を下げる

    [unroll] for (uint k = 0; k < 8u; ++k) {
        const uint amount = s_runAmount[(thread.x & ~(7u << 3u)) | (k << 3u)];
        const uint upper = k < 7u ? s_runAmount[(thread.x & ~(7u << 3u)) | ((k + 1u) << 3u)] : s_aboveAmount[column];
        const bool stops = !RunPasses(amount, upper, self.edge);
        if (k >= localY && !found && stops) {
            eta = SurfaceOf(pageBottom + (int)k, amount, self.edge);
            found = true;
        } else if (k >= localY && !found) {
            deficit += LQ_FULL - min(amount, LQ_FULL);
        }
    }

    const float deficitMeters = (float)deficit * (self.edge / (float)LQ_FULL);
    eta -= deficitMeters;

    if (own == 0u) {
        const float below = SurfaceBelow(self, localY);
        eta = below >= 0 ? below : eta;
    }

    if (!found && (flags & LQ_FLAG_HEIGHT_LAGGED) != 0u) {
        const uint3 page = (uint3)self.p >> 3u;
        const uint above = page.y + 1u < LevelPages(self.level).y ? SlotAt(page + uint3(0, 1, 0), self.level) : LQ_NONE;
        eta = (above == LQ_NONE ? (float)(pageBottom + 8) * self.edge : runTops[RunFinalIndex(above, column)]) -
              deficitMeters;
    }

    etaRun[self.cell] = eta;
    if (localY == 0u)
        runTops[RunLocalIndex(self.slot, column)] = eta;
}

    // 2 段目: 上端まで満ちていたセルは上のページの 1 段目の下端の値を辿る(ページが無い・輪の上端はそこを水面に)。下端の値を後半へ
    [numthreads(LQ_PAGE_CELLS, 1, 1)] void LqResolve(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const uint column = RunColumn(thread.x);
    const uint3 page = (uint3)self.p >> 3u;
    const uint levelPagesY = LevelPages(self.level).y;
    float eta = etaRun[self.cell];
    if (eta < 0) {
        // 続く値 = LQ_RUN_CONTINUES − 辿ったページの空きの和(m)。上のページを辿りながら空きを足す
        float deficit = LQ_RUN_CONTINUES - eta;
        bool done = false;
        for (uint y = page.y + 1u; y < levelPagesY && !done; ++y) {
            const uint slot = SlotAt(uint3(page.x, y, page.z), self.level);
            const float above = slot == LQ_NONE ? (float)(y * 8u) * self.edge : runTops[RunLocalIndex(slot, column)];
            done = above >= 0;
            eta = above - deficit;
            deficit += done ? 0.0f : LQ_RUN_CONTINUES - above;
        }

        eta = done ? eta : (float)(levelPagesY * 8u) * self.edge - deficit;
        etaRun[self.cell] = eta;
    }

    if (((thread.x >> 3u) & 7u) == 0u)
        runTops[RunFinalIndex(self.slot, column)] = eta;
}

// --- 一覧を作り直して分ける(T-1535 2 本目・3 本目・ADR-0613・ADR-0625): 器の液体のページ(awakeList[2 × poolPages …])から
// スリープしていないページを全部の一覧(awakeList の頭)へ・それを内側(awakeList[poolPages …] を前から)と境(awakeList[2 × poolPages − 1 …] を
// 後ろから)へ・間接の Dispatch の引数。1 グループで、一覧の順を保つ(ウェーブの数えの前置和 = 置く位置が実行の順に依らない)。
// 全部の一覧の順は器の一覧の順(何も眠らなければ前の形と同じ一覧 = 結果はビット単位で同じ)。
// 時間幅の窓の途中で待つページ(CP_FLAG_WAITING。前の WakeList が立てる。T-1622)も PageAsleep なので外れる = このティックに進むページだけ ---
groupshared uint g_splitWaveCounts[LQ_REDUCE_GROUP / 4u];  // ウェーブごとの 内側の数(下 16 bit)・境の数(上 16 bit)

[numthreads(LQ_REDUCE_GROUP, 1, 1)] void LqSplit(uint3 thread : SV_GroupThreadID) {
    const uint laneCount = WaveGetLaneCount();
    const uint wave = thread.x / laneCount;
    uint interiorBase = 0;
    uint borderBase = 0;

    for (uint start = 0; start < listCount; start += LQ_REDUCE_GROUP) {
        const uint index = start + thread.x;
        const bool listed = index < listCount;
        const uint entry = listed ? awakeList[2u * poolPages + index] : 0u;
        const bool awake = listed && !PageAsleep(SlotOfEntry(entry));
        const bool interior = awake && PageInterior(entry);
        const bool border = awake && !interior;
        const uint interiorBefore = WavePrefixCountBits(interior);
        const uint borderBefore = WavePrefixCountBits(border);
        const uint counts = WaveActiveCountBits(interior) | (WaveActiveCountBits(border) << 16u);
        if (WaveIsFirstLane())
            g_splitWaveCounts[wave] = counts;
        GroupMemoryBarrierWithGroupSync();

        // 前のウェーブの数を足して置く位置に
        uint interiorAt = interiorBase + interiorBefore;
        uint borderAt = borderBase + borderBefore;
        for (uint other = 0; other < LQ_REDUCE_GROUP / laneCount; ++other) {
            const uint waveCounts = g_splitWaveCounts[other];
            interiorAt += other < wave ? waveCounts & 0xFFFFu : 0u;
            borderAt += other < wave ? waveCounts >> 16u : 0u;
            interiorBase += waveCounts & 0xFFFFu;
            borderBase += waveCounts >> 16u;
        }

        if (awake)
            awakeList[interiorAt + borderAt] = entry;  // 前の起きたページの数 = 内側 + 境
        if (interior)
            awakeList[poolPages + interiorAt] = entry;
        if (border)
            awakeList[2u * poolPages - 1u - borderAt] = entry;
        GroupMemoryBarrierWithGroupSync();  // 次の回しが数えを書き換える前に
    }

    if (thread.x == 0u) {
        listArgs.Store3(0u, uint3(interiorBase, 1u, 1u));
        listArgs.Store3(16u, uint3(borderBase, 1u, 1u));
        listArgs.Store3(32u, uint3(interiorBase + borderBase, 1u, 1u));
    }
}

// --- 起こす(T-1535 4 本目・ADR-0628。ティックの初め = Split の前・1 グループ)---
// 器の一覧のスリープしたページのうちウェイクの要求があるもの(WakeRequested)の CP_FLAG_ASLEEP を外して CP_FLAG_JUST_WOKE を立て、
// 静かの数え・変わった量・要求を 0 に(預かりの印だけ残す = LqWake が配って消す)。起きたページと、配り残しのある起きたページを
// 起こす一覧(awakeList[3 × poolPages …])へ・間接の引数 [48]。順は原子的な足し算(実行の順で変わる)だが、LqWake はページごとに
// 自分のページだけを書くので結果は変わらない。要求は前のティックの Velocity・Apply・Settle と、ティックの間の外のコマンドが立てたもの
// = 起きたページはこのティックから解く(境の流れで起きる時の遅れ 1 ティック・コマンドは遅れなし)。
// 預かりに入った水は、配るこのティックの結果から見える(ティックの終わりに配る形は、コマンドで起きるのが 1 ティック遅れ、
// 何も眠らない世界との差が全体で 1 ティックずれた = 2026-12-05 の測り。ADR-0628)
groupshared uint g_wakeCount;

[numthreads(LQ_REDUCE_GROUP, 1, 1)] void LqWakeList(uint3 thread : SV_GroupThreadID) {
    if (thread.x == 0u)
        g_wakeCount = 0;
    GroupMemoryBarrierWithGroupSync();

    for (uint index = thread.x; (SleepOn() || MultirateOn()) && index < listCount; index += LQ_REDUCE_GROUP) {
        const uint entry = awakeList[2u * poolPages + index];
        const uint slot = SlotOfEntry(entry);
        const uint pageFlags = pageSide[CpSideWord(slot, CP_H_FLAGS)];
        const uint wake = pageSide[CpSideWord(slot, CP_H_WAKE)];
        const bool asleep = (pageFlags & CP_FLAG_ASLEEP) != 0u;
        const bool wakeNow = asleep && WakeRequested(slot, wake);
        // 時間幅の窓(T-1622): 眠っていないページがこのティックに進むか。待っていたページが進む(resume)のは起きるのと同じ
        // (面 E を戻し・預かりを配る)。待つページの預かりは進むティックまで配らない(ADR-0632 の 3 = 自分のステップの初めに受け取る)
        const uint stepFlags = MultirateOn() && !asleep ? StepFlagsOf(entry, pageFlags, wake) : pageFlags;
        const bool waiting = (stepFlags & CP_FLAG_WAITING) != 0u;
        const bool resume = (pageFlags & CP_FLAG_WAITING) != 0u && !waiting;
        if (wakeNow) {
            // 眠りから起きたページは時間幅 1 から(眠っていた間は状態が変わらない = 追いつく分は無い)
            const uint woke = (pageFlags & ~CP_FLAG_ASLEEP) | CP_FLAG_JUST_WOKE;
            pageSide[CpSideWord(slot, CP_H_FLAGS)] = MultirateOn() ? CpWithStep(woke & ~CP_FLAG_WAITING, 0u, 1u,
                                                                                PhaseSeedOf(entry))
                                                                   : woke;
            pageSide[CpSideWord(slot, CP_H_QUIET)] = 0u;
            pageSide[CpSideWord(slot, CP_H_CHANGE)] = 0u;
            pageSide[CpSideWord(slot, CP_H_WAKE)] = wake & CP_WAKE_DEPOSIT;
        } else if (resume) {
            pageSide[CpSideWord(slot, CP_H_FLAGS)] = stepFlags | CP_FLAG_JUST_WOKE;
            pageSide[CpSideWord(slot, CP_H_WAKE)] = wake & CP_WAKE_DEPOSIT;
        } else {
            if (stepFlags != pageFlags)
                pageSide[CpSideWord(slot, CP_H_FLAGS)] = stepFlags;

            // 起きて進むページが読んだ要求(コマンド・速い流れの印)を消す(T-1663。消さないとコマンドの後ずっと時間幅 1 のまま・
            // 眠る段の静かの数えも始まらなかった)。速い流れの印はこのティックの Apply が測り直す。
            // コマンドは眠る段の静かな窓を初めから数え直す(前の形 = 要求が残る間は静かでない、の 1 回分)
            const uint consumed = wake & (CP_WAKE_COMMAND | LQ_WAKE_FAST_BITS);
            if (!asleep && !waiting && consumed != 0u) {
                pageSide[CpSideWord(slot, CP_H_WAKE)] = wake & ~consumed;
                if ((consumed & CP_WAKE_COMMAND) != 0u)
                    pageSide[CpSideWord(slot, CP_H_QUIET)] = 0u;
            }
        }

        if (wakeNow || resume || (!asleep && !waiting && (wake & CP_WAKE_DEPOSIT) != 0u)) {
            uint at = 0;
            InterlockedAdd(g_wakeCount, 1u, at);
            awakeList[3u * poolPages + at] = entry;
        }
    }

    GroupMemoryBarrierWithGroupSync();
    if (thread.x == 0u)
        listArgs.Store3(48u, uint3(g_wakeCount, 1u, 1u));
}

// --- 起きたページを整える・預かりを配る(T-1535 4 本目・ADR-0628。1 グループ = 起こす一覧の 1 ページ・LqWakeList の直後)---
// 読みのページ(眠っていたページは読みと書きが同じ。書きは Settle・Velocity が全部書く)へ:
// ① 起きたばかりのページは速さのスクラッチを面 E へ写す(眠る時の逆。中の面はスクラッチ = 凍った面 E なので同じ値に戻り、
//    起きた隣と接する + 側の面だけ、眠っている間に起きた隣が計算した新しい速さになる = 境の面の運動量を失わない)。
// ② 眠っていた間に起きた隣が面 face の預かり(CP_FACE_LIQUID。i32 の和)へ入れた量を、そのページのセルへ置かれ方で配る:
// 入れる時(正)は面の層から内へ・層の中は下から(縦の面は下の層から)、まず満ち(LQ_FULL)まで、次に u16 の上限まで
// (満ちを超えた分は次の Settle が柱の上へ運ぶ = 溢れと同じ)。取る時(負)は面の層から内へ・層の中は上から(縦の面は上の層から)。
// 配れた量だけ預かりから引く(量の帳簿 = セル + 預かり は厳密)。入れ残しがあれば預かりの印を残して次のティックにまた配る
// (取り残しは預かりに残して次に起きた時に配る)
groupshared uint g_wakeWaveSums[LQ_WAKE_GROUP / 4u];
groupshared uint g_wakeRemaining;
groupshared uint g_wakeKeep;  // 入れ残しがある(預かりの印を残す)

// 面 face の第 layer 層(0 = 面の層)の order 番目のセル(ページの中の位置)。fill = 入れる(層の中は下から)/ 取る(上から)
uint3 WakeCellOf(uint face, uint layer, uint order, bool fill) {
    const uint axis = face % 3u;
    const bool plus = face < 3u;
    const uint row = order >> 3u;
    const uint column = order & 7u;
    const uint height = fill ? row : 7u - row;
    const uint depth = plus ? 7u - layer : layer;
    if (axis == 0u)
        return uint3(depth, height, column);
    if (axis == 2u)
        return uint3(column, height, depth);

    return uint3(column, fill ? layer : 7u - layer, row);  // 縦の面: 層は下から(入れる)/ 上から(取る)
}

// 64 スレッドの前置和(含む)。全体の和は g_wakeWaveSums を足して返す
uint WakePrefix(uint value, uint thread, out uint total) {
    const uint laneCount = WaveGetLaneCount();
    const uint wave = thread / laneCount;
    const uint inclusive = WavePrefixSum(value) + value;
    if (WaveGetLaneIndex() == laneCount - 1u || thread == LQ_WAKE_GROUP - 1u)
        g_wakeWaveSums[wave] = inclusive;
    GroupMemoryBarrierWithGroupSync();

    uint before = 0;
    total = 0;
    for (uint other = 0; other < (LQ_WAKE_GROUP + laneCount - 1u) / laneCount; ++other) {
        const uint sum = g_wakeWaveSums[other];
        before += other < wave ? sum : 0u;
        total += sum;
    }

    GroupMemoryBarrierWithGroupSync();  // 次の呼びが g_wakeWaveSums を書き換える前に
    return before + inclusive;
}

// 面の 1 層の 1 段(横の面 = 同じ高さの 8 セル・縦の面 = 層の 64 セル)を 1 回: 各セルの入る余地(入れる)/ 持つ量(取る)に比例して配る。
// 配った量を返す。段の余地の和が残りより小さければ全部を満たす。そうでなければ 余地 × 残り ÷ 和 の切り捨てを配り、
// 端数(段のセルの数より少ない)は前置和の順に 1 ずつ(整数だけ = 量は厳密・順に依らない)。
// 段ごとに比例で配る訳(T-1663): 層の 64 セルを前置和の順に満たすと、預かりが面の端の列(z = 0 など)の水面に寄り、
// 時間幅の段の位相の境目で横の偏り = 波が育った(W-2 の水路の跳ね返り。CPU の試作は列の偏りを持たない)
uint WakeRow(uint slot, uint face, uint layer, uint row, uint cap, bool fill, uint remaining, uint thread) {
    const uint cell = slot * LQ_PAGE_CELLS + LocalIndex(WakeCellOf(face, layer, thread, fill));
    uint2 ids = pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_A, 8u));
    uint4 amounts = pagesRead.Load4(PlaneAddress(cell, LQ_PLANE_B, 16u));
    const bool solid = wallId != 0 && IdAt(ids, 0) == wallId;
    const bool inRow = face % 3u == 1u || (thread >> 3u) == row;
    const uint liquid = LiquidIn(ids, amounts);
    const uint room = solid || !inRow ? 0u : (fill ? (liquid < cap ? cap - liquid : 0u) : liquid);
    uint total = 0;
    WakePrefix(room, thread, total);
    if (total == 0u)  // 段で同じ値 = グループで揃って返る
        return 0u;

    uint share = room;
    if (remaining < total) {
        const uint base = (uint)(((uint64_t)remaining * room) / total);
        uint given = 0;
        WakePrefix(base, thread, given);
        const uint mark = room > base ? 1u : 0u;
        uint marks = 0;
        const uint order = WakePrefix(mark, thread, marks);
        share = base + (mark != 0u && order <= remaining - given ? 1u : 0u);
    }

    if (share != 0u) {
        SetLiquid(ids, amounts, fill ? liquid + share : liquid - share, false);
        pagesRead.Store2(PlaneAddress(cell, LQ_PLANE_A, 8u), ids);
        pagesRead.Store4(PlaneAddress(cell, LQ_PLANE_B, 16u), amounts);
    }

    return min(total, remaining);
}

// ① 起きたばかりのページ: 速さのスクラッチ(f32)を面 E(f16・印はそのまま)へ
void VelocityToFaces(uint slot, uint thread) {
    for (uint local = thread; local < LQ_PAGE_CELLS; local += LQ_WAKE_GROUP) {
        const uint cell = slot * LQ_PAGE_CELLS + local;
        const uint address = PlaneAddress(cell, LQ_PLANE_E, 8u);
        const uint2 e = pagesRead.Load2(address);
        const uint bitsX = ToHalfNearest(LoadVelocity(cell, 0));
        const uint bitsY = ToHalfNearest(LoadVelocity(cell, 1));
        const uint bitsZ = ToHalfNearest(LoadVelocity(cell, 2));
        pagesRead.Store2(address, uint2(bitsX | (bitsY << 16u), bitsZ | (e.y & 0xFFFF0000u)));
    }
}

[numthreads(LQ_WAKE_GROUP, 1, 1)] void LqWake(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const uint slot = SlotOfEntry(awakeList[3u * poolPages + group.x]);
    const uint pageFlags = pageSide[CpSideWord(slot, CP_H_FLAGS)];
    if ((pageFlags & CP_FLAG_JUST_WOKE) != 0u && (flags & LQ_FLAG_VELOCITY_F32) == 0u)
        VelocityToFaces(slot, thread.x);  // f32 で持ち越す比べの時はスクラッチが状態なのでそのまま
    GroupMemoryBarrierWithGroupSync();    // 全部のスレッドが印を読んでから消す
    if (thread.x == 0u) {
        g_wakeKeep = 0u;
        pageSide[CpSideWord(slot, CP_H_FLAGS)] = pageFlags & ~CP_FLAG_JUST_WOKE;
    }

    for (uint face = 0; face < CP_FACES; ++face) {
        const uint word = CpDepositWord(slot, face, CP_FACE_LIQUID);
        const uint bits = pageSide[word];  // 全部のスレッドが同じ値(このパスでほかに書く者はいない)
        if (bits == 0u)
            continue;

        const bool fill = (bits & 0x80000000u) == 0u;
        if (thread.x == 0u)
            g_wakeRemaining = fill ? bits : 0u - bits;
        GroupMemoryBarrierWithGroupSync();

        for (uint round = 0; round < (fill ? 2u : 1u); ++round) {
            const uint cap = round == 0u ? LQ_FULL : LQ_HOLD_MAX;
            for (uint layer = 0; layer < 8u; ++layer) {
                for (uint row = 0; row < (face % 3u == 1u ? 1u : 8u); ++row) {
                    const uint remaining = g_wakeRemaining;
                    if (remaining == 0u)
                        break;

                    const uint given = WakeRow(slot, face, layer, row, cap, fill, remaining, thread.x);
                    if (thread.x == 0u)
                        g_wakeRemaining = remaining - given;
                    GroupMemoryBarrierWithGroupSync();
                }
            }
        }

        if (thread.x == 0u) {
            const uint left = g_wakeRemaining;
            pageSide[word] = fill ? left : 0u - left;
            g_wakeKeep = g_wakeKeep | (fill && left != 0u ? 1u : 0u);
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (thread.x == 0u && g_wakeKeep == 0u)
        InterlockedAnd(pageSide[CpSideWord(slot, CP_H_WAKE)], ~CP_WAKE_DEPOSIT);
}

    // --- ② 予測: 摩擦・圧の外の縦の面は重さで落ちる・閉じた面は 0 ---
    [numthreads(LQ_PAGE_CELLS, 1, 1)] void LqPredict(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const bool unknownSelf = IsUnknown(self.cell, self.p, self.level);
    // 進む幅(T-1623): 摩擦と重さは面の時間幅の分。レベルをまたぐ面を持つページは時間幅 1(B-8 まで)= 境目の面は自分の幅
    const uint ownTicks = PageStepTicks(self.slot);
    float speeds[3];

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        const LqPair pair = PairPlus(self.cell, self.p, self.level, axis);
        const uint ticks = FaceStepTicks(self.cell, self.cell, pair.cellB);
        // 長い側の境目の Neumann(T-1663): 持ち主が最後に計算した速さのまま(摩擦も重さも足さない)
        const bool fixedSpeed = NeumannFace(self.cell, self.cell, pair.cellB);
        float speed = fixedSpeed ? StateVelocity(self.cell, axis) : StateVelocity(self.cell, axis) * DampOver(ticks);
        if (!pair.open)
            speed = PlusBoundary(self, axis) ? speed : 0.0f;
        else if (axis == 1u && !fixedSpeed && !unknownSelf && !IsUnknown(pair.cellB, pair.pointB, pair.level))
            speed -= LQ_G * StepSeconds(ticks);

        speeds[axis] = speed;
    }

    velocity.Store3(self.cell * 12u, asuint(float3(speeds[0], speeds[1], speeds[2])));

    [unroll] for (uint boundaryAxis = 0; boundaryAxis < 3u; boundaryAxis += 2u) {
        if (MinusBoundary(self, boundaryAxis))
            velocity.Store(MinusVelocityAddress(self.cell, boundaryAxis),
                           asuint(StateMinusVelocity(self.cell, self.p, boundaryAxis) * DampOver(ownTicks)));
    }

    // − 側の隣がスリープした面(隣の + 側の面。T-1535): 起きたこのセルが隣の凍った面 E から予測し、隣のスクラッチへ(この面を書くのはこのセルだけ)
    // 内側の版(LQ_NEAR_ASLEEP = false)はコンパイルで消える
    [unroll] for (uint minusAxis = 0; minusAxis < 3u; ++minusAxis) {
        if (!LQ_NEAR_ASLEEP || !OnMinusPageEdge(self.p, minusAxis))
            continue;  // − 側の隣が同じページ = 起きている(T-1535 2 本目: 縁のセルだけ隣を探す)

        const LqPair minus = PairMinus(self.cell, self.p, self.level, minusAxis);
        if (!minus.open || !AsleepFrom(self.cell, minus.cellA))
            continue;

        if (NeumannFace(self.cell, minus.cellA, self.cell)) {  // 長い側の境目の Neumann(T-1663): 持ち主の速さのまま
            velocity.Store(minus.cellA * 12u + minusAxis * 4u, asuint(StateVelocity(minus.cellA, minusAxis)));
            continue;
        }

        float speed = StateVelocity(minus.cellA, minusAxis) * DampOver(ownTicks);
        if (minusAxis == 1u && !IsUnknown(minus.cellA, minus.pointA, minus.level) && !unknownSelf)
            speed -= LQ_G * StepSeconds(ownTicks);

        velocity.Store(minus.cellA * 12u + minusAxis * 4u, asuint(speed));
    }
}

// 境目の面の行の項(T-1544。係数は置かずに両側が計算し直す = RowOf の BoundaryRow と同じ値)
void BoundaryAssemble(LqThread self, inout float diag, inout uint diagSum, inout float rhs, inout float divergence) {
    [unroll] for (uint axis = 0; axis < 3u; axis += 2u) {
        [unroll] for (uint side = 0; side < 2u; ++side) {
            const bool plus = side == 0u;
            if (!NeedsBoundary(self.p, self.level, axis, plus))
                continue;

            for (uint k = 0; k < 5u; ++k) {
                const LqFaceRef face = BoundaryAt(self.cell, self.p, self.level, axis, plus, k);
                if (!face.found)
                    continue;

                const LqFace shape = BoundaryShape(face);
                const float coef = BoundaryCoef(face, shape) * (float)FaceStepTicks(self.cell, face.cellA, face.cellB);
                const float flux = face.weight * BoundarySpeed(face);
                diag += coef;
                diagSum += CoefBits(coef);
                rhs += shape.ghost ? coef * shape.surface : 0.0f;
                divergence += plus ? flux : -flux;
            }
        }
    }
}

// --- L1a 組み立て: 係数・対角・右辺(r に)・暖めた始まりの P = g η + 面 C のずれ ---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqAssemble(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const bool unknownSelf = IsUnknown(self.cell, self.p, self.level);
    const float scale = LevelScale(self.level);  // 係数の倍率 2^L(レベル 0 は 1)
    const float area = scale * scale;            // 同じレベルの面の面積 ÷ cellEdge²
    uint plusBits[3] = {0, 0, 0};
    uint diagSum = 0;
    float diag = 0;
    float rhs = 0;
    float divergence = 0;

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        const LqPair plus = PairPlus(self.cell, self.p, self.level, axis);
        if (plus.open) {
            const LqFace face = FaceOf(plus, axis);
            // 行列の重み = 面の係数 × 面の時間幅(ADR-0632 の 2。面の両側で同じ値 = 対称。T-1623)
            // 長い側の境目の Neumann(T-1663)は行列の外・右辺の項なし(係数 0)。発散には固定の速さで入る
            const float coef = NeumannFace(self.cell, self.cell, plus.cellB)
                                   ? 0.0f
                                   : face.coef * scale * (float)FaceStepTicks(self.cell, self.cell, plus.cellB);
            // スリープした隣は行列の外: 係数を置かず、両側が未知数なら隣の固定の P を右辺へ(T-1535・T-1454 §6)
            const bool frozen = AsleepFrom(self.cell, plus.cellB);
            plusBits[axis] = face.pressure && !frozen ? CoefBits(coef) : 0u;
            if (unknownSelf) {
                divergence += LoadVelocity(self.cell, axis) * area;
                diag += coef;
                diagSum += face.pressure ? CoefBits(coef) : 0u;
                rhs += face.ghost ? coef * face.surface : 0;
                rhs += frozen && face.pressure && !face.ghost ? coef * FrozenPressure(plus.cellB) : 0;
            }
        }

        const LqPair minus = PairMinus(self.cell, self.p, self.level, axis);
        // スリープした − 側の隣の + 側の係数(RowOf が隣から読む)を 0 に = 行列の外。係数の並びはティックごとのスクラッチで、
        // スリープしたページの分は前に起きていた時の値(Apply が運んだ速さ)が残っている。RowOf が隣の見出しを読まずに済む(T-1535 2 本目)
        if (OnMinusPageEdge(self.p, axis) && AsleepFrom(self.cell, minus.cellA))
            ZeroPlusCoefficient(minus.cellA, axis);
        if (minus.open && unknownSelf) {
            const LqFace face = FaceOf(minus, axis);
            const float coef = NeumannFace(self.cell, minus.cellA, self.cell)
                                   ? 0.0f
                                   : face.coef * scale * (float)FaceStepTicks(self.cell, minus.cellA, self.cell);
            divergence -= LoadVelocity(minus.cellA, axis) * area;
            diag += coef;
            diagSum += CoefBits(coef);
            rhs += face.ghost ? coef * face.surface : 0;
            rhs += AsleepFrom(self.cell, minus.cellA) && face.pressure && !face.ghost
                       ? coef * FrozenPressure(minus.cellA)
                       : 0;
        }
    }

    if (unknownSelf)
        BoundaryAssemble(self, diag, diagSum, rhs, divergence);

    coefficients[self.cell] = uint4(plusBits[0], plusBits[1], plusBits[2], unknownSelf ? DiagBits(diag, diagSum) : 0u);
    // 天井の下に持った溢れは発散の目標(出す速さの和)にして押し出す(T-1526)
    const float target = OverfillSpeed(LiquidOf(self.cell), self.edge, PageStepTicks(self.slot)) * area;
    residual[self.cell] = unknownSelf ? ToVec(rhs - (divergence - target) * cellEdge / LQ_DT) : 0;
    const float warm = LQ_G * etaRun[self.cell] + WarmOf(self.cell);
    pressure[self.cell] = unknownSelf ? ToVec(warm) : 0;
}

// 境目の面の隣の項の和(T-1544。係数は BoundaryAssemble と同じ関数で計算し直す)
LqSum BoundaryRow(uint cell, int3 p, uint level, uint axis, bool plus, bool useDirection) {
    LqSum sum = 0;
    if (axis == 1u)
        return sum;

    for (uint k = 0; k < 5u; ++k) {
        const LqFaceRef face = BoundaryAt(cell, p, level, axis, plus, k);
        if (!face.found)
            continue;

        const uint bits = CoefBits(BoundaryCoef(face, BoundaryShape(face)) *
                                   (float)FaceStepTicks(cell, face.cellA, face.cellB));
        const uint other = plus ? face.cellB : face.cellA;
        if (bits != 0u) {
            const LqVec value = useDirection ? preconditioned[other] + Scale(BetaOf(), directionOld[other])
                                             : pressure[other];
            sum += CoefOf(bits) * value;
        }
    }

    return sum;
}

// A の行(隣は 1 セルの縁。− 側の係数は隣のセルが持つ。同じレベルの隣が無い横の面はレベルをまたぐ面)
LqSum RowOf(uint cell, int3 p, uint level, uint4 coef, LqVec self, bool useDirection) {
    LqSum sum = CoefOf(coef.w) * self;

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        // スリープした隣との面の係数は Assemble が 0 にした(行列の外。T-1535)= 隣の見出しを読まない
        const uint plus = CellAt(p + AxisStep(axis), level);
        if (plus != LQ_NONE && coef[axis] != 0u) {
            const LqVec other = useDirection ? preconditioned[plus] + Scale(BetaOf(), directionOld[plus])
                                             : pressure[plus];
            sum -= CoefOf(coef[axis]) * other;
        }

        const uint minus = CellAt(p - AxisStep(axis), level);
        if (minus != LQ_NONE) {
            const uint bits = coefficients[minus][axis];
            if (bits != 0u) {
                const LqVec other = useDirection ? preconditioned[minus] + Scale(BetaOf(), directionOld[minus])
                                                 : pressure[minus];
                sum -= CoefOf(bits) * other;
            }
        }
    }

    // 境目の面は軸の回しの外で(中に置くと回しが展開されず coef[axis] が局所の配列になった = dxil_alloca_check)
    [unroll] for (uint boundaryAxis = 0; boundaryAxis < 3u; boundaryAxis += 2u) {
        [unroll] for (uint side = 0; side < 2u; ++side) {
            if (NeedsBoundary(p, level, boundaryAxis, side == 0u))
                sum -= BoundaryRow(cell, p, level, boundaryAxis, side == 0u, useDirection);
        }
    }

    return sum;
}

// --- L1b 残差 r = b − A x・z = M⁻¹ r(ページの縦 8)・r·z ---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqResidual(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const uint4 coef = coefficients[self.cell];
    LqVec r = 0;
    if (coef.w != 0u)
        r = residual[self.cell] - MatrixRow(RowOf(self.cell, self.p, self.level, coef, pressure[self.cell], false));

    directionOld[self.cell] = 0;
    const float zValue = PagePrecondition(thread.x, FromVec(r), coef);  // グループの全スレッドで呼ぶ(バリア)
    const LqVec z = coef.w != 0u ? ToVec(zValue) : 0;

    residual[self.cell] = r;
    preconditioned[self.cell] = z;
    PageSum(thread.x, self.slot, coef.w != 0u ? Dot(r, z) : 0);
}

    // --- L2 向き d = z + β d_old・q = A d・d·q ---
    [numthreads(LQ_PAGE_CELLS, 1, 1)] void LqDirection(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const uint4 coef = coefficients[self.cell];
    LqVec partial = 0;
    if (coef.w != 0u) {
        const LqVec d = preconditioned[self.cell] + Scale(BetaOf(), directionOld[self.cell]);
        const LqVec q = MatrixRow(RowOf(self.cell, self.p, self.level, coef, d, true));
        directionNew[self.cell] = d;
        product[self.cell] = q;
        partial = Dot(d, q);
    } else {
        directionNew[self.cell] = 0;
        product[self.cell] = 0;
    }

    PageSum(thread.x, self.slot, partial);
}

// --- L3 更新 x += α d・r −= α q・z = M⁻¹ r(ページの縦 8)・r·z ---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqUpdate(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const uint4 coef = coefficients[self.cell];
    LqVec r = 0;
    if (coef.w != 0u) {
        pressure[self.cell] += Scale(AlphaOf(), directionNew[self.cell]);
        r = residual[self.cell] - Scale(AlphaOf(), product[self.cell]);
        residual[self.cell] = r;
    }

    const float zValue = PagePrecondition(thread.x, FromVec(r), coef);
    const LqVec z = coef.w != 0u ? ToVec(zValue) : 0;
    preconditioned[self.cell] = z;
    PageSum(thread.x, self.slot, coef.w != 0u ? Dot(r, z) : 0);
}

    // --- R 集め: 部分和をページの番号の順に 1 グループで(reduceMode 0 = 初めの rz・1 = α・2 = β・3 = 最後の rz を記録)---
    [numthreads(LQ_REDUCE_GROUP, 1, 1)] void LqReduce(uint3 thread : SV_GroupThreadID) {
    const uint index = thread.x;
    LqVec value = 0;
    for (uint item = index; item < poolPages; item += LQ_REDUCE_GROUP)
        value += partials[item];

    s_sum[index] = value;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint width = LQ_REDUCE_GROUP / 2u; width > 0u; width >>= 1u) {
        if (index < width)
            s_sum[index] += s_sum[index + width];

        GroupMemoryBarrierWithGroupSync();
    }

    if (index != 0u)
        return;

    const LqVec total = s_sum[0];
    if (reduceMode == 0u)
        scalars.Store(16, asuint((float)total));
    if (reduceMode == 3u) {
        scalars.Store(20, asuint((float)total));
        return;
    }
#if LIQUID_SOLVE_INT64
    const int64_t previous = scalars.Load<int64_t>(0);
    if (reduceMode == 0u) {
        scalars.Store<int64_t>(0, total);
        scalars.Store(12, 0u);
    } else if (reduceMode == 1u) {
        const float alpha = total > 0 ? (float)previous / (float)total : 0.0f;
        scalars.Store(8, (uint)(int)(alpha * 65536.0f));
    } else {
        const float beta = previous > 0 ? (float)total / (float)previous : 0.0f;
        scalars.Store<int64_t>(0, total);
        scalars.Store(12, (uint)(int)(beta * 65536.0f));
    }
#else
    const float previous = asfloat(scalars.Load(0));
    if (reduceMode == 0u) {
        scalars.Store(0, asuint(total));
        scalars.Store(8, asuint(0.0f));
    } else if (reduceMode == 1u) {
        scalars.Store(4, asuint(total > 1e-30f ? previous / total : 0.0f));
    } else {
        scalars.Store(0, asuint(total));
        scalars.Store(8, asuint(previous > 1e-30f ? total / previous : 0.0f));
    }
#endif
}

// --- L4 面の速さ: 圧の面は P の差・圧の外の横の面は水面の傾き(濡れていれば)・圧の外の縦の面は上が濡れていず下が満ちていなければ 0 ---
// frozen = cell がスリープしたページ(呼ぶ側が同じレベルなら AsleepFrom・レベルをまたぐなら AsleepAcross で。T-1535 2 本目)
float PressureAt(uint cell, bool unknown, LqFace face, bool frozen) {
    if (!unknown)
        return face.surface;

    return frozen ? FrozenPressure(cell) : FromVec(pressure[cell]);
}

// 境目の面の新しい速さ(L4。中心の間 d = distance × cellEdge =(dx細 + dx粗)/ 2。式は同じレベルの面と同じ)
float BoundaryNewSpeed(LqFaceRef face, float speed, uint awake) {
    const bool unknownA = IsUnknown(face.cellA, face.pointA, face.levelA);
    const bool unknownB = IsUnknown(face.cellB, face.pointB, face.levelB);
    const LqFace shape = BoundaryShape(face);
    const float distance = face.distance * cellEdge;
    const float seconds = StepSeconds(FaceStepTicks(awake, face.cellA, face.cellB));
    if (shape.pressure) {
        const float difference = PressureAt(face.cellB, unknownB, shape, unknownB && AsleepAcross(face.cellB)) -
                                 PressureAt(face.cellA, unknownA, shape, unknownA && AsleepAcross(face.cellA));
        return speed - seconds * difference * shape.coef / distance;
    }

    const bool wet = IsWet(LiquidOf(face.cellA), EdgeOf(face.levelA)) ||
                     IsWet(LiquidOf(face.cellB), EdgeOf(face.levelB));
    const float slope = etaRun[face.cellB] - etaRun[face.cellA];
    return wet ? speed - seconds * LQ_G * slope / distance : 0.0f;
}

// 細かいセルの − 側の境目の面の速さを B-2(f16)とスクラッチへ(このセルだけが書く)
void MinusBoundaryVelocity(LqThread self, bool keepF32) {
    [unroll] for (uint axis = 0; axis < 3u; axis += 2u) {
        if (!NeedsBoundary(self.p, self.level, axis, false))
            continue;

        const LqFaceRef face = BoundaryAt(self.cell, self.p, self.level, axis, false, 0u);
        if (!face.found)
            continue;

        const float speed = BoundaryNewSpeed(face, LoadMinusVelocity(self.cell, axis), self.cell);
        const uint bits = ToHalfNearest(speed);
        const uint address = MinusFaceAddress(self.cell, self.p, axis);
        pageStore[address] = (pageStore[address] & 0xFFFFu) | (bits << 16u);
        velocity.Store(MinusVelocityAddress(self.cell, axis), asuint(keepF32 ? speed : f16tof32(bits)));
    }
}

uint2 PackFaces(float3 v, uint marks) {
    return uint2(ToHalfNearest(v.x) | (ToHalfNearest(v.y) << 16u), ToHalfNearest(v.z) | (marks << 16u));
}

// 同じレベルの面(a の + 側)の新しい速さ(L4)。閉じた面は 0
float NewFaceSpeed(LqPair pair, uint axis, float speed, float edge, uint awake) {
    if (!pair.open)
        return 0.0f;
    if (NeumannFace(awake, pair.cellA, pair.cellB))
        return speed;  // 長い側の境目の Neumann(T-1663): 予測の固定の速さのまま

    const bool unknownA = IsUnknown(pair.cellA, pair.pointA, pair.level);
    const bool unknownB = IsUnknown(pair.cellB, pair.pointB, pair.level);
    const LqFace face = FaceOf(pair, axis);
    const float seconds = StepSeconds(FaceStepTicks(awake, pair.cellA, pair.cellB));  // 面の時間幅(T-1623)
    if (face.pressure) {
        const float difference = PressureAt(pair.cellB, unknownB, face, unknownB && AsleepFrom(awake, pair.cellB)) -
                                 PressureAt(pair.cellA, unknownA, face, unknownA && AsleepFrom(awake, pair.cellA));
        return speed - seconds * difference * face.coef / edge;
    }
    if (axis != 1u) {
        const bool wet = IsWet(LiquidOf(pair.cellA), edge) || IsWet(LiquidOf(pair.cellB), edge);
        const float slope = etaRun[pair.cellB] - etaRun[pair.cellA];
        return wet ? speed - seconds * LQ_G * slope / edge : 0.0f;
    }

    return !IsWet(LiquidOf(pair.cellB), edge) && LiquidOf(pair.cellA) < LQ_FULL ? 0.0f : speed;
}

// − 側の隣がスリープした面(T-1535): 新しい速さを隣のスクラッチへ(状態の面 E は凍ったまま = 書かない)。
// 凍った値から LQ_WAKE_SPEED を超えて変わったら隣にウェイクの要求
void MinusFrozenVelocity(LqThread self, bool keepF32) {
    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        if (!LQ_NEAR_ASLEEP || !OnMinusPageEdge(self.p, axis))
            continue;  // − 側の隣が同じページ = 起きている

        const LqPair minus = PairMinus(self.cell, self.p, self.level, axis);
        if (!minus.open || !AsleepFrom(self.cell, minus.cellA))
            continue;

        const float speed = NewFaceSpeed(minus, axis, LoadVelocity(minus.cellA, axis), self.edge, self.cell);
        const float kept = keepF32 ? speed : f16tof32(ToHalfNearest(speed));
        velocity.Store(minus.cellA * 12u + axis * 4u, asuint(kept));
        if (abs(kept - StateVelocity(minus.cellA, axis)) > LQ_WAKE_SPEED)
            RequestWake(minus.cellA >> 9u, CP_WAKE_NEIGHBOR);
    }
}

[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqVelocity(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    float speeds[3];

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        const LqPair pair = PairPlus(self.cell, self.p, self.level, axis);
        speeds[axis] = NewFaceSpeed(pair, axis, LoadVelocity(self.cell, axis), self.edge, self.cell);
    }

    // 細かいセルの + 側の境目の面(持ち主 = このセル。T-1544)
    [unroll] for (uint boundaryAxis = 0; boundaryAxis < 3u; boundaryAxis += 2u) {
        if (!NeedsBoundary(self.p, self.level, boundaryAxis, true))
            continue;

        const LqFaceRef face = BoundaryAt(self.cell, self.p, self.level, boundaryAxis, true, 0u);
        if (face.found)
            speeds[boundaryAxis] = BoundaryNewSpeed(face, LoadVelocity(self.cell, boundaryAxis), self.cell);
    }

    // 状態は f16(面 E)。移しはスクラッチを読むので、f16 の時は丸めた値をスクラッチにも置く(面の両側が同じ値)
    const uint2 e = pagesRead.Load2(PlaneAddress(self.cell, LQ_PLANE_E, 8u));
    const uint2 packed = PackFaces(float3(speeds[0], speeds[1], speeds[2]), e.y >> 16u);
    pagesWrite.Store2(PlaneAddress(self.cell, LQ_PLANE_E, 8u), packed);
    const bool keepF32 = (flags & LQ_FLAG_VELOCITY_F32) != 0u;
    const float3 kept = keepF32 ? float3(speeds[0], speeds[1], speeds[2])
                                : float3(f16tof32(HalfBitsAt(packed, 0)), f16tof32(HalfBitsAt(packed, 1)),
                                         f16tof32(HalfBitsAt(packed, 2)));
    velocity.Store3(self.cell * 12u, asuint(kept));
    MinusBoundaryVelocity(self, keepF32);
    MinusFrozenVelocity(self, keepF32);

    // 面 C: 液体の P の暖めた始まり(静水からのずれ)を f16 で。ほかの欄と面 D はそのまま写す
    const uint2 c = pagesRead.Load2(PlaneAddress(self.cell, LQ_PLANE_C, 8u));
    const bool unknownSelf = IsUnknown(self.cell, self.p, self.level);
    const float warm = unknownSelf ? FromVec(pressure[self.cell]) - LQ_G * etaRun[self.cell] : 0.0f;
    const uint warmBits = ToHalfNearest(warm);
    pagesWrite.Store2(PlaneAddress(self.cell, LQ_PLANE_C, 8u), uint2((c.x & 0xFFFFu) | (warmBits << 16u), c.y));
    pagesWrite.Store2(PlaneAddress(self.cell, LQ_PLANE_D, 8u),
                      pagesRead.Load2(PlaneAddress(self.cell, LQ_PLANE_D, 8u)));

    // 静かの判定: P のずれの変わり(T-1535 3 本目)
    if (SleepOn())
        NoteChange(self.slot, ChangeOf(f16tof32(warmBits) - f16tof32(c.x >> 16u), LQ_SLEEP_EPS_PRESSURE));
}

// --- レベルをまたぐ面を数える(T-1536: 隣の探し方を両側から確かめる計器。面はまだ閉じている = T-1544 で式に入れる)---
// 同じレベルの隣が無い面だけ探す(一様な輪ではレベル ±1 が無いので探しはすぐ終わる)
void CountBoundaryFaces(LqThread self) {
    if (IsSolid(self.cell))
        return;

    uint fromFine = 0;
    uint fromCoarse = 0;
    uint missing = 0;

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        [unroll] for (uint side = 0; side < 2u; ++side) {
            const bool plus = side == 0u;
            const int3 neighbor = plus ? self.p + AxisStep(axis) : self.p - AxisStep(axis);
            if (CellAt(neighbor, self.level) != LQ_NONE)
                continue;

            const LqFaceRef coarse = CoarseFace(self.cell, self.p, self.level, axis, plus);
            fromFine += BoundaryOpen(coarse) ? 1u : 0u;
            missing += BoundaryOpen(coarse) && !BoundaryUsable(coarse) ? 1u : 0u;
            [unroll] for (uint sub = 0; sub < 4u; ++sub)
                fromCoarse += BoundaryOpen(FineFace(self.cell, self.p, self.level, axis, plus, sub)) ? 1u : 0u;
        }
    }

    if (fromFine != 0u)
        InterlockedAdd(stats[4], fromFine);
    if (fromCoarse != 0u)
        InterlockedAdd(stats[5], fromCoarse);
    if (missing != 0u)
        InterlockedAdd(stats[6], missing);
}

// 境目の面で出る量(出し手 = このセルの勘定の単位。T-1544)
uint BoundaryOutflow(LqThread self) {
    uint total = 0;

    [unroll] for (uint axis = 0; axis < 3u; axis += 2u) {
        [unroll] for (uint side = 0; side < 2u; ++side) {
            const bool plus = side == 0u;
            if (!NeedsBoundary(self.p, self.level, axis, plus))
                continue;

            for (uint k = 0; k < 5u; ++k) {
                const LqFaceRef face = BoundaryAt(self.cell, self.p, self.level, axis, plus, k);
                if (!face.found)
                    continue;

                const LqTransfer transfer = BoundaryTransferOf(face, self.cell);
                if (transfer.upward == plus)
                    total += transfer.amount * BoundaryUnits(face, plus);
            }
        }
    }

    return total;
}

// 境目の面で入る・出る量をこのセルの勘定の単位で next に当てる(T-1544)
uint BoundaryApply(LqThread self, uint next) {
    [unroll] for (uint axis = 0; axis < 3u; axis += 2u) {
        [unroll] for (uint side = 0; side < 2u; ++side) {
            const bool plus = side == 0u;
            if (!NeedsBoundary(self.p, self.level, axis, plus))
                continue;

            for (uint k = 0; k < 5u; ++k) {
                const LqFaceRef face = BoundaryAt(self.cell, self.p, self.level, axis, plus, k);
                if (!face.found)
                    continue;

                const LqTransfer transfer = BoundaryTransferOf(face, self.cell);
                const uint units = BoundaryScaled(transfer, face) * BoundaryUnits(face, plus);
                next = transfer.upward == plus ? next - units : next + units;
            }
        }
    }

    return next;
}

// --- ③ 出る合計 ---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqOutflow(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const uint scale = UnitScale(self.cell, self.level);  // 勘定の単位(端数を持つ粗いセル = 細かい単位)
    uint total = 0;

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        const LqPair plus = PairPlus(self.cell, self.p, self.level, axis);
        if (plus.open) {
            const LqTransfer transfer = TransferOf(plus, axis, self.cell);
            total += transfer.upward ? transfer.amount * scale : 0u;
        }

        const LqPair minus = PairMinus(self.cell, self.p, self.level, axis);
        if (minus.open) {
            const LqTransfer transfer = TransferOf(minus, axis, self.cell);
            total += transfer.upward ? 0u : transfer.amount * scale;
        }
    }

    outflowTotal[self.cell] = total + BoundaryOutflow(self);
    CountBoundaryFaces(self);
}

// 速い流れで細かくする(T-1663・ADR-0652): このセルの面の速さの最大 speed で、時間幅 2^j の 1 ステップに動く距離 ÷ 辺が
// 閾値を超える j の印をページのウェイクの要求の語へ(ウェーブで OR してから 1 回。LqWakeList が時間幅の上限にして消す)
void NoteFastFlow(LqThread self, float speed) {
    if (!MultirateOn())
        return;

    const float perTick = speed * LQ_DT / self.edge;
    uint tooCoarse = 0u;

    [unroll] for (uint exponent = 1u; exponent <= LQ_STEP_LOG2_MAX; ++exponent)
        tooCoarse |= perTick * (float)(1u << exponent) > RefineCourant() ? 1u << exponent : 0u;

    const uint bits = WaveActiveBitOr(tooCoarse << LQ_WAKE_FAST_SHIFT);
    if (WaveIsFirstLane() && bits != 0u)
        InterlockedOr(pageSide[CpSideWord(self.slot, CP_H_WAKE)], bits);
}

// 時間幅の段(T-1663・ADR-0652): + 側の隣が窓の途中で待つ時間幅の長いページ(次に進む時にこの面を Neumann で読む = NeumannFace)の面は
// 移流しない(解いた速さのまま)。待つ隣が Neumann の固定の速さとして読む値を、このステップで動かした量(解いた速さで数えた)と揃える
// (移流した値を読ませると、隣の発散が受け取った量と食い違い、位相の組の境目で波が育った = W-2 の水路の測り)。
// 同じ時間幅の待つ隣は Neumann で読まず自分で解く(T-1664)= 眠った隣と同じく移流する。内側の版はコンパイルで消える
float CarriedOrSolved(LqThread self, uint axis) {
    if (LQ_NEAR_ASLEEP && MultirateOn() && (flags & LQ_FLAG_NO_NEUMANN) == 0u) {
        const int coordinate = axis == 0u ? self.p.x : (axis == 1u ? self.p.y : self.p.z);
        const LqPair plus = PairPlus(self.cell, self.p, self.level, axis);
        const bool edge = (coordinate & 7) == 7 && plus.open && plus.cellB != LQ_NONE;
        const uint neighborFlags = edge ? pageSide[CpSideWord(plus.cellB >> 9u, CP_H_FLAGS)] : 0u;
        if ((neighborFlags & (CP_FLAG_WAITING | CP_FLAG_ASLEEP)) == CP_FLAG_WAITING &&
            (1u << CpStepLog2(neighborFlags)) > PageStepTicks(self.slot))
            return LoadVelocity(self.cell, axis);
    }

    return CarriedVelocity(self.cell, self.p, self.level, axis);
}

// 運動量の移流(3 軸・保存形。縦は LQ_FLAG_NO_VERTICAL_CARRY で切れる)を書きのページの面 E へ(面 E はこのセルだけが書く。速さのスクラッチは隣が TransferOf で読むので触らない)。
// f32 で持ち越す比べの時は coefficients を置き場にして LqSettle がスクラッチへ写す(coefficients は次の Assemble まで使わない)
void CarryMomentum(LqThread self) {
    if ((flags & LQ_FLAG_NO_CARRY) != 0u)
        return;

    const bool vertical = (flags & LQ_FLAG_NO_VERTICAL_CARRY) == 0u;
    const float speedX = CarriedOrSolved(self, 0);
    const float speedY = vertical ? CarriedOrSolved(self, 1) : LoadVelocity(self.cell, 1);
    const float speedZ = CarriedOrSolved(self, 2);
    const uint address = PlaneAddress(self.cell, LQ_PLANE_E, 8u);
    const uint2 e = pagesWrite.Load2(address);
    const uint bitsY = vertical ? ToHalfNearest(speedY) << 16u : e.x & 0xFFFF0000u;
    pagesWrite.Store2(address, uint2(ToHalfNearest(speedX) | bitsY, ToHalfNearest(speedZ) | (e.y & 0xFFFF0000u)));
    coefficients[self.cell] = uint4(asuint(speedX), asuint(speedY), asuint(speedZ), 0u);

    // 速い面(|v| dt / dx > 1)は D-712 の速い所の刻みへ回す候補。今は数えて計器に出すだけ
    const float limit = self.edge / StepSeconds(PageStepTicks(self.slot));
    const uint fast = (abs(speedX) > limit ? 1u : 0u) + (abs(speedY) > limit ? 1u : 0u) +
                      (abs(speedZ) > limit ? 1u : 0u);
    if (fast != 0u)
        InterlockedAdd(stats[2], fast);

    NoteFastFlow(self, max(abs(speedX), max(abs(speedY), abs(speedZ))));
}

// --- ④ 当てる(移す前の量 u32 へ)---
[numthreads(LQ_PAGE_CELLS, 1, 1)] void LqApply(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    const LqThread self = ThreadOf(group.x, thread.x);
    const LqCell data = LoadCell(self.cell);
    if (data.solid) {
        amountNext[self.cell] = 0;
        return;
    }

    // 勘定の単位(端数を持つ粗いセルは細かい単位 = 量 × 8 + 端数。LqSettle が量と端数に分ける)
    const uint fractionPage = FractionPage(self.cell, self.level);
    const uint scale = fractionPage == CPS_NO_PAGE ? 1u : 8u;
    uint next = fractionPage == CPS_NO_PAGE ? data.liquid : data.liquid * 8u + FractionOf(self.cell, fractionPage);

    [unroll] for (uint axis = 0; axis < 3u; ++axis) {
        const LqPair plus = PairPlus(self.cell, self.p, self.level, axis);
        if (plus.open) {
            const LqTransfer transfer = TransferOf(plus, axis, self.cell);
            const uint units = Scaled(transfer, plus, self.cell);
            const uint moved = units * scale;
            next = transfer.upward ? next - moved : next + moved;
            // スリープした隣の分は隣の預かり(隣の − 側の面。T-1535)
            if (AsleepFrom(self.cell, plus.cellB))
                DepositLiquid(plus.cellB >> 9u, CP_FACES / 2u + axis, transfer.upward ? (int)units : -(int)units);
        }

        const LqPair minus = PairMinus(self.cell, self.p, self.level, axis);
        if (minus.open) {
            const LqTransfer transfer = TransferOf(minus, axis, self.cell);
            const uint units = Scaled(transfer, minus, self.cell);
            const uint moved = units * scale;
            next = transfer.upward ? next + moved : next - moved;
            if (AsleepFrom(self.cell, minus.cellA))
                DepositLiquid(minus.cellA >> 9u, axis, transfer.upward ? -(int)units : (int)units);
        }
    }

    amountNext[self.cell] = BoundaryApply(self, next);
    CarryMomentum(self);

    // 静かの判定: 面の速さの変わり(運動量の移流の後の面 E = 状態。移流を切った時は Velocity が書いた面 E)。T-1535 3 本目
    if (SleepOn() && !PageChanged(self.slot)) {
        const uint address = PlaneAddress(self.cell, LQ_PLANE_E, 8u);
        const uint2 before = pagesRead.Load2(address);
        const uint2 after = pagesWrite.Load2(address);
        uint change = 0;

        [unroll] for (uint axis = 0; axis < 3u; ++axis) {
            const float difference = f16tof32(HalfBitsAt(after, axis)) - f16tof32(HalfBitsAt(before, axis));
            change = max(change, SpeedChange(difference));
        }

        NoteChange(self.slot, change);
    }
}

// --- オーバーフローを上へ・面 A・B を書く(1 スレッド = 1 柱を下から。ページが無い所で柱は切れる。上が壁のセルで止めて持つ = T-1526。持ちきれない分だけ飛び越える = stats[3])---
// 柱の番号はレベル 0 の柱から順に、レベルごとに続けて数える(T-1536。柱はいつも 1 つのレベルの中)。
// レベルの中は 64 本ずつ = ページの柱 1 本の 8 × 8(1 グループが同じページを辿る = 静かの判定の最大をウェーブでまとめる。T-1535 3 本目。
// 柱は互いに独立なので並べ方で結果は変わらない)
bool ColumnOf(uint id, out uint level, out uint column) {
    column = id;
    level = 0;

    [unroll] for (uint candidate = 0; candidate < LQ_LEVELS; ++candidate) {
        if (!LevelPresent(candidate))
            return false;

        const uint3 world = WorldCells(candidate);
        level = candidate;
        if (column < world.x * world.z)
            return true;

        column -= world.x * world.z;
    }

    return false;
}

// 端数(B-1)をセルの液体の枠へ(ほかの枠は 0。端数を使うのは液体だけ)
void StoreFraction(uint cell, uint fractionPage, uint2 ids, uint fraction) {
    const uint slot = LiquidSlot(ids);

    [unroll] for (uint word = 0; word < 4u; ++word) {
        const uint value = word == (slot >> 1u) ? fraction << ((slot & 1u) * 16u) : 0u;
        pageStore[FieldWordAddress(CPS_FIELD_BOUNDARY_FRACTION, fractionPage, (cell & 511u) * 4u + word)] = value;
    }
}

[numthreads(LQ_COLUMN_GROUP, 1, 1)] void LqSettle(uint3 id : SV_DispatchThreadID) {
    uint level = 0;
    uint column = 0;
    if (!ColumnOf(id.x, level, column))
        return;

    const uint3 pages = LevelPages(level);
    const uint block = column >> 6u;  // ページの柱
    const uint x = (block % pages.x) * 8u + (column & 7u);
    const uint z = (block / pages.x) * 8u + ((column >> 3u) & 7u);
    const bool keepF32 = (flags & LQ_FLAG_VELOCITY_F32) != 0u && (flags & LQ_FLAG_NO_CARRY) == 0u;
    uint carry = 0;
    for (uint pageY = 0; pageY < pages.y; ++pageY) {
        const uint slot = SlotAt(uint3(x >> 3u, pageY, z >> 3u), level);
        if (slot == LQ_NONE) {
            InterlockedAdd(stats[0], carry);
            carry = 0;
            continue;
        }

        // スリープしたページは書かない(凍ったまま)。下から上がってきた溢れはその − y の面の預かりへ(T-1535)
        if (PageAsleep(slot)) {
            DepositLiquid(slot, CP_FACES / 2u + 1u, (int)carry);
            carry = 0;
            continue;
        }

        uint change = 0;  // 静かの判定: 量の変わり(この柱の 8 セルの最大。T-1535 3 本目)
        for (uint y = 0; y < 8u; ++y) {
            const uint cell = slot * LQ_PAGE_CELLS + LocalIndex(uint3(x & 7u, y, z & 7u));
            uint2 ids = pagesRead.Load2(PlaneAddress(cell, LQ_PLANE_A, 8u));
            uint4 amounts = pagesRead.Load4(PlaneAddress(cell, LQ_PLANE_B, 16u));
            if (wallId != 0 && IdAt(ids, 0) == wallId) {
                if (carry != 0u)
                    InterlockedAdd(stats[3], carry);  // 壁を飛び越えたオーバーフロー(計器)

                pagesWrite.Store2(PlaneAddress(cell, LQ_PLANE_A, 8u), ids);
                pagesWrite.Store4(PlaneAddress(cell, LQ_PLANE_B, 16u), amounts);
                continue;
            }

            // 端数を持つ粗いセルは勘定の単位(細かい単位)から量と端数に分ける(T-1544・ADR-0590)
            const uint fractionPage = FractionPage(cell, level);
            const uint held = amountNext[cell];
            const uint fraction = fractionPage == CPS_NO_PAGE ? 0u : held & 7u;
            const uint total = (fractionPage == CPS_NO_PAGE ? held : held >> 3u) + carry;
            const uint kept = KeptAmount(total, (int3)uint3(x, pageY * 8u + y, z), level);
            carry = total - kept;
            change = max(change, AmountChange(LiquidIn(ids, amounts), kept));
            SetLiquid(ids, amounts, kept, fraction != 0u);
            if (fractionPage != CPS_NO_PAGE)
                StoreFraction(cell, fractionPage, ids, fraction);

            pagesWrite.Store2(PlaneAddress(cell, LQ_PLANE_A, 8u), ids);
            pagesWrite.Store4(PlaneAddress(cell, LQ_PLANE_B, 16u), amounts);
            if (keepF32) {
                velocity.Store(cell * 12u, coefficients[cell].x);
                velocity.Store(cell * 12u + 4u, coefficients[cell].y);
                velocity.Store(cell * 12u + 8u, coefficients[cell].z);
            }
        }

        if (SleepOn())
            NoteChange(slot, change);
    }

    if (carry != 0u)
        InterlockedAdd(stats[0], carry);
}

// 静かな窓が満ちたか(CP_H_QUIET: 数が N_s 以上・和が上限未満。LqQuiet が書く。T-1535 5 本目)
bool QuietReady(uint slot) {
    const uint word = pageSide[CpSideWord(slot, CP_H_QUIET)];
    return (word & 0xFFFFu) >= LQ_SLEEP_QUIET_TICKS && (word >> 16u) < LQ_SLEEP_DRIFT_LIMIT;
}

// 同じレベルの隣のページのうち、開いた面(どちらも壁でないセルの組)でつながったものがどれも、眠っているか静かな窓が満ちているか
// (LqSleep。T-1535 5 本目・ADR-0637)。openFaces = 方向ごとの開いた面の bit(OpenFaceBits。壁で分かれた隣は見ない)。
// レベルをまたぐ隣を持つページは LqQuiet が数えない(眠らない)ので同じレベルだけ見る
bool NeighborsCalm(uint entry, uint openFaces) {
    const uint level = entry >> LQ_LEVEL_SHIFT;
    const int3 page = (int3)PageCoordOf(entry & LQ_COORD_MASK, level);
    const int3 pages = (int3)LevelPages(level);
    bool calm = true;

    [unroll] for (uint direction = 0; direction < 6u; ++direction) {
        const uint axis = direction >> 1u;
        const int3 step = int3(axis == 0u ? 1 : 0, axis == 1u ? 1 : 0, axis == 2u ? 1 : 0);
        const int3 neighbor = page + ((direction & 1u) == 0u ? step : -step);
        if (((openFaces >> direction) & 1u) == 0u || any(neighbor < 0) || any(neighbor >= pages))
            continue;

        const uint slot = SlotAt((uint3)neighbor, level);
        calm = calm && (slot == LQ_NONE || PageSleeping(slot) || QuietReady(slot));
    }

    return calm;
}

// ページの 6 方向の面(8 × 8 セル)のうち、レーン lane(面の中の位置 u = lane & 7・v = lane >> 3)のセルが隣のページと開いた面で
// つながる方向の bit(direction = 軸 × 2 + 向き〔0 = +・1 = −〕= NeighborsCalm と同じ並び)
uint OpenFaceBits(uint entry, uint slot, uint lane) {
    const uint level = entry >> LQ_LEVEL_SHIFT;
    const uint3 page = PageCoordOf(entry & LQ_COORD_MASK, level);
    const uint u = lane & 7u;
    const uint v = lane >> 3u;
    uint bits = 0;

    [unroll] for (uint direction = 0; direction < 6u; ++direction) {
        const uint axis = direction >> 1u;
        const bool plus = (direction & 1u) == 0u;
        const uint edge = plus ? 7u : 0u;
        const uint3 local = axis == 0u ? uint3(edge, u, v) : (axis == 1u ? uint3(u, edge, v) : uint3(u, v, edge));
        const uint cell = slot * LQ_PAGE_CELLS + LocalIndex(local);
        const int3 p = (int3)(page * 8u + local);
        LqPair pair;
        if (plus)
            pair = PairPlus(cell, p, level, axis);
        else
            pair = PairMinus(cell, p, level, axis);

        bits |= pair.open ? 1u << direction : 0u;
    }

    return bits;
}

// --- 静かなティックを数える(T-1535 3 本目・ADR-0625・design-cells §5.1。C-5 の ⑤ SlSleep の前半)---
// 1 グループ = 起きた全部の一覧の 1 ページ。
// Velocity・Apply・Settle がページの見出しへ置いた変わった量の最大(CP_H_CHANGE)を読んで 0 に戻し、静かなティックを数える
// (CP_H_QUIET: 下 16 bit = 数・上 16 bit = その間の変わった量の和)。N_s 続いて和が上限に届いたら窓を新しくして測り直す。
// 眠るかの判断は次の LqSleep(隣のページの数えを読む = このパスが全部のページを書き終えてから。T-1535 5 本目・ADR-0637)
//
// --- 眠る(T-1535 3 本目・ADR-0625。5 本目で隣の数えを見る形に・ADR-0637)。1 グループ = 起きた全部の一覧の 1 ページ ---
// 静かな窓が満ち(QuietReady)、開いた面でつながる同じレベルの隣もどれも満ちているか眠っている(か無い)ページに CP_FLAG_ASLEEP を立て、
// 書きのページを読みのページへ写して 2 枚を揃え(スリープしたページは読みも書きもされない)、速さのスクラッチに凍った面 E を置く
// (起きた隣の運動量の移流が読む)。次のティックの Split が一覧から外す。
// 隣を見る訳: 動いている水の隣で眠ると、起きた隣が凍った水位に向かって流し込み続け、預かりが溜まって起き・また眠るを繰り返した
// (水路 60 秒で眠った 528 回・後半に眠っていた割合 4 %)。物の物理の島ごとのスリープと同じく、まだ動いている隣を持つページは起きたまま待つ。
// 隣の数えは前の LqQuiet が書き終えた値(このパスは書かない)・隣の CP_FLAG_ASLEEP はこのパスで立つことがあるが、立つ隣は数えが
// 満ちている = どちらを読んでも同じ答え = 実行の順に依らない
[numthreads(LQ_QUIET_GROUP, 1, 1)] void LqQuiet(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    if (!SleepOn())
        return;

    const uint entry = ListEntryOf(group.x);
    const uint slot = SlotOfEntry(entry);
    const uint change = pageSide[CpSideWord(slot, CP_H_CHANGE)];
    const uint wake = pageSide[CpSideWord(slot, CP_H_WAKE)];
    const uint word = pageSide[CpSideWord(slot, CP_H_QUIET)];
    // 強制(CP_WAKE_FORCED)などの要求が立っている所・レベルをまたぐ面を持つページ(B-8 まで。仮)は眠らない
    const bool still = change < LQ_CHANGE_STILL && (wake & ~CP_WAKE_PERIODIC) == 0u && !PageCrossesLevels(entry);
    uint quiet = still ? min((word & 0xFFFFu) + 1u, 0xFFFFu) : 0u;
    uint drift = still ? min((word >> 16u) + change, 65535u) : 0u;
    if (quiet >= LQ_SLEEP_QUIET_TICKS && drift >= LQ_SLEEP_DRIFT_LIMIT) {  // 窓を新しくして測り直す
        quiet = 0u;
        drift = 0u;
    }

    pageSide[CpSideWord(slot, CP_H_QUIET)] = quiet | (drift << 16u);
    pageSide[CpSideWord(slot, CP_H_CHANGE)] = 0u;
}

groupshared uint g_sleepNow;
groupshared uint g_openFaces;

[numthreads(LQ_SLEEP_GROUP, 1, 1)] void LqSleep(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID) {
    if (!SleepOn() && !MultirateOn())
        return;

    const uint entry = ListEntryOf(group.x);
    const uint slot = SlotOfEntry(entry);
    // 時間幅が 1 より長いページ(このティックに進んだ)は次のティックから窓の途中で待つ = 眠るのと同じく凍らせる(T-1622・ADR-0632 の 3)
    const bool waitNext = MultirateOn() && CpStepLog2(pageSide[CpSideWord(slot, CP_H_FLAGS)]) != 0u;
    const bool ready = SleepOn() && QuietReady(slot);
    if (!ready && !waitNext)  // ページで同じ値 = グループで揃って返る
        return;

    // 隣のページと開いた面でつながる方向(面の 8 × 8 セルを 64 スレッドで。窓が満ちたページだけ)
    if (thread.x == 0u)
        g_openFaces = 0u;
    GroupMemoryBarrierWithGroupSync();
    if (ready)
        InterlockedOr(g_openFaces, OpenFaceBits(entry, slot, thread.x));
    GroupMemoryBarrierWithGroupSync();

    if (thread.x == 0u) {
        const bool sleepNow = ready && NeighborsCalm(entry, g_openFaces);
        if (sleepNow)
            InterlockedOr(pageSide[CpSideWord(slot, CP_H_FLAGS)], CP_FLAG_ASLEEP);
        if (sleepNow || waitNext)
            partials[slot] = 0;  // 解きの部分和はプールの番号の位置で全部を足す = 眠った・待つページの古い値を残さない

        g_sleepNow = sleepNow || waitNext ? 1u : 0u;
    }

    GroupMemoryBarrierWithGroupSync();
    if (g_sleepNow == 0u)
        return;

    // 書きのページ(このティックの結果)を読みのページへ写して 2 枚を揃える
    const uint first = slot * LQ_PAGE_BYTES;
    [unroll] for (uint chunk = 0; chunk < LQ_PAGE_BYTES / (16u * LQ_SLEEP_GROUP); ++chunk) {
        const uint offset = first + (chunk * LQ_SLEEP_GROUP + thread.x) * 16u;
        pagesRead.Store4(offset, pagesWrite.Load4(offset));
    }

    // 速さのスクラッチ = 凍った面 E(f32 で持ち越す比べの時はスクラッチが状態なのでそのまま)
    if ((flags & LQ_FLAG_VELOCITY_F32) != 0u)
        return;

    for (uint local = thread.x; local < LQ_PAGE_CELLS; local += LQ_SLEEP_GROUP) {
        const uint cell = slot * LQ_PAGE_CELLS + local;
        const uint2 e = pagesWrite.Load2(PlaneAddress(cell, LQ_PLANE_E, 8u));
        velocity.Store3(cell * 12u, asuint(float3(f16tof32(HalfBitsAt(e, 0)), f16tof32(HalfBitsAt(e, 1)),
                                                  f16tof32(HalfBitsAt(e, 2)))));
    }
}
