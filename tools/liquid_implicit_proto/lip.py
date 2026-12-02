# liquid_implicit_proto.py — 液体の陰の圧力(C3)の試作(T-1452・研究の測り。エンジンの外・浮動小数点の試作)
# 縦の断面(沿う x・上 y)の 2 次元。セルは満ち具合 f(0〜1)。面の速さ(MAC)。
# 1 刻み: 重さ → 圧の解き(液体のセル = 柱の水面より中心が下のセルだけ。水面は φ から面の内の位置で持つ ghost fluid)
#        → 面の速さ → 体積の移し(縦: 満ちたセルからだけ上へ・下へは入っている分まで / 横: 濡れた高さ)→ 溢れを上へ。
# 粗いセル(2 倍)との境目は、細かい面ごとに中心の間の距離で勾配を取り、粗いセルは細かい面の流束の和(対称・保存)。
# 測りの入口(どれも python3 で直接。numpy だけ):
#   batch1.py = ① 一様な格子の定在波(0.5 m・1 m × φ 0 / 0.25 / 0.5 × λ 4 / 8 / 16 m)/ lip_tests.py <1 辺> <λ> <深さ> = 1 行
#   bench.py <深さ> <λ> = ② W-2 の境目(一様 0.5 m・一様 1 m・境目あり。差の方法の跳ね返り)/ quiet.py <深さ> = 境目の静かな水
#   bench_cap.py <深さ> <λ> <上限の回数> <jacobi|column> ・ mode_cap.py <上限> = ⑤ 解きの回数を固定した時
#   deep.py deep|long = ⑤ 深い水(縦 25 セル)・長い水路(128 m)で回数を固定した時
#   pond.py settle|dam <1 辺> [摩擦の段] = ④ 池の形(静まる・堤を抜く)
#   dam.py・wet_compare.py・wet_batch.py = T-1464 の濡れの決まり(堤を抜く解析解 Ritter / Stoker・連続と整数の量の差)
#   gpu_compare.py <フォルダ> = T-1453 の GPU の試作(gpu_liquid_pressure_bench の CSV)をこの参照と並べる
# 床は y = 0。張り出し(滝の下の空気など)は扱わない: 水面の高さを柱の満ち具合の和で取る(エンジンに入れる時は局所の高さの関数が要る。未確認)。
import numpy as np, math, sys, time

G = 9.80665
DT = 1.0 / 60.0


class Grid:
    """x 方向に区間ごとのセルの大きさ(segments = [(長さ m, 1 辺 m), ...])。高さ H。床は y = 0・柱ごとの床の高さ floor(セル単位で固体)。"""

    def __init__(self, segments, height, floors=None):
        cols = []  # (x0, dx)
        x = 0.0
        for length, dx in segments:
            n = int(round(length / dx))
            for i in range(n):
                cols.append((x + i * dx, dx))
            x += n * dx
        self.length = x
        self.ncol = len(cols)
        self.colx0 = np.array([c[0] for c in cols])
        self.coldx = np.array([c[1] for c in cols])
        self.colxc = self.colx0 + 0.5 * self.coldx
        cell_col, cell_y0, cell_dx, solid = [], [], [], []
        self.colcells = []
        for ci, (x0, dx) in enumerate(cols):
            rows = int(round(height / dx))
            ids = []
            fl = 0.0 if floors is None else floors(x0 + 0.5 * dx)
            for r in range(rows):
                ids.append(len(cell_col))
                cell_col.append(ci)
                cell_y0.append(r * dx)
                cell_dx.append(dx)
                solid.append(r * dx + 0.5 * dx < fl)
            self.colcells.append(ids)
        self.col = np.array(cell_col)
        self.y0 = np.array(cell_y0)
        self.dx = np.array(cell_dx)
        self.yc = self.y0 + 0.5 * self.dx
        self.solid = np.array(solid)
        self.n = len(cell_col)
        self.vol = self.dx * self.dx  # 2 次元の体積(m²)
        # 面: a, b(b は a の右か上)・面の長さ・中心の間・縦か・面の下端と高さ(横の面の濡れた高さ)
        fa, fb, farea, fdist, fvert, fy0, fh = [], [], [], [], [], [], []
        for ci in range(self.ncol):
            ids = self.colcells[ci]
            for r in range(len(ids) - 1):
                a, b = ids[r], ids[r + 1]
                if self.solid[a] or self.solid[b]:
                    continue
                fa.append(a); fb.append(b); farea.append(self.coldx[ci]); fdist.append(self.coldx[ci])
                fvert.append(True); fy0.append(0.0); fh.append(0.0)
        for ci in range(self.ncol - 1):
            L, R = self.colcells[ci], self.colcells[ci + 1]
            dl, dr = self.coldx[ci], self.coldx[ci + 1]
            fine, coarse = (L, R) if dl <= dr else (R, L)
            df, dc = min(dl, dr), max(dl, dr)
            ratio = int(round(dc / df))
            for r, f in enumerate(fine):
                c = coarse[r // ratio]
                a, b = (f, c) if dl <= dr else (c, f)
                if self.solid[a] or self.solid[b]:
                    continue
                fa.append(a); fb.append(b); farea.append(df); fdist.append(0.5 * (dl + dr))
                fvert.append(False); fy0.append(r * df); fh.append(df)
        self.fa = np.array(fa); self.fb = np.array(fb)
        self.farea = np.array(farea); self.fdist = np.array(fdist)
        self.fvert = np.array(fvert); self.fy0 = np.array(fy0); self.fh = np.array(fh)
        self.nf = len(fa)
        self.vf = np.where(self.fvert)[0]
        self.hf = np.where(~self.fvert)[0]


class Liquid:
    def __init__(self, grid, theta_min=0.001, friction_shift=14, tol=1e-6, max_iter=2000, precond="jacobi",
                 wet_depth=0.0, wet_rule="any", quantum=None, advect=False):
        self.g = grid
        self.fill = np.zeros(grid.n)
        self.u = np.zeros(grid.nf)
        self.p = np.zeros(grid.n)
        self.theta_min = theta_min
        self.damp = 1.0 - 2.0 ** (-friction_shift) if friction_shift > 0 else 1.0
        self.tol = tol
        self.max_iter = max_iter
        self.iters = []
        self.precond = precond
        self.unknowns = []
        self.lost = 0.0
        # 濡れの決まり(T-1464): wet_depth = 濡れの線(セルの中の水の深さ m。0 = 量 > 0 の元の決まり)
        #   wet_rule "any" = 面のどちらかが濡れ / "upwind" = 水面の高い側(上流)が濡れている時だけ浅い水の面が動く
        # quantum = 量の単位の数(最も小さいセル 1 つ = quantum。None = 連続の量。GPU の試作は 60000)
        self.wet_depth = wet_depth
        self.wet_rule = wet_rule
        self.quantum = quantum
        self.unit = None if quantum is None else float(np.min(grid.vol)) / quantum
        # advect "mass" = 横の面の運動量を移した量と一緒に運ぶ(保存形・風上)。T-1464 で堤の解析解と比べるために足した(芯は T-1454 で別に作る)。
        #   u ∂u/∂x の非保存形の風上も試したが、速さ 0 の濡れ始めた面に勢いが届かず前が 0.77 倍のままだった(T-1464 表)。
        self.advect = advect
        if advect == "mass":
            right_of = -np.ones(grid.n, dtype=np.int64)  # セル → そのセルを右に持つ横の面
            left_of = -np.ones(grid.n, dtype=np.int64)  # セル → そのセルを左に持つ横の面
            right_of[grid.fb[grid.hf]] = grid.hf
            left_of[grid.fa[grid.hf]] = grid.hf
            self.h_prev = right_of[grid.fa[grid.hf]]  # 同じ行の一つ左の面(無ければ −1)
            self.h_next = left_of[grid.fb[grid.hf]]

    def wet_mask(self, fill):
        depth = fill * self.g.dx
        if self.wet_depth <= 0:
            return depth > 0
        return depth >= self.wet_depth

    def quantize(self):
        """量を単位の整数にそろえる(初めの水面を整数の量にする時)。"""
        if self.unit is not None:
            self.fill = np.round(self.fill * self.g.vol / self.unit) * self.unit / self.g.vol

    def set_depth(self, depth_of_x):
        g = self.g
        for ci in range(g.ncol):
            h = depth_of_x(g.colxc[ci])
            for c in g.colcells[ci]:
                if g.solid[c]:
                    continue
                self.fill[c] = min(max((h - g.y0[c]) / g.dx[c], 0.0), 1.0)

    def column_height(self):
        g = self.g
        h = np.bincount(g.col, weights=np.where(g.solid, 1.0, self.fill) * g.dx, minlength=g.ncol)
        return h

    def volume(self):
        return float(np.sum(self.fill * self.g.vol))

    def step(self):
        g = self.g
        fill = self.fill
        eta = self.column_height()
        psi = eta[g.col] - g.yc
        wetc = self.wet_mask(fill)
        unk = (psi > 0) & (~g.solid) & wetc
        u = self.u * self.damp
        a, b = g.fa, g.fb
        ua, ub = unk[a], unk[b]
        pf = ua | ub  # 圧の面
        # ghost fluid: 片側だけ液体なら水面までの割合 θ
        theta = np.ones(g.nf)
        one = ua ^ ub
        pl = np.where(ua, psi[a], psi[b])
        po = np.where(ua, psi[b], psi[a])
        th = pl / np.maximum(pl - po, 1e-12)
        theta[one] = np.clip(th[one], self.theta_min, 1.0)
        coef = np.where(pf, g.farea / (theta * g.fdist), 0.0)
        # 水面の点の値: 液体のセル a から θ の所の高さ × g(圧 P = p + g y・ピエゾ水頭。境目の高さのずれでも静水で釣り合う)
        ya, yo = np.where(ua, g.yc[a], g.yc[b]), np.where(ua, g.yc[b], g.yc[a])
        # 水面の高さは切らない θ で(θ を下限で切るのは距離だけ。値まで切ると静かな水が釣り合わない)
        th_true = np.clip(th, 0.0, 1.0)
        psurf = np.where(one, G * (ya + th_true * (yo - ya)), 0.0)
        # 圧の外の縦の面は重さで落ちる(自由落下)
        vf0 = g.vf[~pf[g.vf]]
        u[vf0] -= G * DT
        # 右辺: −Σ 面の長さ × u 外向き ÷ dt(液体のセルだけ)
        flux = g.farea * u
        div = np.zeros(g.n)
        np.add.at(div, a, flux)
        np.add.at(div, b, -flux)
        idx = np.where(unk)[0]
        m = len(idx)
        self.unknowns.append(m)
        if m:
            loc = -np.ones(g.n, dtype=np.int64)
            loc[idx] = np.arange(m)
            diag = np.zeros(m)
            np.add.at(diag, loc[a[ua]], coef[ua])
            np.add.at(diag, loc[b[ub]], coef[ub])
            both = ua & ub
            ia, ib, cb = loc[a[both]], loc[b[both]], coef[both]
            rhs = -div[idx] / DT
            ga = one & ua
            gb = one & ub
            np.add.at(rhs, loc[a[ga]], coef[ga] * psurf[ga])
            np.add.at(rhs, loc[b[gb]], coef[gb] * psurf[gb])

            def mat(x):
                y = diag * x
                np.add.at(y, ia, -cb * x[ib])
                np.add.at(y, ib, -cb * x[ia])
                return y

            x = self.p[idx].copy()  # 温めた始まり
            # 止める所: 残差 ≤ tol × 発散の右辺(静水の分を除いた大きさ。静水の P は大きいので rhs の全体で割らない)
            # 絶対の床: 面の速さの誤差 1 µm/s 相当(静かな水で丸めを追わない)
            stop = max(self.tol * np.linalg.norm(div[idx] / DT), 1e-6 * float(np.mean(g.farea)) / DT * math.sqrt(m))
            if self.precond == "column":
                # 柱ごとの縦の 3 重対角を前処理に(柱 = スレッド 1 つで解ける形。縦の結びと水面の θ を正確に持つ)
                ccol = g.col[idx]
                ucol, cpos = np.unique(ccol, return_inverse=True)
                first = np.zeros(len(ucol), dtype=np.int64)
                np.minimum.at(first, cpos, 0)
                start = np.full(len(ucol), m, dtype=np.int64)
                np.minimum.at(start, cpos, np.arange(m))
                row = np.arange(m) - start[cpos]
                R = int(row.max()) + 1
                Mb = np.zeros((len(ucol), R, R))
                Mb[:, np.arange(R), np.arange(R)] = 1.0
                Mb[cpos, row, row] = diag
                vb = both & g.fvert
                ja, jb = loc[a[vb]], loc[b[vb]]
                Mb[cpos[ja], row[ja], row[jb]] = -coef[vb]
                Mb[cpos[jb], row[jb], row[ja]] = -coef[vb]
                Minv = np.linalg.inv(Mb)

                def minv(r):
                    rb = np.zeros((len(ucol), R))
                    rb[cpos, row] = r
                    zb = np.einsum('nij,nj->ni', Minv, rb)
                    return zb[cpos, row]
            else:
                dinv = 1.0 / diag

                def minv(r):
                    return dinv * r
            it = pcg(mat, rhs, x, minv, stop, self.max_iter)
            self.iters.append(it)
            p = np.zeros(g.n)
            p[idx] = x
            self.p = p
        else:
            self.p = np.zeros(g.n)
            self.iters.append(0)
        P = self.p.copy()
        # 液体でない側は水面の値(θ で縮めた距離で読む)
        pa_ = np.where(ua, P[a], psurf)
        pb_ = np.where(ub, P[b], psurf)
        u = np.where(pf, u - DT * (pb_ - pa_) * coef / g.farea, u)
        # 圧の外の横の面: 濡れていれば水面の傾き(浅い水)、乾いていれば 0
        hf = g.hf
        npf = hf[~pf[hf]]
        if self.wet_rule == "upwind":
            hi = np.where(eta[g.col[b[npf]]] > eta[g.col[a[npf]]], b[npf], a[npf])
            wet = wetc[hi]
        else:
            wet = wetc[a[npf]] | wetc[b[npf]]
        ca, cb2 = g.col[a[npf]], g.col[b[npf]]
        u[npf] = np.where(wet, u[npf] - DT * G * (eta[cb2] - eta[ca]) / g.fdist[npf], 0.0)
        # 圧の外の縦の面: 上が空で下が満ちていなければ 0(重さだけ溜めない)
        vf = g.vf
        nvf = vf[~pf[vf]]
        idle = (~wetc[g.fb[nvf]]) & (fill[g.fa[nvf]] < 1 - 1e-9)
        u[nvf] = np.where(idle, 0.0, u[nvf])
        self.u = u
        # 体積の移し
        amount = np.zeros(g.nf)
        up = u > 0
        donor = np.where(up, a, b)
        mag = np.abs(u) * DT * g.farea
        # 縦
        v = g.vf
        dv = donor[v]
        full = fill[dv] >= 1 - 1e-9
        upv = up[v]
        amt = np.where(upv, np.where(full, mag[v], 0.0), np.minimum(mag[v], fill[dv] * g.vol[dv]))
        amount[v] = amt
        # 横(濡れた高さ)
        h = g.hf
        dh = donor[h]
        # 粗いセルの donor は細かい面の位置(セルの下端から)の濡れ
        coarse_d = g.dx[dh] > g.fh[h] + 1e-9
        wet_frac = np.where(coarse_d, np.clip((fill[dh] * g.dx[dh] - (g.fy0[h] - g.y0[dh])) / g.fh[h], 0, 1),
                            np.clip(fill[dh], 0, 1))
        amount[h] = mag[h] * wet_frac
        # 出る量が中身を超えない(縮める)
        have = fill * g.vol
        if self.unit is not None:
            # 整数の量(GPU の試作と同じ形): 面の量は最も近い整数・出る合計が中身を超えたら 量 × 中身 ÷ 出る合計(切り捨て)
            amount = np.rint(amount / self.unit)
            haveu = np.rint(have / self.unit)
            out = np.zeros(g.n)
            np.add.at(out, donor, amount)
            amount = np.where(out[donor] > haveu[donor], np.floor(amount * haveu[donor] / np.maximum(out[donor], 1)), amount)
            amount = amount * self.unit
        else:
            out = np.zeros(g.n)
            np.add.at(out, donor, amount)
            scale = np.where(out > have, have / np.maximum(out, 1e-300), 1.0)
            amount *= scale[donor]
        signed = np.where(up, amount, -amount)  # a→b を正
        dV = np.zeros(g.n)
        np.add.at(dV, a, -signed)
        np.add.at(dV, b, signed)
        newvol = fill * g.vol + dV
        if self.advect == "mass":
            self.u = self.carry_momentum(fill * g.vol, signed)
        if self.unit is not None:
            newvol = np.rint(newvol / self.unit) * self.unit
        fill = newvol / g.vol
        # 溢れを上へ(柱ごと)
        over = fill > 1 + 1e-12
        if over.any():
            for ci in np.unique(g.col[over]):
                ids = g.colcells[ci]
                for k in range(len(ids)):
                    c = ids[k]
                    if fill[c] > 1:
                        ex = fill[c] - 1
                        fill[c] = 1
                        if k + 1 < len(ids):
                            fill[ids[k + 1]] += ex
                        else:
                            self.lost += ex * g.vol[c]
        neg = fill < 0
        if neg.any():
            self.lost += float(np.sum(fill[neg] * g.vol[neg]))
            fill[neg] = 0
        self.fill = fill


def _carry_momentum(self, vol_old, signed):
    """横の面の運動量を、移した量と一緒に運ぶ(保存形・風上。Q167「運ぶ欄は移した質量に比例」の形)。
    面 f の質量 = 両側のセルの水の平均。セルの中を通る量 = 両側の面の量の平均で、流れてくる側の面の速さを運ぶ。"""
    g = self.g
    h = g.hf
    u = self.u
    uh = u[h]
    tf = signed[h]
    has_prev = self.h_prev >= 0
    has_next = self.h_next >= 0
    t_prev = np.where(has_prev, signed[np.maximum(self.h_prev, 0)], 0.0)
    t_next = np.where(has_next, signed[np.maximum(self.h_next, 0)], 0.0)
    u_prev = np.where(has_prev, u[np.maximum(self.h_prev, 0)], 0.0)
    u_next = np.where(has_next, u[np.maximum(self.h_next, 0)], 0.0)
    flux_a = 0.5 * (t_prev + tf)
    flux_b = 0.5 * (tf + t_next)
    mom_a = flux_a * np.where(flux_a > 0, u_prev, uh)
    mom_b = flux_b * np.where(flux_b > 0, uh, u_next)
    m_old = 0.5 * (vol_old[g.fa[h]] + vol_old[g.fb[h]])
    m_new = m_old + flux_a - flux_b
    tiny = 1e-9 * float(np.min(g.vol))
    out = u.copy()
    out[h] = np.where(m_new > tiny, (m_old * uh + mom_a - mom_b) / np.maximum(m_new, tiny), uh)
    return out


Liquid.carry_momentum = _carry_momentum


def pcg(mat, b, x, minv, tol, max_iter):
    r = b - mat(x)
    bn = 1.0
    if np.linalg.norm(r) <= tol * bn:
        return 0
    z = minv(r)
    d = z.copy()
    rz = r @ z
    for it in range(1, max_iter + 1):
        q = mat(d)
        alpha = rz / (d @ q)
        x += alpha * d
        r -= alpha * q
        if np.linalg.norm(r) <= tol * bn:
            return it
        z = minv(r)
        rz2 = r @ z
        d = z + (rz2 / rz) * d
        rz = rz2
    return max_iter
