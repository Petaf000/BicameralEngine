import sys, numpy as np, math
from lip import Grid, Liquid, DT
kind = sys.argv[1]; dx = float(sys.argv[2]); fs = int(sys.argv[3]) if len(sys.argv) > 3 else 7
if kind == 'settle':
    g = Grid([(16, dx)], 4.0); liq = Liquid(g, friction_shift=fs)
    liq.set_depth(lambda x: 2.0 if x < 8 else 1.0)
    v0 = liq.volume()
    for t in range(1800):
        f0 = liq.fill.copy(); liq.step()
    h = liq.column_height()
    moved = np.sum(np.abs(liq.fill - f0) * g.vol)
    print(f"静まる {dx} m・摩擦の段 {fs}: 30 s 後の柱の水の差 {(h.max()-h.min())/h.mean()*100:.3f} %・最後の刻みに動いた体積 {moved:.2e} m²(全体 {v0:.1f})・量のずれ {liq.volume()-v0+liq.lost:.1e} 反復 平均 {np.mean(liq.iters):.1f} 最後の 60 刻み {np.mean(liq.iters[-60:]):.1f}")
else:
    L = 32.0
    g = Grid([(L, dx)], 4.0); liq = Liquid(g, friction_shift=fs)
    liq.set_depth(lambda x: 1.0 if x < 4 else 0.0)
    v0 = liq.volume()
    pond = g.colxc < 4
    out = []
    for t in range(1800):
        liq.step()
        if t % 300 == 299:
            h = liq.column_height()
            out.append(f"{(t+1)*DT:.0f}s {np.sum(h[pond]*g.coldx[pond])/v0*100:.1f}%")
    h = liq.column_height()
    print(f"堤を抜く {dx} m・摩擦の段 {fs}(池 4 m × 1 m・乾いた床 28 m・釣り合いは {4/L*100:.1f} %): 池に残る " + " ".join(out) + f"・最後の水位の差 {(h.max()-h.min())*1000:.1f} mm・量のずれ {liq.volume()-v0+liq.lost:.1e} 反復 {np.mean(liq.iters):.1f}/{max(liq.iters)}")
