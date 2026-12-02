import base64
import binascii
import queue
import struct
import threading
import time
from dataclasses import dataclass

import numpy as np
import serial

LINE_PREFIX = b"#C:"
FRAME_MAGIC = 0xC5A1
HDR = struct.Struct("<HBBIQ6s6sbbBBBBH")
LOG_REC = struct.Struct("<dH")
DEFAULT_BAUD = 921600


@dataclass
class Frame:
    host_ts: float
    seq: int
    ts_us: int
    rx: str
    tx: str
    rssi: int
    noise_floor: int
    channel: int
    sig_mode: int
    mcs: int
    cwb: int
    flags: int
    iq: bytes

    @property
    def csi(self):
        v = np.frombuffer(self.iq, dtype=np.int8).astype(np.float32).reshape(-1, 2)
        return v[:, 1] + 1j * v[:, 0]


def mac_str(b):
    return ":".join(f"{x:02x}" for x in b)


def decode_frame(raw, host_ts):
    if len(raw) < HDR.size:
        return None
    (magic, version, flags, seq, ts_us, rx, tx, rssi, nf, ch, sig, mcs, cwb,
     iq_len) = HDR.unpack_from(raw)
    if magic != FRAME_MAGIC or version != 1 or len(raw) != HDR.size + iq_len:
        return None
    return Frame(host_ts, seq, ts_us, mac_str(rx), mac_str(tx), rssi, nf, ch, sig, mcs, cwb,
                 flags, raw[HDR.size:])


def decode_line(line, host_ts):
    i = line.find(LINE_PREFIX)
    if i < 0:
        return None, None
    try:
        raw = base64.b64decode(line[i + len(LINE_PREFIX):].strip(), validate=True)
    except (binascii.Error, ValueError):
        return None, None
    return decode_frame(raw, host_ts), raw


class SerialSource:
    """Reads one or more RX nodes; frames from all ports land in one queue."""

    def __init__(self, ports, baud=DEFAULT_BAUD, reset=True, log=None):
        self.q = queue.Queue(maxsize=10000)
        self.stats = {}
        self.log = log
        self._stop = threading.Event()
        self._threads = [threading.Thread(target=self._pump, args=(p, baud, reset), daemon=True)
                         for p in ports]
        for t in self._threads:
            t.start()

    def _pump(self, port, baud, reset):
        s = serial.Serial(port, baud, timeout=1)
        if reset:
            s.dtr = False
            s.rts = True
            time.sleep(0.2)
            s.rts = False
        s.reset_input_buffer()
        st = self.stats.setdefault(port, {"frames": 0, "bad": 0, "text": 0})
        while not self._stop.is_set():
            line = s.readline()
            if not line:
                continue
            now = time.time()
            frame, raw = decode_line(line, now)
            if frame is None:
                if raw is None and LINE_PREFIX not in line:
                    st["text"] += 1
                    if self.log:
                        self.log(port, line.decode("utf-8", "replace").rstrip())
                else:
                    st["bad"] += 1
                continue
            st["frames"] += 1
            try:
                self.q.put_nowait((port, frame, raw))
            except queue.Full:
                pass
        s.close()

    def frames(self, timeout=1.0):
        try:
            yield self.q.get(timeout=timeout)
        except queue.Empty:
            return
        while True:
            try:
                yield self.q.get_nowait()
            except queue.Empty:
                return

    def stop(self):
        self._stop.set()


class LogWriter:
    def __init__(self, path):
        self.f = open(path, "ab")

    def write(self, frame, raw):
        self.f.write(LOG_REC.pack(frame.host_ts, len(raw)) + raw)

    def close(self):
        self.f.close()


def read_log(path):
    data = open(path, "rb").read()
    i = 0
    out = []
    while i + LOG_REC.size <= len(data):
        ts, n = LOG_REC.unpack_from(data, i)
        i += LOG_REC.size
        f = decode_frame(data[i:i + n], ts)
        i += n
        if f is not None:
            out.append(f)
    return out


def group_by_rx(frames, iq_len=None):
    """Return {rx_mac: (ts array, complex CSI matrix)} keeping the dominant CSI length."""
    by = {}
    for f in frames:
        by.setdefault(f.rx, []).append(f)
    out = {}
    for rx, fs in by.items():
        n = iq_len or max(set(len(f.iq) for f in fs), key=lambda L: sum(len(f.iq) == L for f in fs))
        fs = [f for f in fs if len(f.iq) == n]
        out[rx] = (np.array([f.host_ts for f in fs]), np.array([f.csi for f in fs]))
    return out


def active_mask(H, min_amp=2.0):
    return np.abs(H).mean(axis=0) > min_amp


def norm_amp(H):
    a = np.abs(H)
    return a / (a.mean(axis=1, keepdims=True) + 1e-6)


def features(H, ref=None):
    an = norm_amp(H)
    dphi = np.angle(H[:, 1:] * np.conj(H[:, :-1]))
    f = {
        "raw_std": float(np.abs(H).std(axis=0).mean()),
        "norm_std": float(an.std(axis=0).mean()),
        "norm_diff": float(np.abs(np.diff(an, axis=0)).mean()),
        "decorr": float(1 - np.diag(np.corrcoef(an), 1).mean()),
        "dphase_std": float(np.abs(np.angle(np.exp(1j * (dphi - dphi.mean(axis=0))))).mean()),
    }
    if ref is not None:
        f["ref_dist"] = float(np.linalg.norm(an.mean(axis=0) - ref) / np.linalg.norm(ref))
    return f


def windows(ts, H, t0, t1, win_s, min_frames=20):
    out = []
    t = t0
    while t + win_s <= t1:
        sel = (ts >= t) & (ts < t + win_s)
        if sel.sum() >= min_frames:
            out.append(H[sel])
        t += win_s
    return out


def auc(neg, pos):
    neg, pos = np.asarray(neg), np.asarray(pos)
    ranks = np.concatenate([neg, pos]).argsort().argsort() + 1
    return float((ranks[len(neg):].sum() - len(pos) * (len(pos) + 1) / 2) / (len(neg) * len(pos)))


def split_threshold(neg, pos):
    lo, hi = float(np.percentile(neg, 95)), float(np.percentile(pos, 5))
    if lo < hi:
        return float(np.sqrt(max(lo, 1e-9) * hi)), lo, hi
    return float((np.median(neg) + np.median(pos)) / 2), lo, hi
