import sys, numpy as np
from bench import run_bench
depth = float(sys.argv[1])
r = run_bench([(64, 0.5), (32, 1.0)], 8.0, depth, hump=0.0)
print(depth, "静かな水の A の揺れ max", np.max(np.abs(r['etaA']))*1e3, "mm 反復", r['iters'])
