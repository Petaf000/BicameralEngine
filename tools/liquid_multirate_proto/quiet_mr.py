# quiet_mr.py — 静かな水が時間幅の境目で動き出さないか(600 ティック = 10 秒の最大の水面の揺れ・量)
# 使い方: python3 quiet_mr.py <深さ> <場面> <form>
import sys, numpy as np
from mr import MRLiquid
from lip import Grid
from bench_mr import CASES, QUANTUM
depth, name, form = float(sys.argv[1]), sys.argv[2], sys.argv[3]
segs, regs = CASES[name]
g = Grid(segs, 4.0)
liq = MRLiquid(g, regs, form=form, quantum=QUANTUM)
liq.set_depth(lambda x: depth); liq.quantize(); liq.init_pressure()
u0 = liq.units(); mx = 0.0; um = 0.0
for t in range(600):
    liq.tick_once()
    mx = max(mx, float(np.max(np.abs(liq.column_height() - depth))))
    um = max(um, float(np.max(np.abs(liq.u))))
print(f"| {depth} | {name} | {form} | 水面 {mx*1e3:.3f} mm | 面の速さ {um*1e3:.3f} mm/s | 量 {liq.units()-u0:.0f} |")
