import json
import queue
import re
import threading
import time
from collections import deque
from pathlib import Path

from .demo import Demo

ANSI = re.compile(r"\x1b\[[0-9;]*m")
LOG = re.compile(r"^([EWIDV]) \((\d+)\) ([^:]+): ?(.*)$")
MAC = r"([0-9a-f]{2}(?::[0-9a-f]{2}){5})"

MESH_PATTERNS = (
    ("boot", re.compile(rf"Node initialized\. Own MAC: {MAC} on Channel (\d+)( \(gateway\))?"),
     lambda m: {"mac": m[1], "channel": int(m[2]), "gateway": bool(m[3])}),
    ("join", re.compile(rf"\[JOIN\] New node detected: {MAC} \(RSSI: (-?\d+) dBm\)"),
     lambda m: {"mac": m[1], "rssi": int(m[2])}),
    ("leave", re.compile(rf"\[LEAVE\] Node timeout: {MAC}"), lambda m: {"mac": m[1]}),
    ("evict", re.compile(rf"\[EVICT\] Peer table full, dropping {MAC}"), lambda m: {"mac": m[1]}),
    ("role", re.compile(rf"\[ROLE\] (SOUNDER|RECEIVER)[^,]*, coordinator {MAC}"),
     lambda m: {"role": m[1], "coordinator": m[2]}),
    ("topology", re.compile(rf"Mode: (\w+) \| Total Nodes: (\d+) \| Coordinator: {MAC} \((SELF|REMOTE)\) \| Epoch: (\d+)"),
     lambda m: {"mode": m[1], "total": int(m[2]), "coordinator": m[3], "self_coord": m[4] == "SELF",
                "epoch": int(m[5])}),
    ("link", re.compile(rf"Link: {MAC} <-> {MAC} \| RSSI: (-?\d+) dBm"),
     lambda m: {"a": m[1], "b": m[2], "rssi": int(m[3])}),
    ("heartbeat", re.compile(rf"\[HEARTBEAT\] Self: {MAC} \| Role: (\w+) \| Active Peers: (\d+) \| Epoch: (\d+)( \| GATEWAY)?"),
     lambda m: {"mac": m[1], "role": m[2], "peers": int(m[3]), "epoch": int(m[4]), "gateway": bool(m[5])}),
    ("rx_stats", re.compile(r"csi=([\d.]+)/s dropped=(\d+) over_cap=(\d+) mode=(\d+) state=(\w+) heap=(\d+)"),
     lambda m: {"csi_rate": float(m[1]), "dropped": int(m[2]), "over_cap": int(m[3]), "mode": int(m[4]),
                "state": m[5], "heap": int(m[6])}),
    ("sounder_stats", re.compile(r"sounding ([\d.]+)/s fails=(\d+)"),
     lambda m: {"rate": float(m[1]), "fails": int(m[2])}),
    ("state_change", re.compile(r"state (\w+) -> (\w+) \(pr=([\d.]+) mr=([\d.]+) n=(\d+)\)"),
     lambda m: {"from": m[1], "to": m[2], "pr": float(m[3]), "mr": float(m[4]), "n": int(m[5])}),
)


def parse_text(line):
    line = ANSI.sub("", line).rstrip()
    if not line:
        return []
    m = LOG.match(line)
    if not m:
        return [{"type": "log", "level": "-", "uptime_ms": None, "tag": "", "msg": line}]
    level, up, tag, msg = m[1], int(m[2]), m[3], m[4]
    out = [{"type": "log", "level": level, "uptime_ms": up, "tag": tag, "msg": msg}]
    for kind, rx, conv in MESH_PATTERNS:
        mm = rx.search(msg)
        if mm:
            out.append({"type": "mesh", "kind": kind, "uptime_ms": up, **conv(mm)})
            break
    return out


def parse_json(m):
    ev = m.get("ev")
    if ev in ("state", "cal"):
        return [{**m, "type": ev}]
    if ev == "agg" and isinstance(m.get("snapshot"), dict):
        return [{**m["snapshot"], "type": "state"}, {"type": "json", "data": {k: v for k, v in m.items() if k != "snapshot"}}]
    return [{"type": "json", "data": m}]


class Hub:
    def __init__(self, rec_dir, history=20000):
        self.rec_dir = Path(rec_dir)
        self._lock = threading.Lock()
        self._clients = set()
        self._history = deque(maxlen=history)
        self._rec = None
        self._rec_path = None
        self._rec_t0 = None
        self.source = None
        self.raw_csi_lines = 0
        self.status = {"ok": False, "text": "no source"}
        self.demo = Demo()

    def _emit(self, events, raw=None):
        ts = time.time()
        with self._lock:
            if raw is not None and self._rec is not None:
                self._rec.write(json.dumps({"t": ts, **raw}) + "\n")
            for e in events:
                e["ts"] = ts
                self._history.append(e)
                for q in self._clients:
                    try:
                        q.put_nowait(e)
                    except queue.Full:
                        pass

    def ingest_json(self, m):
        shown = m
        if m.get("ev") == "state":
            shown = self.demo.apply(m)
        elif m.get("ev") == "agg" and isinstance(m.get("snapshot"), dict):
            shown = {**m, "snapshot": self.demo.apply(m["snapshot"])}
        self._emit(parse_json(shown), {"j": m})

    def set_demo(self, state):
        self.demo.set(state)
        self.publish({"type": "demo", **self.demo.info()})

    def ingest_text(self, line):
        if "#C:" in line:
            self.raw_csi_lines += 1
            return
        self._emit(parse_text(line), {"l": line})

    def publish(self, event, raw=None):
        self._emit([event], raw)

    def source_status(self, ok, text):
        self.status = {"ok": ok, "text": text}
        self.publish({"type": "source", "ok": ok, "text": text,
                      "desc": self.source.describe() if self.source else ""})

    def subscribe(self):
        q = queue.Queue(maxsize=10000)
        with self._lock:
            snapshot = list(self._history)
            self._clients.add(q)
        return q, snapshot

    def unsubscribe(self, q):
        with self._lock:
            self._clients.discard(q)

    def set_source(self, src):
        old, self.source = self.source, None
        if old is not None:
            old.stop()
        self.source = src
        self.publish({"type": "source", "ok": False, "text": "starting", "desc": src.describe()})
        src.start(self)

    def send(self, line):
        if self.source is None:
            raise RuntimeError("no source")
        self.publish({"type": "sent", "line": line}, {"c": line})
        try:
            self.source.send(line)
        except (RuntimeError, OSError) as e:
            self.publish({"type": "log", "level": "E", "uptime_ms": None, "tag": "dashboard",
                          "msg": f"send '{line}' failed: {e}"})
            raise RuntimeError(str(e)) from e

    def marker(self, text):
        self.publish({"type": "marker", "text": text}, {"m": text})

    def start_recording(self, name=None):
        with self._lock:
            if self._rec is not None:
                return str(self._rec_path)
            self.rec_dir.mkdir(parents=True, exist_ok=True)
            stem = time.strftime("%Y%m%d-%H%M%S") + (f"-{re.sub(r'[^A-Za-z0-9_-]+', '_', name)}" if name else "")
            self._rec_path = self.rec_dir / f"{stem}.jsonl"
            self._rec = open(self._rec_path, "a", buffering=1)
            self._rec_t0 = time.time()
        self.publish({"type": "recording", "active": True, "path": str(self._rec_path), "since": self._rec_t0})
        return str(self._rec_path)

    def stop_recording(self):
        with self._lock:
            rec, self._rec = self._rec, None
            path = self._rec_path
        if rec is not None:
            rec.close()
        self.publish({"type": "recording", "active": False, "path": str(path) if path else None})
        return str(path) if path else None

    def recording(self):
        return {"active": self._rec is not None, "path": str(self._rec_path) if self._rec_path else None,
                "since": self._rec_t0}

    def close(self):
        if self.source is not None:
            self.source.stop()
        self.stop_recording()
