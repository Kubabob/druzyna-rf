import json
import random
import socket
import threading
import time

import serial

from gateway import JSON_PREFIX, Gateway


def route_line(hub, line):
    i = line.find(JSON_PREFIX)
    if i < 0:
        hub.ingest_text(line)
        return
    try:
        hub.ingest_json(json.loads(line[i + len(JSON_PREFIX):]))
    except json.JSONDecodeError:
        hub.ingest_text(line)


class _SupervisedGateway(Gateway):
    def __init__(self, port, baud, on_json, on_text, on_error):
        self.on_error = on_error
        super().__init__(port, baud, on_json, on_text)

    def _pump(self):
        try:
            super()._pump()
        except (serial.SerialException, OSError) as e:
            self.on_error(e)


class SerialSource:
    kind = "serial"

    def __init__(self, port, baud):
        self.port = port
        self.baud = baud
        self._gw = None
        self._stop = threading.Event()
        self._lost = threading.Event()
        self._t = None

    def describe(self):
        return f"serial {self.port} @ {self.baud}"

    def start(self, hub):
        self.hub = hub
        self._t = threading.Thread(target=self._supervise, daemon=True)
        self._t.start()

    def _supervise(self):
        while not self._stop.is_set():
            try:
                self._lost.clear()
                self._gw = _SupervisedGateway(self.port, self.baud, self.hub.ingest_json, self.hub.ingest_text,
                                              self._on_error)
                self.hub.source_status(True, f"connected to {self.port}")
            except (serial.SerialException, OSError) as e:
                self.hub.source_status(False, str(e))
                self._stop.wait(2)
                continue
            while not self._stop.is_set() and not self._lost.is_set():
                self._stop.wait(0.5)
            self._close_gw()
            if not self._stop.is_set():
                self._stop.wait(2)

    def _on_error(self, e):
        self.hub.source_status(False, f"lost {self.port}: {e}")
        self._lost.set()

    def _close_gw(self):
        gw, self._gw = self._gw, None
        if gw is not None:
            try:
                gw.close()
            except (serial.SerialException, OSError):
                pass

    def send(self, line):
        if self._gw is None:
            raise RuntimeError("serial port not connected")
        self._gw.send(line)

    def stop(self):
        self._stop.set()
        if self._t:
            self._t.join(timeout=3)
        self._close_gw()


class UdpSource:
    """Text lines per datagram: gateway UART format, or bare JSON from the firmware uplink.

    The firmware uplink (CONFIG_UPLINK_ENABLE) is one-way and sends an "agg" report every
    CONFIG_UPLINK_INTERVAL_S seconds; console commands only work with a UDP peer that accepts them."""

    kind = "udp"

    def __init__(self, listen_port, dest_ip="", dest_port=0):
        self.listen_port = listen_port
        self.dest_ip = dest_ip
        self.dest_port = dest_port
        self._peer = None
        self._sock = None
        self._stop = threading.Event()
        self._t = None

    def describe(self):
        dest = f"{self.dest_ip}:{self.dest_port}" if self.dest_ip else "last sender"
        return f"udp listen :{self.listen_port}, commands to {dest}"

    def start(self, hub):
        self.hub = hub
        try:
            self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            self._sock.bind(("0.0.0.0", self.listen_port))
            self._sock.settimeout(0.5)
        except OSError as e:
            hub.source_status(False, f"udp bind :{self.listen_port}: {e}")
            return
        hub.source_status(True, f"listening on udp :{self.listen_port}")
        self._t = threading.Thread(target=self._pump, daemon=True)
        self._t.start()

    def _pump(self):
        while not self._stop.is_set():
            try:
                data, addr = self._sock.recvfrom(65535)
            except socket.timeout:
                continue
            except OSError:
                return
            self._peer = addr
            for line in data.decode("utf-8", "replace").splitlines():
                line = line.strip()
                if line.startswith("{"):
                    try:
                        self.hub.ingest_json(json.loads(line))
                        continue
                    except json.JSONDecodeError:
                        pass
                if line:
                    route_line(self.hub, line)

    def send(self, line):
        if self._sock is None:
            raise RuntimeError("udp socket not open")
        if self.dest_ip and self.dest_port:
            target = (self.dest_ip, self.dest_port)
        elif self._peer:
            target = (self._peer[0], self.dest_port or self._peer[1])
        else:
            raise RuntimeError("no udp destination set and nothing received yet")
        self._sock.sendto((line + "\n").encode(), target)

    def stop(self):
        self._stop.set()
        if self._t:
            self._t.join(timeout=2)
        if self._sock:
            self._sock.close()


class ReplaySource:
    kind = "replay"

    def __init__(self, path, speed=1.0):
        self.path = path
        self.speed = speed
        self._stop = threading.Event()
        self._t = None

    def describe(self):
        return f"replay {self.path} x{self.speed:g}"

    def start(self, hub):
        self.hub = hub
        self._t = threading.Thread(target=self._pump, daemon=True)
        self._t.start()

    def _pump(self):
        try:
            f = open(self.path)
        except OSError as e:
            self.hub.source_status(False, str(e))
            return
        self.hub.source_status(True, f"replaying {self.path}")
        t0 = None
        start = time.time()
        with f:
            for raw in f:
                if self._stop.is_set():
                    return
                try:
                    rec = json.loads(raw)
                except json.JSONDecodeError:
                    continue
                t0 = rec["t"] if t0 is None else t0
                delay = (rec["t"] - t0) / self.speed - (time.time() - start)
                if delay > 0 and self._stop.wait(delay):
                    return
                if "j" in rec:
                    self.hub.ingest_json(rec["j"])
                elif "l" in rec:
                    self.hub.ingest_text(rec["l"])
                elif "m" in rec:
                    self.hub.publish({"type": "marker", "text": rec["m"], "replayed": True})
                elif "c" in rec:
                    self.hub.publish({"type": "sent", "line": rec["c"], "replayed": True})
        self.hub.source_status(False, "replay finished")

    def send(self, line):
        raise RuntimeError("replay source does not accept commands")

    def stop(self):
        self._stop.set()
        if self._t:
            self._t.join(timeout=2)


class FakeSource:
    """Simulated gateway console output for working on the dashboard without hardware."""

    kind = "fake"
    COORD = "24:0a:c4:00:00:00"
    SELF = "24:0a:c4:00:00:01"
    RX = ("24:0a:c4:00:00:01", "24:0a:c4:00:00:02", "24:0a:c4:00:00:03")
    PEERS = ("24:0a:c4:00:00:00", "24:0a:c4:00:00:02", "24:0a:c4:00:00:03")
    SCENE = (("EMPTY", 25), ("STILL", 20), ("MOVING", 20))

    def __init__(self):
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self._t = None
        self._t0 = time.time()
        self._cal_until = 0.0
        self._pending = []
        self._session = None
        self._cal_dur = 20
        self._slot = 0
        self._rssi = {m: random.randint(-70, -45) for m in self.PEERS}

    def describe(self):
        return "simulated gateway"

    def start(self, hub):
        self.hub = hub
        hub.source_status(True, "simulator running")
        self._t = threading.Thread(target=self._run, daemon=True)
        self._t.start()

    def _up(self):
        return int((time.time() - self._t0) * 1000) + 5000

    def _log(self, lvl, tag, msg):
        self.hub.ingest_text(f"{lvl} ({self._up()}) {tag}: {msg}")

    def _json(self, m):
        m.setdefault("t", self._up())
        self.hub.ingest_json(m)

    def _offline(self, now):
        return 60 <= (now - self._t0) % 120 < 72

    def _topology(self, now):
        peers = [p for p in self.PEERS if not (p == self.RX[2] and self._offline(now))]
        n = len(peers) + 1
        mode = "STANDALONE" if n == 1 else "PAIR_LINK" if n == 2 else "MESH_TDMA"
        self._log("I", "MESH_DISCOVERY", "=== TOPOLOGY RECONFIGURED ===")
        self._log("I", "MESH_DISCOVERY",
                  f"Mode: {mode} | Total Nodes: {n} | Coordinator: {self.COORD} (REMOTE) | Epoch: 3")
        for p in peers:
            self._log("I", "MESH_DISCOVERY", f"  Link: {self.SELF} <-> {p} | RSSI: {self._rssi[p]} dBm")

    def _run(self):
        self._log("I", "MESH_DISCOVERY", f"Node initialized. Own MAC: {self.SELF} on Channel 6 (gateway)")
        for p in self.PEERS:
            self._log("I", "MESH_DISCOVERY", f"[JOIN] New node detected: {p} (RSSI: {self._rssi[p]} dBm)")
        self._topology(time.time())
        self._log("I", "MESH_DISCOVERY", f"[ROLE] RECEIVER, coordinator {self.COORD}")
        self._log("I", "csi_node", "CSI capture ready")
        self._log("I", "gateway", "console ready (gateway), type 'help'")
        last_state = last_hb = last_stats = time.time()
        was_offline = False
        mr_bias = {m: random.uniform(0.8, 1.2) for m in self.RX}
        while not self._stop.wait(0.1):
            now = time.time()
            with self._lock:
                due = [p for p in self._pending if p[0] <= now]
                self._pending = [p for p in self._pending if p[0] > now]
            for _, fn in due:
                fn()
            off = self._offline(now)
            if off != was_offline:
                if off:
                    self._log("W", "MESH_DISCOVERY", f"[LEAVE] Node timeout: {self.RX[2]}")
                else:
                    self._log("I", "MESH_DISCOVERY",
                              f"[JOIN] New node detected: {self.RX[2]} (RSSI: {self._rssi[self.RX[2]]} dBm)")
                self._topology(now)
                was_offline = off
            if now - last_hb >= 2:
                last_hb = now
                peers = len(self.PEERS) - (1 if off else 0)
                self._log("I", "MESH_DISCOVERY",
                          f"[HEARTBEAT] Self: {self.SELF} | Role: WORKER | Active Peers: {peers} | Epoch: 3 | GATEWAY")
            if now - last_stats >= 5:
                last_stats = now
                self._log("I", "csi_node", f"csi={random.uniform(96, 100):.1f}/s dropped={random.randint(0, 3)} "
                                           f"over_cap=0 mode=1 state={self._scene(now)} "
                                           f"heap={random.randint(150000, 152000)}")
                if random.random() < 0.15:
                    self._log("W", "csi_node", "command queue full")
            if now - last_state >= 1:
                last_state = now
                self._emit_state(now, off, mr_bias)

    def _scene(self, now):
        t = (now - self._t0) % sum(d for _, d in self.SCENE)
        for name, d in self.SCENE:
            if t < d:
                return name
            t -= d
        return "EMPTY"

    def _emit_state(self, now, off, mr_bias):
        scene = self._scene(now)
        calibrating = now < self._cal_until
        nodes = []
        for i, rx in enumerate(self.RX):
            if rx == self.RX[2] and off:
                continue
            pr = {"EMPTY": 0.5, "STILL": 1.6, "MOVING": 2.2}[scene] * random.uniform(0.75, 1.25) * (1 + 0.1 * i)
            mr = {"EMPTY": 0.3, "STILL": 0.5, "MOVING": 1.8}[scene] * random.uniform(0.7, 1.3) * mr_bias[rx]
            state = "CALIBRATING" if calibrating else (
                "MOVING" if mr > 1 else "STILL" if pr > 1 else "EMPTY")
            nodes.append({"rx": rx, "tx": self.COORD, "state": state, "pr": round(pr, 2), "mr": round(mr, 2),
                          "n": random.randint(95, 100), "rssi": self._rssi[self.COORD] + random.randint(-3, 3) - 5 * i,
                          "cal": 1, "mu": 1 if i != 2 else 0})
        room = "CALIBRATING" if calibrating else "MOVING" if any(n["state"] == "MOVING" for n in nodes) else \
            "STILL" if any(n["state"] == "STILL" for n in nodes) else "EMPTY"
        self._json({"ev": "state", "tx": self.COORD, "state": room, "nodes": nodes})

    def _later(self, delay, fn):
        with self._lock:
            self._pending.append((time.time() + delay, fn))

    def _targets(self):
        return (self.COORD,) + self.RX

    def _cal(self, event, **kw):
        self._json({"ev": "cal", "session": self._session, "event": event, **kw})

    def _cal_link(self, event, slot, phase, rx, tx, status="ok", windows=0, extra=False):
        m = {"slot": slot, "phase": phase, "rx": rx, "tx": tx, "status": status, "windows": windows}
        if extra and status == "ok":
            i = self.RX.index(rx) if rx in self.RX else 0
            m.update({"n_active": 52 + i, "p_thr": 0.0123 + i * 0.002, "p_lo": 0.008, "p_hi": 0.021,
                      "m_feat": "dphase_std" if i != 2 else "norm_std", "m_thr": 0.31 + i * 0.05,
                      "m_auc": 0.97 if i != 2 else 0.82, "m_use": 1 if i != 2 else 0})
        self._cal(event, **m)

    def _cal_phase(self, phase):
        session, dur, targets = self._session, self._cal_dur, self._targets()
        self._cal("phase_start", phase=phase)
        self._cal_until = time.time() + dur * len(targets)
        for k, tx in enumerate(targets):
            def slot_done(k=k, tx=tx):
                if self._session != session:
                    return
                self._slot += 1
                for rx in targets:
                    if rx != tx:
                        self._cal_link("slot_done", self._slot, phase, rx, tx, windows=dur * 2 - 3)
                if k == len(targets) - 1:
                    self._cal("phase_done", phase=phase, ok=len(targets), targets=len(targets))
            self._later(dur * (k + 1), slot_done)

    def _cal_finalize(self):
        targets = self._targets()
        n = 0
        for tx in targets:
            for rx in targets:
                if rx != tx:
                    self._cal_link("link", self._slot, "-", rx, tx, windows=40, extra=True)
                    n += 1
        self._cal("done", links=n, targets=len(targets))
        self._session = None

    def send(self, line):
        argv = line.split()
        if not argv:
            return
        if argv[0] == "help":
            for t in ("commands:", "  calib start [s]", "  calib phase empty|still|walk", "  calib finalize",
                      "  calib abort", "  calib status", "  status", "  gw on|off"):
                self.hub.ingest_text(t)
        elif argv[0] == "status":
            self.hub.ingest_text(f"self {self.SELF} role RECEIVER, coordinator {self.COORD}, gateway {self.SELF} (self)")
            self._emit_state(time.time(), self._offline(time.time()), {m: 1.0 for m in self.RX})
        elif argv[0] == "calib" and len(argv) >= 2:
            self._calib_cmd(argv[1:])
        elif argv[0] == "gw":
            self.hub.ingest_text("gateway on: ESP_OK, rebooting")
        else:
            self.hub.ingest_text("unknown command, try 'help'")

    def _calib_cmd(self, args):
        sub = args[0]
        if sub in ("empty", "still", "walk"):
            args, sub = ["phase", sub], "phase"
        if sub == "start":
            if self._session is not None:
                self.hub.ingest_text("calibration already active")
                return
            self._session = random.randint(1, 2**32 - 1)
            self._cal_dur = int(args[1]) if len(args) > 1 else 20
            self._slot = 0
            self._cal("start", targets=len(self._targets()), duration=self._cal_dur)
            self.hub.ingest_text(f"calibration: {len(self._targets())} target(s). "
                                 "Leave the room, then run 'calib phase empty'")
        elif self._session is None and sub in ("phase", "finalize", "abort"):
            self.hub.ingest_text("calibration: run 'calib start' first" if sub != "abort"
                                 else "calibration: no active session")
        elif sub == "phase" and len(args) > 1 and args[1] in ("empty", "still", "walk"):
            self._cal_phase(args[1])
        elif sub == "finalize":
            self._later(1.0, self._cal_finalize)
        elif sub == "abort":
            self._cal("aborted")
            self._session = None
            self._cal_until = 0
        elif sub == "status":
            self.hub.ingest_text(f"calibration: {'active' if self._session else 'idle'} session={self._session or 0} "
                                 f"targets={len(self._targets())} duration={self._cal_dur}")
        else:
            self.hub.ingest_text("unknown command, try 'help'")

    def stop(self):
        self._stop.set()
        if self._t:
            self._t.join(timeout=2)


def make_source(cfg):
    kind = cfg.get("source", "serial")
    if kind == "serial":
        return SerialSource(cfg["serial_port"], int(cfg["baud"]))
    if kind == "udp":
        return UdpSource(int(cfg["udp_listen"]), cfg.get("udp_dest_ip", ""), int(cfg.get("udp_dest_port") or 0))
    if kind == "replay":
        return ReplaySource(cfg["replay_file"], float(cfg.get("replay_speed", 1.0)))
    if kind == "fake":
        return FakeSource()
    raise ValueError(f"unknown source {kind!r}")
