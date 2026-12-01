import argparse
import glob
import os

import numpy as np

from csi import active_mask, auc, features, group_by_rx, norm_amp, read_log, windows


def main():
    ap = argparse.ArgumentParser(description="Compare CSI features between recorded phases")
    ap.add_argument("dir", help="directory with <label>.csilog files")
    ap.add_argument("--baseline", default="empty")
    ap.add_argument("--win", type=float, default=2.0)
    a = ap.parse_args()

    phases = {os.path.basename(p)[:-7]: group_by_rx(read_log(p))
              for p in sorted(glob.glob(os.path.join(a.dir, "*.csilog")))}
    if a.baseline not in phases:
        raise SystemExit(f"no {a.baseline}.csilog in {a.dir}")
    others = [p for p in phases if p != a.baseline]

    for rx, (bts, bH) in phases[a.baseline].items():
        mask = active_mask(bH)
        mid = (bts[0] + bts[-1]) / 2
        ref = norm_amp(bH[bts < mid][:, mask]).mean(axis=0)

        feats = {a.baseline: [features(w[:, mask], ref) for w in windows(bts, bH, mid, bts[-1], a.win)]}
        for ph in others:
            if rx not in phases[ph]:
                continue
            ts, H = phases[ph][rx]
            feats[ph] = [features(w[:, mask], ref) for w in windows(ts, H, ts[0], ts[-1], a.win)]

        labels = list(feats)
        print(f"\n=== rx {rx}: {mask.sum()} active subcarriers, windows="
              + ", ".join(f"{k}:{len(v)}" for k, v in feats.items()))
        hdr = f"{'feature':<11}" + "".join(f"{k:>10}" for k in labels)
        hdr += "".join(f"  AUC {a.baseline}|{k}" for k in others)
        if len(others) == 2:
            hdr += f"  AUC {others[0]}|{others[1]}"
        print(hdr)
        for fn in feats[a.baseline][0]:
            col = {k: np.array([x[fn] for x in v]) for k, v in feats.items()}
            row = f"{fn:<11}" + "".join(f"{np.median(col[k]):10.4f}" for k in labels)
            row += "".join(f"  {auc(col[a.baseline], col[k]):>{len(a.baseline) + len(k) + 5}.2f}"
                           for k in others)
            if len(others) == 2:
                row += f"  {auc(col[others[0]], col[others[1]]):>{len(others[0]) + len(others[1]) + 5}.2f}"
            print(row)


if __name__ == "__main__":
    main()
