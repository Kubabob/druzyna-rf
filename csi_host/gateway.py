import argparse
import json
import sys
import threading
import time

import serial

from csi import DEFAULT_BAUD

JSON_PREFIX = "#J:"
PHASES = (
    ("empty", "Leave the room"),
    ("still", "Sit or stand still in the room"),
    ("walk", "Walk around the room"),
)


class Gateway:
    """Talks to the mesh gateway node over its console UART."""

    def __init__(self, port, baud, on_json, on_text=None):
        self.s = serial.Serial()
        self.s.port = port
        self.s.baudrate = baud
        self.s.timeout = 0.5
        self.s.dtr = False
        self.s.rts = False
        self.s.open()
        self.on_json = on_json
        self.on_text = on_text
        self._stop = threading.Event()
        self._t = threading.Thread(target=self._pump, daemon=True)
        self._t.start()

    def _pump(self):
        while not self._stop.is_set():
            line = self.s.readline().decode("utf-8", "replace").rstrip()
            if not line:
                continue
            i = line.find(JSON_PREFIX)
            if i >= 0:
                try:
                    self.on_json(json.loads(line[i + len(JSON_PREFIX):]))
                except json.JSONDecodeError:
                    pass
            elif self.on_text:
                self.on_text(line)

    def send(self, cmd):
        self.s.write((cmd + "\n").encode())
        self.s.flush()

    def close(self):
        self._stop.set()
        self._t.join(timeout=1)
        self.s.close()


def fmt_state(m):
    nodes = " | ".join(
        f"{n['rx'][-8:]}: {n['state']:<12} pr {n['pr']:4.1f}x mr {n['mr']:4.1f}x {n['n']:3d}f {n['rssi']}dBm"
        for n in m.get("nodes", []))
    return f"{time.strftime('%H:%M:%S')} {m['state']:<11} tx {m['tx'][-8:]} | {nodes or 'no nodes'}"


def fmt_cal(m):
    s = f"[cal] {m['rx']} {m['event']} {m['phase']} {m['status']}"
    if m.get("windows"):
        s += f" windows={m['windows']}"
    if "p_thr" in m:
        s += (f" presence thr={m['p_thr']:.4f} (empty p95={m['p_lo']:.4f}, occupied p5={m['p_hi']:.4f})"
              f" motion {m['m_feat']} thr={m['m_thr']:.4f} auc={m['m_auc']:.2f} use={m['m_use']}")
    return s


def printer(raw, quiet_state=False):
    def f(m):
        if raw:
            print(json.dumps(m), flush=True)
        elif m.get("ev") == "state":
            if not quiet_state:
                print(fmt_state(m), flush=True)
        elif m.get("ev") == "cal":
            print(fmt_cal(m), flush=True)
    return f


def countdown(seconds, label):
    for left in range(int(seconds), 0, -1):
        print(f"\r{label} in {left:3d} s ", end="", flush=True)
        time.sleep(1)
    print(f"\r{label} now{' ' * 10}", flush=True)


def calibrate(gw, duration, delay):
    print("Calibration: three phases of", duration, "s. All receivers record at the same time.")
    for phase, prompt in PHASES:
        input(f"\n{prompt}, then press Enter (recording starts after {delay} s)... ")
        countdown(delay, f"recording '{phase}'")
        gw.send(f"calib {phase} {duration}")
        countdown(duration + 3, f"'{phase}' done")
    gw.send("calib finish")
    time.sleep(2)


def main():
    ap = argparse.ArgumentParser(description="Mesh gateway console: room state and guided calibration")
    ap.add_argument("port")
    ap.add_argument("--baud", type=int, default=DEFAULT_BAUD)
    ap.add_argument("--json", action="store_true", help="print raw JSON messages")
    ap.add_argument("--log", action="store_true", help="also print firmware log lines")
    sub = ap.add_subparsers(dest="cmd")
    sub.add_parser("watch", help="print room state every second (default)")
    c = sub.add_parser("calib", help="guided empty / still / walk calibration")
    c.add_argument("--duration", type=int, default=60)
    c.add_argument("--delay", type=int, default=10, help="seconds between Enter and recording")
    r = sub.add_parser("recal", help="refresh the empty-room reference")
    r.add_argument("seconds", type=int, nargs="?", default=60)
    r.add_argument("--delay", type=int, default=30)
    s = sub.add_parser("send", help="send one raw console command")
    s.add_argument("line", nargs="+")
    a = ap.parse_args()

    quiet = a.cmd in ("calib", "recal")
    gw = Gateway(a.port, a.baud, printer(a.json, quiet), (lambda t: print(t, flush=True)) if a.log else None)
    try:
        if a.cmd == "calib":
            calibrate(gw, a.duration, a.delay)
        elif a.cmd == "recal":
            countdown(a.delay, "recalibration (room must be empty)")
            gw.send(f"recal {a.seconds}")
            countdown(a.seconds + 3, "recalibration done")
        elif a.cmd == "send":
            gw.send(" ".join(a.line))
            time.sleep(1.5)
        else:
            while True:
                time.sleep(1)
    except KeyboardInterrupt:
        pass
    finally:
        gw.close()


if __name__ == "__main__":
    sys.exit(main())
