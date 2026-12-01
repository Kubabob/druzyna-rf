import argparse
import time

import numpy as np

from csi import DEFAULT_BAUD, SerialSource


def main():
    ap = argparse.ArgumentParser(description="Live per-RX frame rate, RSSI and CSI shape")
    ap.add_argument("ports", nargs="+")
    ap.add_argument("--baud", type=int, default=DEFAULT_BAUD)
    ap.add_argument("--log", action="store_true", help="print node text output")
    a = ap.parse_args()

    src = SerialSource(a.ports, a.baud, log=(lambda p, l: print(f"[{p}] {l}")) if a.log else None)
    acc = {}
    t0 = time.time()
    while True:
        for port, f, _ in src.frames():
            d = acc.setdefault(f.rx, {"n": 0, "rssi": [], "tx": set(), "len": set(), "port": port})
            d["n"] += 1
            d["rssi"].append(f.rssi)
            d["tx"].add(f.tx)
            d["len"].add(len(f.iq))
        if time.time() - t0 >= 1.0:
            dt = time.time() - t0
            parts = []
            for rx, d in sorted(acc.items()):
                rssi = np.mean(d["rssi"]) if d["rssi"] else float("nan")
                parts.append(f"{d['port']} rx={rx} {d['n'] / dt:5.1f} fps rssi={rssi:6.1f} "
                             f"tx={','.join(sorted(d['tx']))} len={sorted(d['len'])}")
                d.update(n=0, rssi=[], tx=set(), len=set())
            print(time.strftime("%H:%M:%S"), " | ".join(parts) or "no frames", flush=True)
            t0 = time.time()


if __name__ == "__main__":
    main()
