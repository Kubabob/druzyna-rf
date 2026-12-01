import struct
import sys

import numpy as np

S = sys.argv[1]
RUN = sys.argv[2]
WIN_S = 2.0
NODES = {"ttyUSB1": 3, "ttyUSB0": 4}


def load(path):
    b = open(path, "rb").read()
    i = 0
    ts, frames = [], []
    while i + 10 <= len(b):
        t, n = struct.unpack_from("<dH", b, i)
        d = b[i + 10:i + 10 + n]
        i += 10 + n
        if len(d) != n or n != 276:
            continue
        iq = np.frombuffer(d, dtype=np.int8, offset=20).astype(np.float32).reshape(-1, 2)
        frames.append(iq[:, 1] + 1j * iq[:, 0])
        ts.append(t)
    return np.array(ts), np.array(frames)


def marks():
    out = {}
    for line in open(f"{RUN}/marks.txt"):
        name, a, b = line.split()
        out[name] = (float(a), float(b))
    return out


def window_features(h, ref_profile):
    amp = np.abs(h)
    amp_n = amp / (amp.mean(axis=1, keepdims=True) + 1e-6)
    f = {}
    f["raw_std"] = float(amp.std(axis=0).mean())
    f["norm_std"] = float(amp_n.std(axis=0).mean())
    f["norm_diff"] = float(np.abs(np.diff(amp_n, axis=0)).mean())
    c = np.corrcoef(amp_n)
    f["decorr"] = float(1 - np.diag(c, 1).mean())
    dphi = np.angle(h[:, 1:] * np.conj(h[:, :-1]))
    f["dphase_std"] = float(np.abs(np.angle(np.exp(1j * (dphi - dphi.mean(axis=0))))).mean())
    f["ref_dist"] = float(np.linalg.norm(amp_n.mean(axis=0) - ref_profile) / np.linalg.norm(ref_profile))
    return f


def auc(neg, pos):
    allv = np.concatenate([neg, pos])
    ranks = allv.argsort().argsort() + 1
    rp = ranks[len(neg):].sum()
    return (rp - len(pos) * (len(pos) + 1) / 2) / (len(neg) * len(pos))


m = marks()
for port, node in NODES.items():
    ts, H = load(f"{S}/raw/{port}.bin")
    amp_all = np.abs(H)
    active = amp_all.mean(axis=0) > 2.0
    H = H[:, active]

    e0, e1 = m["empty"]
    mid = (e0 + e1) / 2
    ref_sel = (ts >= e0) & (ts < mid)
    a = np.abs(H[ref_sel])
    ref_profile = (a / a.mean(axis=1, keepdims=True)).mean(axis=0)

    per_phase = {}
    for ph, (p0, p1) in m.items():
        start = mid if ph == "empty" else p0
        feats = []
        t = start
        while t + WIN_S <= p1:
            sel = (ts >= t) & (ts < t + WIN_S)
            if sel.sum() >= 20:
                feats.append(window_features(H[sel], ref_profile))
            t += WIN_S
        per_phase[ph] = feats

    print(f"\n=== node {node} ({port}): {active.sum()} active subcarriers, "
          f"fps={len(ts) / (ts[-1] - ts[0]):.1f}, windows="
          + ", ".join(f"{k}:{len(v)}" for k, v in per_phase.items()))
    names = list(per_phase["empty"][0].keys())
    print(f"{'feature':<11} {'empty':>9} {'still':>9} {'walk':>9}   AUC empty|occ  AUC still|walk")
    for fn in names:
        vals = {ph: np.array([f[fn] for f in per_phase[ph]]) for ph in per_phase}
        occ = np.concatenate([vals["still"], vals["walk"]])
        a1 = auc(vals["empty"], occ)
        a2 = auc(vals["still"], vals["walk"])
        print(f"{fn:<11} {np.median(vals['empty']):9.4f} {np.median(vals['still']):9.4f} "
              f"{np.median(vals['walk']):9.4f}   {a1:13.2f}  {a2:14.2f}")
