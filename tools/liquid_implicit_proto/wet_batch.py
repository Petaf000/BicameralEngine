# wet_batch.py — T-1464 の表: 濡れの決まり × 連続/整数 × 堤を抜く(Ritter・Stoker)× 1 辺 0.5 / 1 m(運動量を量と一緒に運ぶ形)
import sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dam

rules = [(0.0, "any"), (0.0001, "any"), (0.001, "any"), (0.001, "upwind"), (0.005, "any")]
cases = [(1.0, 0.0), (1.0, 0.1), (1.0, 0.5)]
adv = sys.argv[1] if len(sys.argv) > 1 else "mass"
for h0, h1 in cases:
    for dx in (0.5, 1.0):
        for wd, rule in rules:
            cells = []
            for mode in ("cont", "int"):
                res, drift = dam.run(h0, h1, dx, wd, rule, mode, 14, advect=adv)
                cells.append(" / ".join(f"{f:.2f}·{e:.2f}" for t, f, e, tip in res))
            kind = "Ritter" if h1 <= 0 else f"Stoker {h1}"
            print(f"| {kind} | {dx} | {wd*1e3:g} mm {rule} | {cells[0]} | {cells[1]} |", flush=True)
