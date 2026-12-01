import numpy as np, math, sys, time
from lip import Grid, Liquid, G, DT

def run_bench(segments, lam, depth, hump=0.2, length=96.0, boundary=64.0, off=8.0, **kw):
    g = Grid(segments, 4.0)
    liq = Liquid(g, **kw)
    half = lam / 2
    liq.set_depth(lambda x: depth + (hump * 0.5 * (1 + math.cos(math.pi * x / half)) if x < half else 0.0))
    c = math.sqrt(G * depth)
    win = 1.1 * (boundary + off + half) / c
    ticks = int(win / DT)
    A, B = boundary - off, boundary + off
    ca = int(np.searchsorted(g.colx0, A, side='right') - 1)
    cb = int(np.searchsorted(g.colx0, B, side='right') - 1)
    # 柱の左の横の面(流量 q)
    def q_at(ci):
        hf = g.hf
        sel = hf[(g.col[g.fb[hf]] == ci)]
        a = g.fa[sel]
        f = liq.fill
        # 濡れた高さ ≒ 両側の平均
        wet = np.clip(0.5 * (f[a] + f[g.fb[sel]]), 0, 1) * g.fh[sel]
        return float(np.sum(liq.u[sel] * wet))
    v0 = liq.volume()
    etaA, inc, refl, trans = [], 0.0, 0.0, 0.0
    drift = 0.0
    t0 = time.perf_counter()
    for t in range(ticks):
        liq.step()
        eta = liq.column_height() - depth
        qa, qb = q_at(ca), q_at(cb)
        ra = (eta[ca] + qa / c) / 2; la = (eta[ca] - qa / c) / 2; rb = (eta[cb] + qb / c) / 2
        inc = max(inc, ra); refl = max(refl, abs(la)); trans = max(trans, rb)
        etaA.append(eta[ca])
        drift = max(drift, abs(liq.volume() - v0 + liq.lost))
    el = time.perf_counter() - t0
    return dict(etaA=np.array(etaA), inc=inc, refl=refl, trans=trans, drift=drift, iters=np.mean(liq.iters),
                itmax=max(liq.iters), unk=np.mean(liq.unknowns), ms=el / ticks * 1e3)

def diff(ref, cand):
    n = min(len(ref['etaA']), len(cand['etaA']))
    return np.max(np.abs(ref['etaA'][:n] - cand['etaA'][:n]))

if __name__ == '__main__':
    depth = float(sys.argv[1]); lam = float(sys.argv[2])
    fine = run_bench([(96, 0.5)], lam, depth)
    coarse = run_bench([(96, 1.0)], lam, depth)
    cross = run_bench([(64, 0.5), (32, 1.0)], lam, depth)
    d = diff(fine, cross)
    print(f"| {depth} | {lam:.0f} m | {fine['inc']*1e3:.1f} mm | {coarse['inc']*1e3:.1f} mm | {d*1e3:.2f} mm | {100*d/fine['inc']:.1f} % | "
          f"{100*d/max(coarse['inc'],1e-9):.1f} % | {100*cross['trans']/fine['inc']:.0f} % / {100*coarse['trans']/coarse['inc']:.0f} % | {cross['drift']:.1e} m² | "
          f"反復 {cross['iters']:.1f}/{cross['itmax']} 未知 {cross['unk']:.0f} |", flush=True)
