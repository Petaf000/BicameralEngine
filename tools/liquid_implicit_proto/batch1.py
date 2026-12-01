from lip_tests import run_mode
import sys
for dx, depths in [(0.5, [2.0, 2.125, 2.25]), (1.0, [2.0, 2.25, 2.5])]:
    for d in depths:
        for lam in [4.0, 8.0, 16.0]:
            r = run_mode(dx, lam, d)
            print(f"| {dx} | {lam:.0f} | {d} | {r['phi']:.2f} | {r['period']:.3f} | {r['spec']:.3f} / {r['near']:.2f} | {r['decay']:.3f} | {r['others']:.3f} | {r['drift']:.1e} | {r['iters']:.1f} / {r['itmax']} |", flush=True)
