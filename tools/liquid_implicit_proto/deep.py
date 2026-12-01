import sys, math
from lip_tests import run_mode
which = sys.argv[1]
if which == 'deep':
    for cap in (2000, 8):
        r = run_mode(0.5, 16.0, 12.25, max_iter=cap)
        print(f"深さ 12.25 m(縦 25 セル)λ 16 m 上限 {cap}: 山 {r['spec']:.3f} / {r['near']:.2f} 残 {r['decay']:.3f} 外 {r['others']:.3f} 反復 {r['iters']:.1f}/{r['itmax']} 未知 {r['unk']:.0f}", flush=True)
else:
    for cap in (2000, 8):
        r = run_mode(0.5, 128.0, 2.25, max_iter=cap)
        print(f"長い水路 128 m・深さ 2.25 λ 128 m 上限 {cap}: 山 {r['spec']:.3f} / {r['near']:.2f} 残 {r['decay']:.3f} 反復 {r['iters']:.1f}/{r['itmax']} 未知 {r['unk']:.0f}", flush=True)
