// debug_formats.hlsli — GPU のデバッグ出力(debug_ring.hlsli)の書式の一覧(T-0003、docs/design/16-debug-test.md §1)。
// シェーダーは書式の番号(DebugFormat::名前)と整数の引数だけをリングに書き、CPU(engine/src/gpu/debug_ring.cpp)が
// ここの書式に当てはめて 1 行にする。HLSL は文字列を扱えないので、文字列は CPU だけが持つ。
//
// 1 行 = DEBUG_FORMAT(名前, ログのチャンネル, 場所, 書式)
//   名前       DebugFormat::名前 になる(HLSL と C++ で同じ)。並び順が番号なので、途中に足してよいがセーブには残さない
//   チャンネル core/log.h の Channel の名前(Gpu・WorkGraph・Reaction など)
//   場所       ファイル名かノード名(ログに「場所:行」で出る。行は書いた所の __LINE__)
//   書式       std::format の書式。{} は引数の順。{:#x} や {:>8} も使える(値は整数だけ。04 R1)
//
// インクルードガードは付けない: 読む側が DEBUG_FORMAT を定義してから読み、読んだら #undef する(debug_ring.hlsli・debug_ring.cpp)。

// --- 共通 ---
// 場所は FX_ASSERT とだけ書く: 行は FX_ASSERT を書いたファイルの __LINE__ で、fixed.hlsli とは限らない
// (reaction.hlsli・gas_flow.hlsli なども使う。前は「fixed.hlsli:493」と出て reaction.hlsli の 493 行を指していた。T-1423)
DEBUG_FORMAT(FxAssert, Gpu, "FX_ASSERT",
             "FX_ASSERT に失敗(桁あふれ・範囲外の引数。行は FX_ASSERT を書いたファイルの行: fixed / reaction / gas_flow などの .hlsli)")

// --- テスト(tests/gpu_debug_ring_test.cpp)---
DEBUG_FORMAT(DebugRingProbe, Gpu, "debug_ring_probe/Main", "thread={} negative={} large={:#x} signed64={}")
DEBUG_FORMAT(DebugRingProbeAssert, Gpu, "debug_ring_probe/Main", "thread={} で assert")
DEBUG_FORMAT(DebugRingGraphLeaf, WorkGraph, "debug_ring_graph_probe/Leaf", "value={}")

// --- T-0004 の仮の刻み(shaders/sim/probe_tick.hlsl)---
DEBUG_FORMAT(ProbePokeOutOfRange, Sim, "probe_tick/ApplyCommands", "つつくセル ({}, {}, {}) が格子の外")
DEBUG_FORMAT(ProbeCommandLate, Sim, "probe_tick/ApplyCommands",
             "刻み {} のコマンドが刻み {} の適用に遅れて届いた(捨てた)")
DEBUG_FORMAT(ProbeCommandQueueFull, Sim, "probe_tick/EnqueueCommands", "コマンドキューが溢れる(待っている数 {})")
DEBUG_FORMAT(ProbeActiveListFull, Sim, "probe_bindings/AppendActiveBlock", "活性の一覧が溢れる({} 番目)")
DEBUG_FORMAT(ProbeBlockOutOfRange, WorkGraph, "probe_conduct/WakeBlocks",
             "刻み {}: レコードのブロックの番号 {} が範囲外")

// --- T-0008 のノードのカウンタと上限の試験(shaders/sim/work_graph_limits_probe.hlsl)---
DEBUG_FORMAT(WgLimitsFanRefused, WorkGraph, "work_graph_limits_probe/Fan",
             "レコード {}: 出力を {} 件求めた(上限 {}。越えた分は出さない)")
DEBUG_FORMAT(WgLimitsChainRefused, WorkGraph, "work_graph_limits_probe/Chain",
             "レコード {}: 深さ {} で再帰の上限(自分へ出さない)")

// --- T-0613 仮の世界の GPU の液体の段(shaders/sim/probe_liquid_tick.hlsl)---
DEBUG_FORMAT(
    ProbeLiquidCellOverflow, Sim, "probe_liquid_tick/LiquidApply",
    "区画のセル {}: 液体を動かすと成分が {} 個(インラインの数・作業場の件数を超える。この刻みはセルを変えない)")
DEBUG_FORMAT(ProbeLiquidInvariant, Sim, "probe_liquid_tick", "区画のセル {}: 液体の段の約束が崩れた(種類 {})")

// --- T-1154 仮の世界の GPU の熱の放射の段(shaders/sim/probe_radiation.hlsl)---
DEBUG_FORMAT(
    ProbeRadiationOverflow, Sim, "probe_radiation/RadiationHash",
    "熱の放射の段の置き場が溢れた(印 {}: 1 = 放つ面・2 = 袋・4 = 持ち越し。sim/probe_sim_radiation.cpp の大きさ)")
