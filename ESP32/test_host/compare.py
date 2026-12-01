"""Compare dsp_replay (C) output with dsp_ref.py (numpy) output."""
import re
import sys

TOL = 1e-3


def parse(path):
    win, tick, fin = [], [], {}
    for line in open(path):
        if line.startswith("WIN "):
            win.append([float(x) for x in line.split()[1:4]])
        elif line.startswith("TICK") and "pr=" in line and "NO_DATA" not in line and "UNCAL" not in line:
            tick.append([float(re.search(k + r"=([-\d.e]+)", line).group(1)) for k in ("pr", "mr")])
        elif line.startswith("FINISH"):
            fin = dict(kv.split("=") for kv in line.split()[1:] if "=" in kv)
    return win, tick, fin


def close(a, b):
    return abs(a - b) <= TOL * max(1.0, abs(b))


def main():
    cw, ct, cf = parse(sys.argv[1])
    pw, pt, pf = parse(sys.argv[2])
    bad = 0
    if len(cw) != len(pw):
        print(f"window count differs: C={len(cw)} py={len(pw)}")
        bad += 1
    worst = 0.0
    for a, b in zip(cw, pw):
        for x, y in zip(a, b):
            worst = max(worst, abs(x - y) / max(abs(y), 1e-9))
            if not close(x, y):
                bad += 1
    print(f"windows: {len(cw)} worst rel err {worst:.2e}")
    if len(ct) != len(pt):
        print(f"tick count differs: C={len(ct)} py={len(pt)}")
        bad += 1
    worst = 0.0
    for a, b in zip(ct, pt):
        for x, y in zip(a, b):
            worst = max(worst, abs(x - y) / max(abs(y), 1e-9))
            if not close(x, y):
                bad += 1
    print(f"ticks: {len(ct)} worst rel err {worst:.2e}")
    for k in ("n_active", "p_thr", "p_lo", "p_hi", "m_feat", "m_thr", "m_auc", "use"):
        a, b = cf.get(k), pf.get(k)
        try:
            ok = close(float(a), float(b))
        except (TypeError, ValueError):
            ok = a == b
        print(f"{k}: C={a} py={b}{'' if ok else '  MISMATCH'}")
        bad += not ok
    print("PASS" if bad == 0 else f"FAIL ({bad})")
    sys.exit(bad != 0)


if __name__ == "__main__":
    main()
