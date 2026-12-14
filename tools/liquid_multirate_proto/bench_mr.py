# bench_mr.py — 時間幅の境目の跳ね返り(W-2 の水路と同じ測り = 差の方法。T-1452 の bench.py の形)・量の帳簿・通った波
# 使い方: python3 bench_mr.py <深さ> <λ> <場面> [form]   場面 = 下の CASES の名前 / form = hold | interp
# 跳ね返り = 上流の水位計 A(境目の 8 m 手前)で 候補 − 参照(一様 0.5 m・毎ティック)の最大 ÷ 入った波。
import numpy as np, math, sys, time
from mr import MRLiquid, DT0
from lip import Grid, G

QUANTUM = 60000  # 0.5 m のセル 1 つの量の単位(GPU の試作と同じ)


def run(segments, regions, form, lam, depth, hump=0.2, boundary=64.0, off=8.0, quantum=QUANTUM):
    g = Grid(segments, 4.0)
    liq = MRLiquid(g, regions, form=form, quantum=quantum)
    half = lam / 2
    liq.set_depth(lambda x: depth + (hump * 0.5 * (1 + math.cos(math.pi * x / half)) if x < half else 0.0))
    liq.quantize()
    liq.init_pressure()
    c = math.sqrt(G * depth)
    ticks = int(1.1 * (boundary + off + half) / c / DT0)
    ca = int(np.searchsorted(g.colx0, boundary - off, side='right') - 1)
    cb = int(np.searchsorted(g.colx0, boundary + off, side='right') - 1)
    u0 = liq.units()
    etaA, etaB, drift = [], [], 0.0
    t0 = time.perf_counter()
    for t in range(ticks):
        liq.tick_once()
        eta = liq.column_height() - depth
        etaA.append(eta[ca]); etaB.append(eta[cb])
        drift = max(drift, abs(liq.units() - u0))
    el = time.perf_counter() - t0
    etaA, etaB = np.array(etaA), np.array(etaB)
    return dict(etaA=etaA, etaB=etaB, inc=float(etaA.max()), trans=float(etaB.max()), tB=int(np.argmax(etaB)), drift=drift,
                lost=liq.lost, iters=float(np.mean(liq.iters)) if liq.iters else 0.0, itmax=max(liq.iters) if liq.iters else 0,
                cells=liq.cell_steps / ticks, sec=el)


def F(K, phase=0):
    return K, phase


CASES = {
    # 名前: (区間の [(長さ, セル)], リージョン [(x0, x1, K, 位相)])
    'ref': ([(96, 0.5)], [(0, 96, 1, 0)]),
    'split11': ([(96, 0.5)], [(0, 64, 1, 0), (64, 96, 1, 0)]),  # 時間幅は同じで解きだけ分けた(分ける誤差の床)
    't2': ([(96, 0.5)], [(0, 64, 1, 0), (64, 96, 2, 0)]),
    't4': ([(96, 0.5)], [(0, 64, 1, 0), (64, 96, 4, 0)]),
    't8': ([(96, 0.5)], [(0, 64, 1, 0), (64, 96, 8, 0)]),
    'ph22': ([(96, 0.5)], [(0, 64, 2, 0), (64, 96, 2, 1)]),  # 同じ K = 2・位相を 1 ずらす(費用を揃える形の境目)
    'x1': ([(64, 0.5), (32, 1.0)], [(0, 96, 1, 0)]),  # 空間の境目だけ(T-1452 の境目あり)
    'x2': ([(64, 0.5), (32, 1.0)], [(0, 64, 1, 0), (64, 96, 2, 0)]),  # 案 C: 1 m の側を 2 ティックに 1 回(v·dt/dx を揃える)
    # 位相の組の境目(T-1663・T-1664。GPU の gpu_liquid_pages_test --multirate / --phase-border と同じ並び = 16 m ごとの組)
    'pa2': ([(96, 0.5)], [(x, x + 16, 2, (x // 16) % 2) for x in range(0, 96, 16)]),
    'pa4': ([(96, 0.5)], [(x, x + 16, 4, (x // 16) % 4) for x in range(0, 96, 16)]),
    'pa8': ([(96, 0.5)], [(x, x + 16, 8, (x // 16) % 8) for x in range(0, 96, 16)]),
    'pc4': ([(96, 0.5)], [(x, x + 16, 4, (x // 16) % 2) for x in range(0, 96, 16)]),  # 時間幅 4・位相 0 と 1 を交互
    'pd4': ([(96, 0.5)], [(x, x + 16, 4, 2 * ((x // 16) % 2)) for x in range(0, 96, 16)]),  # 時間幅 4・位相 0 と 2 を交互
    'ph4': ([(96, 0.5)], [(0, 64, 4, 0), (64, 96, 4, 1)]),  # 時間幅 4・境目 1 つ(64 m)
    'ph4b': ([(96, 0.5)], [(0, 64, 4, 0), (64, 96, 4, 2)]),  # 時間幅 4・境目 1 つ・位相 0 と 2(T-1664)
    'ph4c': ([(96, 0.5)], [(0, 64, 4, 0), (64, 96, 4, 3)]),  # 時間幅 4・境目 1 つ・位相 0 と 3 = 持ち主の 1 ティック後に相手(T-1664)
    'ph4d': ([(96, 0.5)], [(0, 64, 4, 1), (64, 96, 4, 0)]),  # 時間幅 4・境目 1 つ・位相 1 と 0(持ち主が後)(T-1664)
    'ph8': ([(96, 0.5)], [(0, 64, 8, 0), (64, 96, 8, 1)]),  # 時間幅 8・境目 1 つ(T-1664)
    'ph8c': ([(96, 0.5)], [(0, 64, 8, 0), (64, 96, 8, 7)]),  # 時間幅 8・境目 1 つ・相手が持ち主の 1 ティック後(T-1664)
    'ph2c': ([(96, 0.5)], [(0, 64, 2, 0), (64, 96, 2, 1)]),  # 時間幅 2・境目 1 つ(T-1664)
}

if __name__ == '__main__':
    depth = float(sys.argv[1]); lam = float(sys.argv[2]); name = sys.argv[3]
    form = sys.argv[4] if len(sys.argv) > 4 else 'hold'
    ref = run(*CASES['ref'], 'hold', lam, depth)
    r = run(*CASES[name], form, lam, depth)
    n = min(len(ref['etaA']), len(r['etaA']))
    d = float(np.max(np.abs(ref['etaA'][:n] - r['etaA'][:n])))
    print(f"| {depth} | {lam:.0f} m | {name} | {form} | {ref['inc']*1e3:.1f} mm | {r['inc']*1e3:.1f} mm | {d*1e3:.2f} mm | {100*d/ref['inc']:.1f} % | "
          f"{100*r['trans']/ref['trans']:.0f} % | {(r['tB']-ref['tB'])} | {r['drift']:.0f} | {r['lost']:.1e} | {r['cells']:.0f} / {ref['cells']:.0f} | "
          f"{r['iters']:.1f}/{r['itmax']} | {r['sec']:.0f} s |", flush=True)
