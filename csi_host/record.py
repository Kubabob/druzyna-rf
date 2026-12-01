import argparse
import os
import time

from csi import DEFAULT_BAUD, LogWriter, SerialSource


def main():
    ap = argparse.ArgumentParser(description="Record raw CSI from RX nodes into <out>/<label>.csilog")
    ap.add_argument("ports", nargs="+")
    ap.add_argument("--label", required=True, help="phase name, e.g. empty / still / walk")
    ap.add_argument("--out", required=True)
    ap.add_argument("--delay", type=float, default=0.0, help="seconds to wait before recording")
    ap.add_argument("--duration", type=float, default=60.0)
    ap.add_argument("--baud", type=int, default=DEFAULT_BAUD)
    a = ap.parse_args()

    os.makedirs(a.out, exist_ok=True)
    path = os.path.join(a.out, f"{a.label}.csilog")
    src = SerialSource(a.ports, a.baud)

    end_wait = time.time() + a.delay
    while time.time() < end_wait:
        left = end_wait - time.time()
        print(f"\rstarting in {left:4.0f} s", end="", flush=True)
        for _ in src.frames(timeout=0.5):
            pass
    print(f"\nrecording '{a.label}' for {a.duration:.0f} s -> {path}", flush=True)

    out = LogWriter(path)
    counts = {}
    t_end = time.time() + a.duration
    while time.time() < t_end:
        for _, f, raw in src.frames(timeout=0.5):
            out.write(f, raw)
            counts[f.rx] = counts.get(f.rx, 0) + 1
    out.close()
    src.stop()
    for rx, n in sorted(counts.items()):
        print(f"  rx={rx}: {n} frames ({n / a.duration:.1f} fps)")


if __name__ == "__main__":
    main()
