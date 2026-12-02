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


class UdpGateway:
    """Talks to the gateway over its Wi-Fi UDP uplink; same interface as Gateway."""

    def __init__(self, listen_port, on_json, on_text=None, dest="", token=""):
        from udp_link import UdpLink
        ip, _, port = dest.rpartition(":") if dest else ("", "", "0")
        self.link = UdpLink(listen_port, on_json, on_text, ip, int(port or 0), token,
                            on_fail=lambda c: print(f"udp: no ack for '{c}'", flush=True))
        if not dest:
            deadline = time.time() + 5
            while self.link.peer is None and time.time() < deadline:
                time.sleep(0.1)
            if self.link.peer is None:
                raise SystemExit(f"nothing heard on udp :{listen_port}; pass --udp-dest IP:PORT")

    def send(self, cmd):
        self.link.send(cmd)

    def close(self):
        time.sleep(0.5)
        self.link.close()


def fmt_state(m):
    nodes = " | ".join(
        f"{n['rx'][-8:]}: {n['state']:<12} pr {n['pr']:4.1f}x mr {n['mr']:4.1f}x {n['n']:3d}f {n['rssi']}dBm"
        for n in m.get("nodes", []))
    return f"{time.strftime('%H:%M:%S')} {m['state']:<11} tx {m['tx'][-8:]} | {nodes or 'no nodes'}"


def fmt_cal(m):
    s = (f"[cal] {m.get('event', '?'):<12} {m.get('phase', '-'):<5} "
         f"{m.get('rx', '-')[-8:]} -> {m.get('tx', '-')[-8:]} {m.get('status', '')}")
    if m.get("windows"):
        s += f" windows={m['windows']}"
    if "p_thr" in m:
        s += (f" presence thr={m['p_thr']:.4f} (empty p95={m['p_lo']:.4f}, occupied p5={m['p_hi']:.4f})"
              f" motion {m['m_feat']} thr={m['m_thr']:.4f} auc={m['m_auc']:.2f} use={m['m_use']}")
    return s


class CalState:
    def __init__(self):
        self.targets = 3
        self.start = threading.Event()
        self.phase_done = threading.Event()
        self.done = threading.Event()
        self.aborted = False


def printer(raw, quiet_state=False, cal_state=None):
    def f(m):
        if raw:
            print(json.dumps(m), flush=True)
        elif m.get("ev") == "state":
            if not quiet_state:
                print(fmt_state(m), flush=True)
        elif m.get("ev") == "cal":
            print(fmt_cal(m), flush=True)
            if cal_state is not None:
                ev = m.get("event")
                if ev == "start":
                    cal_state.targets = int(m.get("targets", cal_state.targets))
                    cal_state.start.set()
                elif ev == "phase_done":
                    cal_state.phase_done.set()
                elif ev == "done":
                    cal_state.done.set()
                elif ev == "aborted":
                    cal_state.aborted = True
                    cal_state.done.set()
    return f


def countdown(seconds, label):
    for left in range(int(seconds), 0, -1):
        print(f"\r{label} in {left:3d} s ", end="", flush=True)
        time.sleep(1)
    print(f"\r{label} now{' ' * 10}", flush=True)


def calibrate(gw, duration, delay, cal_state):
    print(f"Round-robin calibration: {duration} s per target and phase.")
    cal_state.start.clear()
    gw.send(f"calib start {duration}")
    if not cal_state.start.wait(5):
        print("calibration did not start (run this on the coordinator, or check peers)")
        return
    for phase, prompt in PHASES:
        input(f"\n{prompt}, then press Enter (recording starts after {delay} s)... ")
        countdown(delay, f"recording '{phase}'")
        cal_state.phase_done.clear()
        gw.send(f"calib phase {phase}")
        timeout = (duration + 4) * cal_state.targets + 15
        print(f"waiting for the phase to finish (up to {timeout} s)...", flush=True)
        if not cal_state.phase_done.wait(timeout):
            print(f"warning: no phase_done for '{phase}', continuing", flush=True)
    cal_state.done.clear()
    gw.send("calib finalize")
    if not cal_state.done.wait(20):
        print("warning: no done event from calibration", flush=True)


def main():
    ap = argparse.ArgumentParser(description="Mesh gateway console: room state and guided calibration")
    ap.add_argument("port", help="gateway serial port, or udp:LISTEN_PORT for the Wi-Fi uplink")
    ap.add_argument("--udp-dest", metavar="IP:PORT", default="", help="gateway address (default: whoever sends)")
    ap.add_argument("--udp-token", default="", help="CONFIG_UPLINK_CMD_TOKEN, if set")
    ap.add_argument("--baud", type=int, default=DEFAULT_BAUD)
    ap.add_argument("--json", action="store_true", help="print raw JSON messages")
    ap.add_argument("--log", action="store_true", help="also print firmware log lines")
    sub = ap.add_subparsers(dest="cmd")
    sub.add_parser("watch", help="print room state every second (default)")
    c = sub.add_parser("calib", help="guided round-robin empty / still / walk calibration")
    c.add_argument("--duration", type=int, default=20)
    c.add_argument("--delay", type=int, default=10, help="seconds between Enter and recording")
    s = sub.add_parser("send", help="send one raw console command")
    s.add_argument("line", nargs="+")
    a = ap.parse_args()
    udp_port = int(a.port[4:]) if a.port.startswith("udp:") else None

    quiet = a.cmd == "calib"
    cal_state = CalState()
    on_text = (lambda t: print(t, flush=True)) if a.log else None
    if udp_port:
        gw = UdpGateway(udp_port, printer(a.json, quiet, cal_state), on_text, a.udp_dest, a.udp_token)
    else:
        gw = Gateway(a.port, a.baud, printer(a.json, quiet, cal_state), on_text)
    try:
        if a.cmd == "calib":
            calibrate(gw, a.duration, a.delay, cal_state)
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
