import argparse
import json
import os
import struct
import time
from collections import deque

import numpy as np

FRAME_LEN = 276
REC = 10 + FRAME_LEN
WIN_S = 2.0
PORT_NODE = {"ttyUSB1": 3, "ttyUSB0": 4}


def parse(buf):
    ts, frames = [], []
    i = 0
    while i + 10 <= len(buf):
        t, n = struct.unpack_from("<dH", buf, i)
        if i + 10 + n > len(buf):
            break
        d = buf[i + 10:i + 10 + n]
        i += 10 + n
        if n != FRAME_LEN:
            continue
        iq = np.frombuffer(d, dtype=np.int8, offset=20).astype(np.float32).reshape(-1, 2)
        frames.append(iq[:, 1] + 1j * iq[:, 0])
        ts.append(t)
    return np.array(ts), (np.array(frames) if frames else np.empty((0, 128), np.complex64)), i


def norm_amp(h):
    a = np.abs(h)
    return a / (a.mean(axis=1, keepdims=True) + 1e-6)


def features(h, ref):
    an = norm_amp(h)
    dphi = np.angle(h[:, 1:] * np.conj(h[:, :-1]))
    return {
        "ref_dist": float(np.linalg.norm(an.mean(axis=0) - ref) / np.linalg.norm(ref)),
        "norm_std": float(an.std(axis=0).mean()),
        "dphase_std": float(np.abs(np.angle(np.exp(1j * (dphi - dphi.mean(axis=0))))).mean()),
    }


def windows(ts, H, t0, t1):
    out = []
    t = t0
    while t + WIN_S <= t1:
        sel = (ts >= t) & (ts < t + WIN_S)
        if sel.sum() >= 20:
            out.append(H[sel])
        t += WIN_S
    return out


def split_threshold(neg, pos):
    lo, hi = np.percentile(neg, 95), np.percentile(pos, 5)
    if lo < hi:
        thr = float(np.sqrt(max(lo, 1e-9) * hi))
    else:
        thr = float((np.median(neg) + np.median(pos)) / 2)
    return thr, float(lo), float(hi)


def calibrate_from_run(raw_dir, run_dir, out):
    marks = {}
    for line in open(os.path.join(run_dir, "marks.txt")):
        k, a, b = line.split()
        marks[k] = (float(a), float(b))
    calib = {"nodes": {}}
    for port, node in PORT_NODE.items():
        ts, H, _ = parse(open(os.path.join(raw_dir, f"{port}.bin"), "rb").read())
        mask = np.abs(H).mean(axis=0) > 2.0
        H = H[:, mask]
        e0, e1 = marks["empty"]
        mid = (e0 + e1) / 2
        ref = norm_amp(H[(ts >= e0) & (ts < mid)]).mean(axis=0)
        f = {ph: [features(w, ref) for w in windows(ts, H, mid if ph == "empty" else a, b)]
             for ph, (a, b) in marks.items()}
        col = lambda ph, k: np.array([x[k] for x in f[ph]])
        occ = lambda k: np.concatenate([col("still", k), col("walk", k)])
        pthr, plo, phi = split_threshold(col("empty", "ref_dist"), occ("ref_dist"))
        best = None
        for k in ("dphase_std", "norm_std"):
            s, w = col("still", k), col("walk", k)
            allv = np.concatenate([s, w])
            ranks = allv.argsort().argsort() + 1
            auc = (ranks[len(s):].sum() - len(w) * (len(w) + 1) / 2) / (len(s) * len(w))
            if best is None or auc > best[1]:
                best = (k, auc)
        mk = best[0]
        mthr, mlo, mhi = split_threshold(col("still", mk), col("walk", mk))
        calib["nodes"][port] = {
            "node": node,
            "mask": mask.tolist(),
            "ref": ref.tolist(),
            "presence": {"feature": "ref_dist", "thr": pthr, "empty_p95": plo, "occ_p5": phi},
            "motion": {"feature": mk, "thr": mthr, "auc": float(best[1]),
                       "still_p95": mlo, "walk_p5": mhi, "use": bool(best[1] >= 0.9)},
        }
        print(f"node {node}: presence ref_dist thr={pthr:.4f} (empty p95={plo:.4f}, occ p5={phi:.4f}); "
              f"motion {mk} thr={mthr:.4f} auc={best[1]:.2f} use={best[1] >= 0.9}")
    json.dump(calib, open(out, "w"), indent=1)
    print("saved", out)


class Tail:
    def __init__(self, path):
        self.path = path
        self.f = open(path, "rb")
        self.f.seek(0, os.SEEK_END)
        self.buf = b""
        self.ts = deque()
        self.H = deque()

    def poll(self, keep_s):
        self.buf += self.f.read()
        ts, H, used = parse(self.buf)
        self.buf = self.buf[used:]
        for t, h in zip(ts, H):
            self.ts.append(t)
            self.H.append(h)
        now = time.time()
        while self.ts and self.ts[0] < now - keep_s:
            self.ts.popleft()
            self.H.popleft()

    def recent(self, seconds):
        now = time.time()
        idx = [i for i, t in enumerate(self.ts) if t >= now - seconds]
        return np.array([self.H[i] for i in idx]) if idx else None


def live(raw_dir, calib_path, recal_s, smooth):
    calib = json.load(open(calib_path))
    tails = {p: Tail(os.path.join(raw_dir, f"{p}.bin")) for p in calib["nodes"]}
    keep = max(WIN_S, recal_s) + 1

    if recal_s:
        print(f"Recalibrating empty-room reference: leave the room, collecting {recal_s:.0f} s ...", flush=True)
        t_end = time.time() + recal_s
        while time.time() < t_end:
            for t in tails.values():
                t.poll(keep)
            time.sleep(0.5)
        for p, c in calib["nodes"].items():
            H = tails[p].recent(recal_s)
            mask = np.array(c["mask"])
            c["ref"] = norm_amp(H[:, mask]).mean(axis=0).tolist()
        json.dump(calib, open(calib_path, "w"), indent=1)
        print("reference updated and saved", flush=True)

    hist = {p: deque(maxlen=smooth) for p in calib["nodes"]}
    while True:
        time.sleep(1.0)
        parts = []
        pres_votes, motion_votes = [], []
        for p, c in calib["nodes"].items():
            tails[p].poll(keep)
            H = tails[p].recent(WIN_S)
            if H is None or len(H) < 20:
                parts.append(f"node {c['node']}: no data")
                continue
            f = features(H[:, np.array(c["mask"])], np.array(c["ref"]))
            hist[p].append(f)
            avg = {k: float(np.mean([x[k] for x in hist[p]])) for k in f}
            pr = avg["ref_dist"] / c["presence"]["thr"]
            pres_votes.append(pr)
            m = c["motion"]
            mr = avg[m["feature"]] / m["thr"]
            if m["use"]:
                motion_votes.append(mr)
            parts.append(f"node {c['node']}: dist={avg['ref_dist']:.3f} ({pr:4.1f}x) "
                         f"{m['feature']}={avg[m['feature']]:.3f} ({mr:4.1f}x)")
        present = bool(pres_votes) and max(pres_votes) > 1.0
        moving = present and bool(motion_votes) and max(motion_votes) > 1.0
        state = "EMPTY " if not present else ("MOVING" if moving else "STILL ")
        print(f"{time.strftime('%H:%M:%S')} {state} | " + " | ".join(parts), flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--raw", required=True)
    ap.add_argument("--calib", required=True)
    ap.add_argument("--from-run")
    ap.add_argument("--recal", type=float, default=0.0)
    ap.add_argument("--smooth", type=int, default=3)
    a = ap.parse_args()
    if a.from_run:
        calibrate_from_run(a.raw, a.from_run, a.calib)
    else:
        live(a.raw, a.calib, a.recal, a.smooth)


if __name__ == "__main__":
    main()
