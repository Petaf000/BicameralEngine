# wet_compare.py — T-1464: 濡れの決まりごとに、連続の量と整数の量(1/60000)の参照の差を測る(堤を抜く池 16 m・2 m / 1 m の段)
# 使い方: python3 wet_compare.py <濡れの線 m> <any|upwind> [1 辺 m] [解きの上限] [mass = 運動量を量と運ぶ]
import sys, os
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lip import Grid, Liquid, G

FULL = 60000


def hydrostatic(liq):
    g = liq.g
    eta = liq.column_height()
    unk = (eta[g.col] - g.yc > 0) & (~g.solid) & liq.wet_mask(liq.fill)
    liq.p = np.where(unk, G * eta[g.col], 0.0)


def run(wet_depth, rule, dx, max_iter, quantum, ticks=1800, advect=False):
    g = Grid([(16, dx)], 4.0)
    liq = Liquid(g, friction_shift=7, max_iter=max_iter, wet_depth=wet_depth, wet_rule=rule, quantum=quantum, advect=advect)
    liq.set_depth(lambda x: 2.0 if x < 8 else 1.0)
    liq.unit = float(np.min(g.vol)) / FULL
    liq.quantize()  # 初めの水面は両方とも整数の量にそろえる(gpu_compare と同じ)
    liq.unit = None if quantum is None else liq.unit
    hydrostatic(liq)
    v0 = liq.volume()
    rows = []
    for t in range(ticks):
        liq.step()
        if t % 60 == 59:
            rows.append(liq.column_height())
    return np.array(rows), liq.volume() - v0 + liq.lost


if __name__ == "__main__":
    wd = float(sys.argv[1]); rule = sys.argv[2]
    dx = float(sys.argv[3]) if len(sys.argv) > 3 else 0.5
    mi = int(sys.argv[4]) if len(sys.argv) > 4 else 8
    adv = sys.argv[5] if len(sys.argv) > 5 else False
    c, dc = run(wd, rule, dx, mi, None, advect=adv)
    i, di = run(wd, rule, dx, mi, FULL, advect=adv)
    d = np.max(np.abs(c - i), axis=1) * 1e3
    hc, hi = c[-1], i[-1]
    print(f"線 {wd*1e3:g} mm・{rule}・{dx} m・解き {mi}{'・移流 ' + adv if adv else ''}: 連続と整数の柱の差の最大 1 秒 {d[0]:.1f} mm・2 秒 {d[1]:.1f}・5 秒 {d[4]:.1f}・全体 {d.max():.1f} mm"
          f"・30 秒後の柱の差 連続 {(hc.max()-hc.min())/hc.mean()*100:.3f} %・整数 {(hi.max()-hi.min())/hi.mean()*100:.3f} %・量のずれ {dc:.1e} / {di:.1e}", flush=True)
