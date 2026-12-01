import numpy as np, math, sys, time
sys.path.insert(0, __file__.rsplit('/', 1)[0])
from lip import Grid, Liquid, G, DT


def theory_period(lam, depth):
    k = 2 * math.pi / lam
    return 2 * math.pi / math.sqrt(G * k * math.tanh(k * depth))


def run_mode(dx, lam, depth, amp=0.05, **kw):
    block = 8 * dx
    length = max(round(lam / block), 1) * block
    height = max(4.0, math.ceil((depth + 1) / block) * block)
    g = Grid([(length, dx)], height)
    liq = Liquid(g, **kw)
    k = 2 * math.pi / lam
    liq.set_depth(lambda x: depth + amp * math.cos(k * x))
    T = theory_period(lam, depth)
    ticks = int(8 * T / DT)
    basis = np.cos(k * g.colxc)
    norm = basis @ basis
    v0 = liq.volume()
    modal = [(liq.column_height() - depth) @ basis / norm]
    others = []
    last = int(T / DT)
    t0 = time.perf_counter()
    for t in range(ticks):
        liq.step()
        eta = liq.column_height() - depth
        a = eta @ basis / norm
        modal.append(a)
        if t + last >= ticks:
            others.append(np.mean((eta - a * basis) ** 2))
    el = time.perf_counter() - t0
    modal = np.array(modal)
    ups = [(i - 1 + modal[i - 1] / (modal[i - 1] - modal[i])) * DT for i in range(1, len(modal)) if modal[i - 1] < 0 <= modal[i]]
    period = (ups[-1] - ups[0]) / (len(ups) - 1) if len(ups) >= 2 else float('nan')
    peaks = []
    for j in range(1, len(ups)):
        i0, i1 = int(ups[j - 1] / DT), int(ups[j] / DT)
        peaks.append(np.max(np.abs(modal[i0:i1 + 1])))
    decay = (peaks[-1] / peaks[0]) ** (1 / (len(peaks) - 1)) if len(peaks) >= 2 else float('nan')
    mean = modal.mean()
    tt = np.arange(len(modal)) * DT
    hz = np.arange(0.02, 6, 0.002)
    ph = 2 * math.pi * np.outer(hz, tt)
    pw = ((np.cos(ph) @ (modal - mean)) ** 2 + (np.sin(ph) @ (modal - mean)) ** 2)
    th = 1 / T
    near = pw[np.abs(hz - th) < 0.1 * th].sum() / pw.sum()
    spec = 1 / hz[np.argmax(pw)]
    return dict(period=period / T, spec=spec / T, near=near, decay=decay, others=math.sqrt(np.mean(others)) / amp,
                drift=(liq.volume() - v0 + liq.lost), iters=np.mean(liq.iters), itmax=max(liq.iters),
                unk=np.mean(liq.unknowns), sec_per_step=el / ticks, phi=(depth / dx) % 1.0)


if __name__ == '__main__':
    import itertools
    dx = float(sys.argv[1]); lam = float(sys.argv[2]); depth = float(sys.argv[3])
    kw = {}
    if len(sys.argv) > 4: kw['theta_min'] = float(sys.argv[4])
    r = run_mode(dx, lam, depth, **kw)
    print(f"dx {dx} λ {lam} depth {depth} φ {r['phi']:.2f}: 周期 {r['period']:.3f} 山 {r['spec']:.3f} 近 {r['near']:.2f} 残 {r['decay']:.3f} 外 {r['others']:.3f} "
          f"量 {r['drift']:.2e} 反復 {r['iters']:.1f}/{r['itmax']} 未知 {r['unk']:.0f} {r['sec_per_step']*1e3:.1f} ms")
