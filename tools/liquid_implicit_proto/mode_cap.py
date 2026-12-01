import sys
from lip_tests import run_mode
for dx, d in [(0.5, 2.0), (0.5, 2.25), (1.0, 2.0), (1.0, 2.5)]:
    r = run_mode(dx, 8.0, d, max_iter=int(sys.argv[1]))
    print(f"上限 {sys.argv[1]}: {dx} m 深さ {d} φ {r['phi']:.2f} 山 {r['spec']:.3f} / {r['near']:.2f} 残 {r['decay']:.3f} 外 {r['others']:.3f}", flush=True)
