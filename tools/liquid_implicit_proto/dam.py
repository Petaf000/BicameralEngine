# dam.py — T-1464: 堤を抜く(1 次元の解析解 Ritter = 乾いた床・Stoker = 濡れた床)と lip.py を比べる
# 使い方: python3 dam.py <h0 m> <h1 m(0 = 乾いた床)> <1 辺 m> <濡れの線 m> <any|upwind> [cont|int] [摩擦の段]
# 出す物: 1・2・3 秒の 前の位置(Ritter: h = 0.1 h0 の所・Stoker: 段波〔h1 と h2 の中間〕の所)÷ 解析解・
#         形の誤差 = Σ|η − h 解析| ÷ Σ|h 解析 − h 初め|(形の変わった分に対する割合)
import sys, os, math
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lip import Grid, Liquid, G, DT

FULL = 60000
X_DAM = 20.0
LENGTH = 50.0


def stoker_h2(h0, h1):
    c0 = math.sqrt(G * h0)

    def f(h2):
        s = math.sqrt(G * h2 * (h2 + h1) / (2 * h1))
        return 2 * (c0 - math.sqrt(G * h2)) - s * (1 - h1 / h2)
    lo, hi = h1 * (1 + 1e-9), h0  # 二分法(numpy だけで動くように)
    for _ in range(200):
        mid = 0.5 * (lo + hi)
        if (f(lo) > 0) == (f(mid) > 0):
            lo = mid
        else:
            hi = mid
    h2 = 0.5 * (lo + hi)
    return h2, math.sqrt(G * h2 * (h2 + h1) / (2 * h1))


def analytic(x, t, h0, h1):
    c0 = math.sqrt(G * h0)
    xi = (x - X_DAM) / t
    rare = (2 * c0 - xi) ** 2 / (9 * G)
    if h1 <= 0:
        return np.where(xi < -c0, h0, np.where(xi < 2 * c0, rare, 0.0)), 2 * c0 - 3 * math.sqrt(0.1 * G * h0)
    h2, s = stoker_h2(h0, h1)
    u2 = 2 * (c0 - math.sqrt(G * h2))
    xi2 = u2 - math.sqrt(G * h2)
    return np.where(xi < -c0, h0, np.where(xi < xi2, rare, np.where(xi < s, h2, h1))), s


def front(x, eta, level):
    """右へ進む前: eta が level を最後に越える所(線で補う)。"""
    idx = np.where(eta >= level)[0]
    if len(idx) == 0:
        return float('nan')
    i = idx[-1]
    if i + 1 >= len(x):
        return x[i]
    return x[i] + (eta[i] - level) / (eta[i] - eta[i + 1]) * (x[i + 1] - x[i])


def run(h0, h1, dx, wet_depth, rule, mode="cont", fs=14, times=(1.0, 2.0, 3.0), max_iter=2000, advect=False):
    g = Grid([(LENGTH, dx)], max(2.0, math.ceil((h0 + 1) / dx) * dx))
    liq = Liquid(g, friction_shift=fs, max_iter=max_iter, wet_depth=wet_depth, wet_rule=rule,
                 quantum=FULL if mode == "int" else None, advect=advect)
    liq.set_depth(lambda x: h0 if x < X_DAM else h1)
    liq.quantize()
    v0 = liq.volume()
    x = g.colxc
    init = np.where(x < X_DAM, h0, h1)
    out = []
    ticks = {int(round(t / DT)): t for t in times}
    for k in range(1, max(ticks) + 1):
        liq.step()
        if k in ticks:
            t = ticks[k]
            eta = liq.column_height()
            ha, sp = analytic(x, t, h0, h1)
            level = 0.1 * h0 if h1 <= 0 else 0.5 * (h1 + stoker_h2(h0, h1)[0])
            fa = X_DAM + sp * t
            fs_ = front(x, eta, level)
            shape = np.sum(np.abs(eta - ha)) / np.sum(np.abs(ha - init))
            tip = front(x, eta, 0.001) - X_DAM if h1 <= 0 else float('nan')
            out.append((t, (fs_ - X_DAM) / (fa - X_DAM), shape, tip))
    return out, liq.volume() - v0 + liq.lost


if __name__ == "__main__":
    h0, h1, dx, wd = (float(a) for a in sys.argv[1:5])
    rule = sys.argv[5]
    mode = sys.argv[6] if len(sys.argv) > 6 else "cont"
    fs = int(sys.argv[7]) if len(sys.argv) > 7 else 14
    adv = sys.argv[8] if len(sys.argv) > 8 else False
    res, drift = run(h0, h1, dx, wd, rule, mode, fs, advect=adv)
    kind = "Ritter" if h1 <= 0 else f"Stoker h1 {h1}"
    s = " ".join(f"{t:.0f}s 前 {f:.3f} 形 {e:.3f}" + (f" 先 {tip:.1f} m(解析 {2*math.sqrt(G*h0)*t:.1f})" if h1 <= 0 else "") for t, f, e, tip in res)
    print(f"{kind} h0 {h0} {dx} m 線 {wd*1e3:g} mm {rule} {mode} 摩擦 {fs}{(' 移流 ' + adv) if adv else ''}: {s}・量 {drift:.1e}", flush=True)
