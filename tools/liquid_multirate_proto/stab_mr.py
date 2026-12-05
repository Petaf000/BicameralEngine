# stab_mr.py — 液体の陰解法(C3)が大きい時間幅(K ティックに 1 回・K × dt)で安定か。一様な格子の定在波(lip_tests.run_mode の形)。
# 使い方: python3 stab_mr.py <セル m> <λ m> <深さ m> <K>   出力: 周期 ÷ 理論・1 周期の残り(減り方)・量のずれ・発散したか
import numpy as np, math, sys
from mr import MRLiquid, DT0
from lip import Grid, G


def theory_period(lam, depth):
    k = 2 * math.pi / lam
    return 2 * math.pi / math.sqrt(G * k * math.tanh(k * depth))


def run_mode(dx, lam, depth, K, amp=0.05, periods=8, quantum=60000):
    block = 8 * dx
    length = max(round(lam / block), 1) * block
    height = max(4.0, math.ceil((depth + 1) / block) * block)
    g = Grid([(length, dx)], height)
    liq = MRLiquid(g, [(0, length, K, 0)], quantum=quantum)
    k = 2 * math.pi / lam
    liq.set_depth(lambda x: depth + amp * math.cos(k * x))
    liq.quantize()
    liq.init_pressure()
    T = theory_period(lam, depth)
    ticks = int(periods * T / DT0)
    basis = np.cos(k * g.colxc)
    norm = basis @ basis
    u0 = liq.units()
    ts, modal = [0.0], [(liq.column_height() - depth) @ basis / norm]
    blew = False
    for t in range(ticks):
        liq.tick_once()
        if (t + 1) % K:
            continue
        a = (liq.column_height() - depth) @ basis / norm
        if not np.isfinite(a) or abs(a) > 20 * amp:
            blew = True
            break
        ts.append((t + 1) * DT0); modal.append(a)
    ts, modal = np.array(ts), np.array(modal)
    ups = [ts[i - 1] + (ts[i] - ts[i - 1]) * modal[i - 1] / (modal[i - 1] - modal[i]) for i in range(1, len(modal)) if modal[i - 1] < 0 <= modal[i]]
    period = (ups[-1] - ups[0]) / (len(ups) - 1) if len(ups) >= 2 else float('nan')
    peaks = []
    for j in range(1, len(ups)):
        sel = (ts >= ups[j - 1]) & (ts <= ups[j])
        peaks.append(np.max(np.abs(modal[sel])))
    decay = (peaks[-1] / peaks[0]) ** (1 / (len(peaks) - 1)) if len(peaks) >= 2 else float('nan')
    return dict(period=period / T, decay=decay, drift=liq.units() - u0, blew=blew, c=math.sqrt(G * depth) * K * DT0 / dx)


if __name__ == '__main__':
    dx, lam, depth, K = float(sys.argv[1]), float(sys.argv[2]), float(sys.argv[3]), int(sys.argv[4])
    r = run_mode(dx, lam, depth, K)
    print(f"| {dx} | {lam:.0f} | {depth} | {K} | {r['c']:.2f} | {r['period']:.3f} | {r['decay']:.3f} | {r['drift']:.0f} | {'発散' if r['blew'] else '-'} |", flush=True)
