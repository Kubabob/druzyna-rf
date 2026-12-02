"""Reference for dsp_replay.c: the device calibration/detection algorithm in numpy.

Uses csi_host/csi.py features with the on-device segmentation (mask from the
first quarter of the empty phase, reference from the second quarter, 1 s
blocks, 2 s windows). Prints the same lines as dsp_replay so they can be
diffed numerically by compare.py.
"""
import os
import sys
from collections import deque

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "..", "csi_host"))
from csi import active_mask, auc, features, norm_amp, read_log, split_threshold  # noqa: E402

WIN = 2.0
MOTION = ("dphase_std", "norm_std")


def load(d, name, rx):
    fs = [f for f in read_log(os.path.join(d, f"{name}.csilog")) if f.rx == rx and len(f.iq) == 256]
    ts = np.array([round(f.host_ts * 1e6) / 1e6 for f in fs])
    return ts, np.array([f.csi for f in fs])


def wins(ts, H, t0, t1):
    out, t = [], t0
    while t + WIN <= t1 + 1e-9:
        sel = (ts >= t) & (ts < t + WIN)
        if sel.sum() >= 20:
            out.append(H[sel])
        t += WIN
    return out


def main():
    d, rx = sys.argv[1], sys.argv[2]
    dur = float(sys.argv[3]) if len(sys.argv) > 3 else 60.0
    q = int(dur // 4)
    h = int(dur // 2)
    ets, eH = load(d, "empty", rx)
    t0 = ets[0]
    mask = active_mask(eH[(ets >= t0) & (ets < t0 + q)])
    ref = norm_amp(eH[(ets >= t0 + q) & (ets < t0 + h)][:, mask]).mean(axis=0)
    rows = {}
    for name in ("empty", "still", "walk"):
        ts, H = (ets, eH) if name == "empty" else load(d, name, rx)
        s = ts[0] + (h if name == "empty" else 0)
        rows[name] = [features(w[:, mask], ref) for w in wins(ts, H, s, ts[0] + dur)]
        for r in rows[name]:
            print(f"WIN {r['ref_dist']:.6f} {r['norm_std']:.6f} {r['dphase_std']:.6f}")
    col = lambda n, k: np.array([r[k] for r in rows[n]])
    pthr, plo, phi = split_threshold(col("empty", "ref_dist"),
                                     np.concatenate([col("still", "ref_dist"), col("walk", "ref_dist")]))
    mk, mauc = max(((k, auc(col("still", k), col("walk", k))) for k in MOTION), key=lambda x: x[1])
    mthr = split_threshold(col("still", mk), col("walk", mk))[0]
    mthr = max(mthr, float(np.percentile(col("empty", mk), 95)) * 1.3)
    print(f"FINISH n_active={mask.sum()} p_thr={pthr:.6f} p_lo={plo:.6f} p_hi={phi:.6f} "
          f"m_feat={mk} m_thr={mthr:.6f} m_auc={mauc:.4f} use={int(mauc >= 0.9)}")

    for name in ("empty", "still", "walk"):
        ts, H = load(d, name, rx)
        hist = deque(maxlen=3)
        k = 2
        while ts[0] + k <= ts[-1] + 1e-9:
            sel = (ts >= ts[0] + k - WIN) & (ts < ts[0] + k)
            if sel.sum() >= 20:
                f = features(H[sel][:, mask], ref)
                hist.append(f)
                avg = {x: np.mean([y[x] for y in hist]) for x in f}
                print(f"TICK pr={avg['ref_dist'] / pthr:.6f} mr={avg[mk] / mthr:.6f}")
            k += 1


if __name__ == "__main__":
    main()
