# gpu_compare.py — GPU の試作(T-1453・tests/gpu_liquid_pressure_bench.cpp)の柱の高さの列を、CPU の参照(lip.py)と並べる。
# 参照は GPU と同じ形にそろえる: 解きの上限 8 回・初めの P = 静水(g × 柱の水面)・同じ初めの水面(量は 1/60000 に丸める)。
# 使い方: python3 gpu_compare.py <GPU の CSV のフォルダ> [wave|pond](wave_float.csv・wave_int.csv・pond_float.csv・pond_int.csv)
import math, os, sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from lip import Grid, Liquid, G, DT

FULL = 60000


def quantize(liq):
    liq.fill = np.round(liq.fill * FULL) / FULL


def hydrostatic(liq):
    g = liq.g
    eta = liq.column_height()
    unk = (eta[g.col] - g.yc > 0) & (~g.solid) & (liq.fill > 0)
    liq.p = np.where(unk, G * eta[g.col], 0.0)


def modal_metrics(series, k, xc, depth, period):
    basis = np.cos(k * xc)
    modal = (series - depth) @ basis / (basis @ basis)
    ups = [(i - 1 + modal[i - 1] / (modal[i - 1] - modal[i])) for i in range(1, len(modal)) if modal[i - 1] < 0 <= modal[i]]
    zero = (ups[-1] - ups[0]) / (len(ups) - 1) * DT / period
    peaks = [np.max(np.abs(modal[int(ups[j - 1]):int(ups[j]) + 1])) for j in range(1, len(ups))]
    decay = (peaks[-1] / peaks[0]) ** (1 / (len(peaks) - 1))
    return modal, zero, decay


def wave(folder):
    dx, lam, depth, amp = 0.5, 8.0, 2.25, 0.05
    g = Grid([(8.0, dx)], 4.0)
    liq = Liquid(g, friction_shift=14, max_iter=8)
    k = 2 * math.pi / lam
    liq.set_depth(lambda x: depth + amp * math.cos(k * x))
    quantize(liq)
    hydrostatic(liq)
    period = 2 * math.pi / math.sqrt(G * k * math.tanh(k * depth))
    ticks = int(8 * period / DT)
    ref = [liq.column_height()]
    for _ in range(ticks):
        liq.step()
        ref.append(liq.column_height())
    ref = np.array(ref)
    modal_ref, zero_ref, decay_ref = modal_metrics(ref, k, g.colxc, depth, period)
    print(f"CPU 参照(lip.py・8 回): 周期 ÷ 理論 {zero_ref:.3f}・1 周期で残る {decay_ref:.3f}", flush=True)
    for label in ("float", "int"):
        path = os.path.join(folder, f"wave_{label}.csv")
        if not os.path.exists(path):
            continue
        gpu = np.loadtxt(path, delimiter=",")[:, 1:]
        n = min(len(gpu), len(ref))
        modal, zero, decay = modal_metrics(gpu[:n], k, g.colxc, depth, period)
        diff = np.max(np.abs(modal[:n] - modal_ref[:n])) / amp
        height = np.max(np.abs(gpu[:n] - ref[:n])) * 1e3
        print(f"GPU {label}: 周期 ÷ 理論 {zero:.3f}(参照との差 {zero - zero_ref:+.4f})・1 周期で残る {decay:.3f}"
              f"(差 {decay - decay_ref:+.4f})・波の振れの差の最大 ÷ 振れ幅 {diff:.4f}・柱の高さの差の最大 {height:.3f} mm", flush=True)


def pond(folder):
    g = Grid([(16, 0.5)], 4.0)
    liq = Liquid(g, friction_shift=7, max_iter=8)
    liq.set_depth(lambda x: 2.0 if x < 8 else 1.0)
    quantize(liq)
    hydrostatic(liq)
    ref = []
    for t in range(1800):
        liq.step()
        if t % 60 == 59:
            ref.append(liq.column_height())
    ref = np.array(ref)
    h = ref[-1]
    print(f"CPU 参照 池: 30 秒後の柱の差 {(h.max() - h.min()) / h.mean() * 100:.3f} %", flush=True)
    for label in ("float", "int"):
        path = os.path.join(folder, f"pond_{label}.csv")
        if not os.path.exists(path):
            continue
        rows = np.loadtxt(path, delimiter=",")
        gpu = rows[rows[:, 0] % 60 == 0][:, 1:]
        h = gpu[-1]
        print(f"GPU {label} 池: 30 秒後の柱の差 {(h.max() - h.min()) / h.mean() * 100:.3f} %・"
              f"毎秒の柱の高さの参照との差の最大 {np.max(np.abs(gpu - ref)) * 1e3:.2f} mm"
              f"(1 秒目 {np.max(np.abs(gpu[0] - ref[0])) * 1e3:.2f} mm)", flush=True)


if __name__ == "__main__":
    folder = sys.argv[1]
    which = sys.argv[2] if len(sys.argv) > 2 else "both"
    if which in ("wave", "both"):
        wave(folder)
    if which in ("pond", "both"):
        pond(folder)
