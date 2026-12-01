import argparse
import json
import os
import time
from collections import deque

import numpy as np

from csi import (DEFAULT_BAUD, LogWriter, SerialSource, active_mask, auc, features, group_by_rx,
                 norm_amp, read_log, split_threshold, windows)

WIN_S = 2.0
MOTION_FEATURES = ("dphase_std", "norm_std")


def calibrate(rec_dir, out_path, motion_margin):
    load = lambda name: group_by_rx(read_log(os.path.join(rec_dir, f"{name}.csilog")))
    empty, still, walk = load("empty"), load("still"), load("walk")
    calib = {"win_s": WIN_S, "nodes": {}}
    for rx, (ets, eH) in empty.items():
        if rx not in still or rx not in walk:
            continue
        mask = active_mask(eH)
        mid = (ets[0] + ets[-1]) / 2
        ref = norm_amp(eH[ets < mid][:, mask]).mean(axis=0)
        f = lambda ts, H, t0: [features(w[:, mask], ref) for w in windows(ts, H, t0, ts[-1], WIN_S)]
        fe = f(ets, eH, mid)
        fs = f(*still[rx], still[rx][0][0])
        fw = f(*walk[rx], walk[rx][0][0])
        col = lambda rows, k: np.array([r[k] for r in rows])

        pthr, plo, phi = split_threshold(col(fe, "ref_dist"),
                                         np.concatenate([col(fs, "ref_dist"), col(fw, "ref_dist")]))
        mk, mauc = max(((k, auc(col(fs, k), col(fw, k))) for k in MOTION_FEATURES), key=lambda x: x[1])
        mthr, mlo, mhi = split_threshold(col(fs, mk), col(fw, mk))
        mthr = max(mthr, float(np.percentile(col(fe, mk), 95)) * motion_margin)

        calib["nodes"][rx] = {
            "mask": mask.tolist(),
            "ref": ref.tolist(),
            "presence": {"thr": pthr, "empty_p95": plo, "occupied_p5": phi},
            "motion": {"feature": mk, "thr": mthr, "auc": mauc, "use": mauc >= 0.9},
        }
        print(f"rx {rx}: presence ref_dist thr={pthr:.4f} (empty p95={plo:.4f}, occupied p5={phi:.4f}); "
              f"motion {mk} thr={mthr:.4f} auc={mauc:.2f} use={mauc >= 0.9}")
    json.dump(calib, open(out_path, "w"), indent=1)
    print("saved", out_path)


def live(ports, baud, calib_path, recal_s, smooth, dump):
    calib = json.load(open(calib_path))
    nodes = calib["nodes"]
    src = SerialSource(ports, baud)
    writer = LogWriter(dump) if dump else None
    keep = max(WIN_S, recal_s) + 1
    buf = {rx: deque() for rx in nodes}

    def pull():
        now = time.time()
        for _, f, raw in src.frames(timeout=0.2):
            if writer:
                writer.write(f, raw)
            if f.rx in buf:
                buf[f.rx].append((f.host_ts, f.csi))
        for d in buf.values():
            while d and d[0][0] < now - keep:
                d.popleft()

    def recent(rx, seconds):
        now = time.time()
        rows = [h for t, h in buf[rx] if t >= now - seconds]
        lens = {len(h) for h in rows}
        if not rows:
            return None
        n = max(lens, key=lambda L: sum(len(h) == L for h in rows))
        return np.array([h for h in rows if len(h) == n])

    if recal_s:
        print(f"recalibrating empty-room reference for {recal_s:.0f} s, room must be empty", flush=True)
        t_end = time.time() + recal_s
        while time.time() < t_end:
            pull()
        for rx, c in nodes.items():
            H = recent(rx, recal_s)
            if H is None:
                print(f"rx {rx}: no frames, reference unchanged")
                continue
            c["ref"] = norm_amp(H[:, np.array(c["mask"])]).mean(axis=0).tolist()
        json.dump(calib, open(calib_path, "w"), indent=1)
        print("reference saved", flush=True)

    hist = {rx: deque(maxlen=smooth) for rx in nodes}
    next_tick = time.time() + 1.0
    while True:
        pull()
        if time.time() < next_tick:
            continue
        next_tick += 1.0
        parts, pres, mot = [], [], []
        for rx, c in nodes.items():
            H = recent(rx, WIN_S)
            if H is None or len(H) < 20:
                parts.append(f"{rx[-8:]}: no data")
                continue
            f = features(H[:, np.array(c["mask"])], np.array(c["ref"]))
            hist[rx].append(f)
            avg = {k: float(np.mean([x[k] for x in hist[rx]])) for k in f}
            pr = avg["ref_dist"] / c["presence"]["thr"]
            m = c["motion"]
            mr = avg[m["feature"]] / m["thr"]
            pres.append(pr)
            if m["use"]:
                mot.append(mr)
            parts.append(f"{rx[-8:]}: dist {pr:4.1f}x {m['feature']} {mr:4.1f}x")
        present = bool(pres) and max(pres) > 1.0
        moving = present and bool(mot) and max(mot) > 1.0
        state = "EMPTY " if not present else ("MOVING" if moving else "STILL ")
        print(f"{time.strftime('%H:%M:%S')} {state} | " + " | ".join(parts), flush=True)


def main():
    ap = argparse.ArgumentParser(description="EMPTY / STILL / MOVING detector from RX CSI")
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("calibrate", help="build calib.json from empty/still/walk recordings")
    c.add_argument("dir")
    c.add_argument("--out", default="calib.json")
    c.add_argument("--motion-margin", type=float, default=1.3,
                   help="motion threshold is at least this × empty-room p95")
    r = sub.add_parser("live", help="run on live RX nodes")
    r.add_argument("ports", nargs="+")
    r.add_argument("--calib", default="calib.json")
    r.add_argument("--recal", type=float, default=0.0, help="seconds of empty room to refresh reference")
    r.add_argument("--smooth", type=int, default=3)
    r.add_argument("--dump", help="also append raw frames to this .csilog")
    r.add_argument("--baud", type=int, default=DEFAULT_BAUD)
    a = ap.parse_args()
    if a.cmd == "calibrate":
        calibrate(a.dir, a.out, a.motion_margin)
    else:
        live(a.ports, a.baud, a.calib, a.recal, a.smooth, a.dump)


if __name__ == "__main__":
    main()
