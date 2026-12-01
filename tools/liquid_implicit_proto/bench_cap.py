import sys
from bench import run_bench, diff
depth, lam, cap, pc = float(sys.argv[1]), float(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
fine = run_bench([(96, 0.5)], lam, depth, max_iter=cap, precond=pc)
cross = run_bench([(64, 0.5), (32, 1.0)], lam, depth, max_iter=cap, precond=pc)
d = diff(fine, cross)
print(f"上限 {cap} 回・{pc}・深さ {depth} λ {lam}: 入った {fine['inc']*1e3:.1f} mm 跳ね返り {100*d/fine['inc']:.2f} % 量 {cross['drift']:.1e} 反復 {cross['iters']:.1f}")
