"""Two-way UDP link to the mesh gateway (firmware CONFIG_UPLINK_ENABLE).

The gateway sends its console output as text lines ('#J:' events, command
replies) plus bare-JSON "agg" reports, and runs console commands it receives.
A blank datagram every KEEPALIVE_S keeps the host firewall's connection
tracking open, so the gateway's output gets in even when the listen port is
not opened in the firewall (it needs a known destination: --udp-dest).

Commands carry an id ('@17 calib start 20'); the gateway answers
'#J:{"ev":"ack","id":17}' and does not rerun a repeated id, so a command
without an ack is resent a few times.
"""

import itertools
import json
import socket
import threading
import time

JSON_PREFIX = "#J:"
KEEPALIVE_S = 15
DEDUP_S = 3  # the gateway sends calibration events twice; drop the copy


class UdpLink:
    def __init__(self, listen_port, on_json, on_text=None, dest_ip="", dest_port=0, token="",
                 retries=3, ack_timeout=1.0, on_fail=None):
        self.listen_port = listen_port
        self.on_json = on_json
        self.on_text = on_text
        self.dest_ip = dest_ip
        self.dest_port = dest_port
        self.token = token
        self.retries = retries
        self.ack_timeout = ack_timeout
        self.on_fail = on_fail
        self.peer = None
        self._ids = itertools.count(int(time.time()) % 100000 * 10 + 1)
        self._pending = {}
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._next_keepalive = 0.0
        self._recent = {}
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind(("0.0.0.0", listen_port))
        self._sock.settimeout(0.1)
        self._t = threading.Thread(target=self._pump, daemon=True)
        self._t.start()

    def destination(self):
        if self.dest_ip:
            return self.dest_ip, self.dest_port or self.listen_port
        if self.peer:
            return self.peer[0], self.dest_port or self.peer[1]
        return None

    def send(self, cmd):
        """Sends one console command; returns its id. Raises if no destination is known yet."""
        dest = self.destination()
        if dest is None:
            raise RuntimeError("no gateway address yet: set a destination or wait for its first datagram")
        cid = next(self._ids)
        line = f"{self.token + ' ' if self.token else ''}@{cid} {cmd}\n".encode()
        with self._lock:
            self._pending[cid] = [line, 1, time.time() + self.ack_timeout, cmd]
        self._sendto(line, dest)
        return cid

    def _sendto(self, data, dest):
        """Network errors (e.g. the host's Wi-Fi dropping) must not kill the link:
        an unsent command is resent by _retry(), a keepalive by the next one."""
        try:
            self._sock.sendto(data, dest)
        except OSError:
            pass

    def _duplicate(self, line):
        if '"ev":"cal"' not in line:
            return False
        now = time.time()
        self._recent = {k: t for k, t in self._recent.items() if now - t < DEDUP_S}
        if line in self._recent:
            return True
        self._recent[line] = now
        return False

    def _line(self, line):
        line = line.strip()
        if not line or self._duplicate(line):
            return
        i = line.find(JSON_PREFIX)
        if i >= 0 or line.startswith("{"):
            try:
                m = json.loads(line[i + len(JSON_PREFIX):] if i >= 0 else line)
            except json.JSONDecodeError:
                m = None
            if isinstance(m, dict):
                if m.get("ev") == "ack":
                    with self._lock:
                        self._pending.pop(m.get("id"), None)
                    return
                self.on_json(m)
                return
        if self.on_text:
            self.on_text(line)

    def _retry(self):
        now = time.time()
        resend, failed = [], []
        with self._lock:
            for cid, p in list(self._pending.items()):
                if now < p[2]:
                    continue
                if p[1] > self.retries:
                    failed.append(p[3])
                    del self._pending[cid]
                else:
                    p[1] += 1
                    p[2] = now + self.ack_timeout
                    resend.append(p[0])
        dest = self.destination()
        if dest and now >= self._next_keepalive:
            self._next_keepalive = now + KEEPALIVE_S
            self._sendto(b"\n", dest)
        for line in resend:
            if dest:
                self._sendto(line, dest)
        for cmd in failed:
            if self.on_fail:
                self.on_fail(cmd)

    def _pump(self):
        while not self._stop.is_set():
            try:
                data, addr = self._sock.recvfrom(65535)
            except socket.timeout:
                data = None
            except OSError:
                if self._stop.is_set():
                    return
                time.sleep(0.5)
                data = None
            if data:
                self.peer = addr
                for line in data.decode("utf-8", "replace").splitlines():
                    self._line(line)
            self._retry()

    def close(self):
        self._stop.set()
        self._t.join(timeout=1)
        self._sock.close()
