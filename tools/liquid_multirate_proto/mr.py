# mr.py — 時間の細かさを場所で変える液体の試作(T-1577・研究の測り。エンジンの外・浮動小数点の試作 = 捨てる試作。D-532)
# 液体の陰の圧力(C3)の参照 tools/liquid_implicit_proto/lip.py の 1 ティックを「場所(x の区間 = リージョン)ごとの時間幅 K ティック」に広げた。
# リージョン = (x0, x1, K, phase)。K = 2^k ティックに 1 回・時間幅 K × dt で進む。柱は x で分けるので境目の面は横の面だけ(wide-water §1 の「距離は横だけ」)。
# 境目の扱い(2 通り):
#   hold(まとめて渡す。T-1535 のスリープと同じ形): ステップしないリージョンは凍ったまま(P を固定値 = Dirichlet)。境目の面の持ち主は K の小さい側
#     (同じ K なら左)。持ち主が毎回の自分のステップで境目の面の量を動かし、相手の分は相手の預かり(pending)へ。相手は自分のステップの初めに預かりを
#     受け取り、境目の面は持ち主が動かした ∫u dt ÷ 自分の時間幅 の固定の速さ(Neumann)で解く。
#   interp(時間で補う。Berger–Colella): 粗い側が窓の初めに先に K × dt 進み(境目は細かい側の P を Dirichlet・自分の側だけ量を動かした分を預かりから引く)、
#     細かい側は粗い側の P と水面を窓の中で線形に補って毎ティック進む。窓の終わりに預かり(細かい側が動かした和 − 粗い側の見込み)を粗い側へ(還流)。
# 量: quantum を与えると量は単位の整数(GPU と同じ形)。セル + 預かり の和が毎ティック厳密に合うかを測る。
import numpy as np, math, sys, os
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'liquid_implicit_proto'))
import lip
from lip import Grid, G, pcg

DT0 = 1.0 / 60.0
VARIANT = os.environ.get('MR_VARIANT', '')  # 比べ: GPU の形をまねる(T-1664)


class MRLiquid(lip.Liquid):
    def __init__(self, grid, regions, form='hold', **kw):
        super().__init__(grid, **kw)
        g = grid
        self.form = form
        self.regions = regions
        rcol = np.zeros(g.ncol, dtype=np.int64)
        for i, (x0, x1, K, ph) in enumerate(regions):
            rcol[(g.colxc >= x0) & (g.colxc < x1)] = i
        self.rcol = rcol
        self.rcell = rcol[g.col]
        self.K = np.array([r[2] for r in regions])
        self.phase = np.array([r[3] for r in regions])
        ra, rb = self.rcell[g.fa], self.rcell[g.fb]
        self.iface = ra != rb
        self.owner = np.where(self.K[rb] < self.K[ra], rb, ra)
        self.pending = np.zeros(g.n)  # 預かり(m²)
        self.uint = np.zeros(g.nf)  # 持ち主が動かした境目の面の ∫u dt(相手の Neumann 用)
        self.pheld = np.zeros(g.n)  # 最後に解いた P(凍った間の Dirichlet)
        self.tick = 0
        self.steps = np.zeros(len(regions), dtype=np.int64)
        self.cell_steps = 0  # 進めたセル × 回(費用の目安)
        if form == 'interp':
            assert len(regions) == 2 and self.K[0] == 1
            self.p_old = None

    # --- 量の帳簿 ---
    def init_pressure(self):
        """凍った側の初めの P = 静水(ピエゾ水頭 g η)。set_depth の後に呼ぶ。"""
        self.pheld = G * self.column_height()[self.g.col]

    def units(self):
        """セル + 預かり の量(単位の数。quantum が無ければ m²)。"""
        tot = float(np.sum(self.fill * self.g.vol) + np.sum(self.pending) + self.lost)
        return tot / self.unit if self.unit is not None else tot

    def _rint(self, x):
        return np.rint(x / self.unit) * self.unit if self.unit is not None else x

    def apply_pending(self, mask):
        g = self.g
        if not mask.any():
            return
        if 'F' in VARIANT:
            # GPU の形: 柱(面の層)ごとの預かりの和を、入れる時は下の満ちていないセルから・取る時は上のセルから
            for ci in np.unique(g.col[mask & (self.pending != 0)]):
                ids = g.colcells[ci]
                tot = float(np.sum(self.pending[ids]))
                self.pending[ids] = 0.0
                order = ids if tot > 0 else ids[::-1]
                for c in order:
                    if tot == 0 or g.solid[c]:
                        continue
                    have = self.fill[c] * g.vol[c]
                    d = min(tot, g.vol[c] - have) if tot > 0 else max(tot, -have)
                    self.fill[c] = (have + d) / g.vol[c]
                    tot -= d
                self.pending[ids[-1]] += tot
        v = self._rint(self.fill[mask] * g.vol[mask] + self.pending[mask])
        self.fill[mask] = v / g.vol[mask]
        self.pending[mask] = 0.0
        self._settle(mask)

    def _settle(self, active):
        g = self.g
        fill = self.fill
        neg = active & (fill < 0)
        if neg.any():
            # 負は下のセル・横へ配らず、記録だけ(この試作の場面では起きない見込み)
            self.lost += float(np.sum(fill[neg] * g.vol[neg]))
            fill[neg] = 0
        over = active & (fill > 1 + 1e-12)
        if over.any():
            for ci in np.unique(g.col[over]):
                ids = g.colcells[ci]
                for k in range(len(ids)):
                    c = ids[k]
                    if fill[c] > 1:
                        ex = (fill[c] - 1) * g.vol[c]
                        fill[c] = 1
                        if k + 1 < len(ids):
                            fill[ids[k + 1]] += ex / g.vol[ids[k + 1]]
                        else:
                            self.lost += ex

    # --- 1 リージョンの 1 ステップ ---
    def _step(self, active, dt, dirf, neuf, neu_u, movef, pknown, eta, predict=False):
        """active のセルを dt 進める。dirf = 境目の面(相手の P を pknown で固定)・neuf = 境目の面(速さ neu_u で固定)・
        movef = このステップが量を動かす面。predict = 境目の面の量は自分の側にだけ足し、その分を預かりから引く(interp の見込み)。"""
        g = self.g
        fill = self.fill
        a, b = g.fa, g.fb
        dtf = np.broadcast_to(np.asarray(dt, dtype=float), (g.nf,)).copy()  # 面ごとの時間幅(joint は境目の面 = 持ち主の時間幅)
        internal = active[a] & active[b]
        consider = internal | dirf
        psi = eta[g.col] - g.yc
        wetc = self.wet_mask(fill)
        liquid = (psi > 0) & (~g.solid) & wetc
        unk = liquid & active
        known = liquid & ~active
        u = self.u.copy()
        u[consider] *= self.damp ** np.rint(dtf[consider] / DT0)
        ua, ub = unk[a] & consider, unk[b] & consider
        ka, kb = known[a] & dirf, known[b] & dirf
        pf = consider & (ua | ub)
        uk = pf & ((ua & kb) | (ub & ka))
        one = pf & (ua ^ ub) & ~uk
        theta = np.ones(g.nf)
        pl = np.where(ua, psi[a], psi[b])
        po = np.where(ua, psi[b], psi[a])
        th = pl / np.maximum(pl - po, 1e-12)
        theta[one] = np.clip(th[one], self.theta_min, 1.0)
        coef = np.where(pf, g.farea / (theta * g.fdist), 0.0)
        cw = coef * dtf  # 行列の重み = 面の係数 × 面の時間幅(面ごとなので対称のまま)
        ya, yo = np.where(ua, g.yc[a], g.yc[b]), np.where(ua, g.yc[b], g.yc[a])
        th_true = np.clip(th, 0.0, 1.0)
        psurf = G * (ya + th_true * (yo - ya))
        pk = np.where(ka, pknown[a], pknown[b])
        bval = np.where(uk, pk, np.where(one, psurf, 0.0))
        vf = g.vf
        vfree = vf[internal[vf] & ~pf[vf]]
        u[vfree] -= G * dtf[vfree]
        u[neuf] = neu_u[neuf]
        sel = internal | dirf | neuf
        flux = np.where(sel, g.farea * u, 0.0)
        div = np.zeros(g.n)
        np.add.at(div, a, flux)
        np.add.at(div, b, -flux)
        idx = np.where(unk)[0]
        m = len(idx)
        P = np.zeros(g.n)
        if m:
            loc = -np.ones(g.n, dtype=np.int64)
            loc[idx] = np.arange(m)
            diag = np.zeros(m)
            np.add.at(diag, loc[a[ua]], cw[ua])
            np.add.at(diag, loc[b[ub]], cw[ub])
            both = ua & ub
            ia, ib, cb = loc[a[both]], loc[b[both]], cw[both]
            rhs = -div[idx]
            single = pf & ~both
            ga, gb = single & ua, single & ub
            np.add.at(rhs, loc[a[ga]], cw[ga] * bval[ga])
            np.add.at(rhs, loc[b[gb]], cw[gb] * bval[gb])

            def mat(x):
                y = diag * x
                np.add.at(y, ia, -cb * x[ib])
                np.add.at(y, ib, -cb * x[ia])
                return y

            x = self.pheld[idx].copy()
            stop = max(self.tol * np.linalg.norm(div[idx]), 1e-6 * float(np.mean(g.farea)) * math.sqrt(m))
            dinv = 1.0 / diag
            it = pcg(mat, rhs, x, lambda r: dinv * r, stop, self.max_iter)
            self.iters.append(it)
            P[idx] = x
        pa_ = np.where(ua, P[a], bval)
        pb_ = np.where(ub, P[b], bval)
        u = np.where(pf, u - dtf * (pb_ - pa_) * coef / g.farea, u)
        hf = g.hf
        npf = hf[consider[hf] & ~pf[hf]]
        wet = wetc[a[npf]] | wetc[b[npf]]
        ca, cb2 = g.col[a[npf]], g.col[b[npf]]
        u[npf] = np.where(wet, u[npf] - dtf[npf] * G * (eta[cb2] - eta[ca]) / g.fdist[npf], 0.0)
        nvf = vf[internal[vf] & ~pf[vf]]
        idle = (~wetc[b[nvf]]) & (fill[a[nvf]] < 1 - 1e-9)
        u[nvf] = np.where(idle, 0.0, u[nvf])
        # 量の移し(movef の面だけ)
        up = u > 0
        donor = np.where(up, a, b)
        mag = np.where(movef, np.abs(u) * dtf * g.farea, 0.0)
        amount = np.zeros(g.nf)
        v = vf
        dv = donor[v]
        full = fill[dv] >= 1 - 1e-9
        amount[v] = np.where(up[v], np.where(full, mag[v], 0.0), np.minimum(mag[v], fill[dv] * g.vol[dv]))
        h = hf
        dh = donor[h]
        coarse_d = g.dx[dh] > g.fh[h] + 1e-9
        wet_frac = np.where(coarse_d, np.clip((fill[dh] * g.dx[dh] - (g.fy0[h] - g.y0[dh])) / g.fh[h], 0, 1),
                            np.clip(fill[dh], 0, 1))
        amount[h] = mag[h] * wet_frac
        have = fill * g.vol
        if self.unit is not None:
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
        signed = np.where(up, amount, -amount)
        dV = np.zeros(g.n)
        np.add.at(dV, a, -signed)
        np.add.at(dV, b, signed)
        if predict:
            # 境目の面の相手(凍った側)の分は捨て、自分に足した分を預かりから引く(還流で細かい側の和に置き換える)
            ifm = movef & ~internal
            mine = np.zeros(g.n)
            np.add.at(mine, a[ifm & active[a]], -signed[ifm & active[a]])
            np.add.at(mine, b[ifm & active[b]], signed[ifm & active[b]])
            self.pending -= mine
            dV[~active] = 0.0
        else:
            self.pending[~active] += dV[~active]
            dV[~active] = 0.0
        newvol = self._rint(fill * g.vol + dV)
        self.fill = np.where(active, newvol / g.vol, fill)
        self._settle(active)
        # 面の速さを書く(境目の面の持ち主の値は predict では書かない)
        wmask = internal | (dirf & ~predict)
        self.u = np.where(wmask, u, self.u)
        self.pheld = np.where(active, np.where(unk, P, G * eta[g.col]), self.pheld)
        self.cell_steps += int(np.sum(active & ~g.solid))
        return u

    # --- 1 ティック(世界の時間 1/60 秒) ---
    def tick_once(self):
        if self.form == 'interp':
            self._tick_interp()
        elif self.form == 'joint':
            self._tick_joint()
        else:
            self._tick_hold()
        self.tick += 1

    def _tick_hold(self):
        g = self.g
        t = self.tick
        firing = [r for r in range(len(self.regions)) if (t + self.phase[r]) % self.K[r] == self.K[r] - 1]
        firing.sort(key=lambda r: self.K[r])
        for r in firing:
            active = self.rcell == r
            dt = self.K[r] * DT0
            self.apply_pending(active)
            eta = self.column_height()
            touch = self.iface & (active[g.fa] | active[g.fb])
            own = touch & (self.owner == r)
            neu = touch & ~own
            neu_u = self.uint / dt
            self.uint[neu] = 0.0
            internal = active[g.fa] & active[g.fb]
            u = self._step(active, dt, own, neu, neu_u, internal | own, self.pheld, eta)
            self.uint[own] += u[own] * dt
            self.steps[r] += 1

    def _tick_joint(self):
        """hold と同じ持ち主・預かり・凍った側の扱いで、同じティックにステップする全部のリージョンを 1 つの解きにまとめる
        (エンジンでは 1 ティック 1 回の解き = 起きたページの一覧を 1 本。面の重みは面の時間幅 = 境目は持ち主〔K の小さい側〕の時間幅)。"""
        g = self.g
        t = self.tick
        firing = [r for r in range(len(self.regions)) if (t + self.phase[r]) % self.K[r] == self.K[r] - 1]
        if not firing:
            return
        fire = np.zeros(len(self.regions), bool)
        fire[firing] = True
        active = fire[self.rcell]
        dtc = self.K[self.rcell] * DT0  # セルの時間幅
        self.apply_pending(active)
        eta = self.column_height()
        if 'S' in VARIANT:
            # GPU の形: 凍った(待つ)柱の水面はその柱が最後に進んだステップの初めの値のまま(η_run)
            if not hasattr(self, 'eta_last'):
                self.eta_last = eta.copy()
            acol = fire[self.rcol]
            eta = np.where(acol, eta, self.eta_last)
            self.eta_last = np.where(acol, eta, self.eta_last)
        a, b = g.fa, g.fb
        dtf = np.minimum(dtc[a], dtc[b])  # 面の時間幅 = 持ち主(K の小さい側)の時間幅
        touch = self.iface & (active[a] ^ active[b])  # 凍った相手との境目
        firing_side = np.where(active[a], self.rcell[a], self.rcell[b])
        own = touch & (self.owner == firing_side)
        if 'D' in VARIANT:
            # GPU の Neumann なし(T-1623 の形): 同じ時間幅の境目は両側が凍った相手の P で解き、自分の窓の分を動かす
            same = self.K[self.rcell[a]] == self.K[self.rcell[b]]
            own = own | (touch & same)
        neu = touch & ~own
        dself = np.where(active[a], dtc[a], dtc[b])
        neu_u = np.where(neu, self.uint / dself, 0.0)
        self.uint[neu] = 0.0
        internal = active[a] & active[b]
        # 動いている同士の境目(時間幅が違う)も持ち主の時間幅で量を動かす。相手(長い時間幅)側の分は即座に入る
        u = self._step(active, np.where(neu, dself, dtf), own, neu, neu_u, internal | own, self.pheld, eta)
        self.uint[own] += u[own] * dtf[own]
        # 動いている同士の境目で、長い時間幅の側から見た ∫u dt も数える(次に長い側だけが動く時の Neumann は使わない = 毎回 joint)
        for r in firing:
            self.steps[r] += 1

    def _tick_interp(self):
        g = self.g
        K = int(self.K[1])
        j = self.tick % K
        fine, coarse = self.rcell == 0, self.rcell == 1
        cc = self.rcol == 1
        if j == 0:
            eta0 = self.column_height()
            self.p_old = self.pheld.copy()
            self.eta_old = eta0.copy()
            internal = coarse[g.fa] & coarse[g.fb]
            self._step(coarse, K * DT0, self.iface, np.zeros(g.nf, bool), self.uint, internal | self.iface, self.pheld, eta0, predict=True)
            self.p_new = self.pheld.copy()
            self.eta_new = self.column_height()
            self.steps[1] += 1
        w = (j + 1) / K
        pk = self.p_old * (1 - w) + self.p_new * w
        eta = self.column_height()
        eta[cc] = self.eta_old[cc] * (1 - w) + self.eta_new[cc] * w
        internal = fine[g.fa] & fine[g.fb]
        self._step(fine, DT0, self.iface, np.zeros(g.nf, bool), self.uint, internal | self.iface, pk, eta)
        # 次の窓の Dirichlet(粗い側が見る細かい側の P)は pheld のまま。粗い側の P は窓の終わりの値に戻す
        self.pheld = np.where(coarse, self.p_new, self.pheld)
        self.steps[0] += 1
        if j == K - 1:
            self.apply_pending(coarse)
