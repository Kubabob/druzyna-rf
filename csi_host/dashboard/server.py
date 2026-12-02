import json
import mimetypes
import queue
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from .sources import make_source

STATIC = Path(__file__).parent / "static"
SETTINGS_KEYS = ("source", "serial_port", "baud", "udp_listen", "udp_dest_ip", "udp_dest_port", "udp_token", "replay_file",
                 "replay_speed")


class Config:
    DEFAULTS = {
        "source": "serial",
        "serial_port": "/dev/ttyUSB0",
        "baud": 921600,
        "udp_listen": 5005,
        "udp_dest_ip": "",
        "udp_dest_port": 0,
        "udp_token": "",
        "replay_file": "",
        "replay_speed": 1.0,
        "aliases": {},
    }

    def __init__(self, path):
        self.path = Path(path)
        self.lock = threading.Lock()
        self.data = dict(self.DEFAULTS)
        if self.path.exists():
            try:
                self.data.update(json.loads(self.path.read_text()))
            except (OSError, json.JSONDecodeError):
                pass

    def save(self):
        with self.lock:
            self.path.write_text(json.dumps(self.data, indent=2) + "\n")


def make_handler(hub, cfg):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def _json(self, obj, code=200):
            body = json.dumps(obj).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def _body(self):
            n = int(self.headers.get("Content-Length") or 0)
            if n == 0:
                return {}
            return json.loads(self.rfile.read(n))

        def do_GET(self):
            path = self.path.split("?", 1)[0]
            if path == "/api/events":
                return self._events()
            if path == "/api/status":
                return self._json(self._status())
            if path == "/api/demo":
                return self._json(hub.demo.info())
            name = "index.html" if path == "/" else path.removeprefix("/static/")
            f = (STATIC / name).resolve()
            if not f.is_file() or STATIC.resolve() not in f.parents:
                return self._json({"error": "not found"}, 404)
            body = f.read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", mimetypes.guess_type(f.name)[0] or "application/octet-stream")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            self.wfile.write(body)

        def _status(self):
            return {
                "source": hub.source.describe() if hub.source else None,
                "source_ok": hub.status["ok"],
                "source_text": hub.status["text"],
                "recording": hub.recording(),
                "raw_csi_lines": hub.raw_csi_lines,
                "config": cfg.data,
            }

        def _events(self):
            q, snapshot = hub.subscribe()
            try:
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                self.wfile.write(b"event: snapshot\ndata: " + json.dumps(snapshot).encode() + b"\n\n")
                self.wfile.flush()
                while True:
                    try:
                        e = q.get(timeout=15)
                    except queue.Empty:
                        self.wfile.write(b": ping\n\n")
                        self.wfile.flush()
                        continue
                    batch = [e]
                    while len(batch) < 500:
                        try:
                            batch.append(q.get_nowait())
                        except queue.Empty:
                            break
                    self.wfile.write(b"data: " + json.dumps(batch).encode() + b"\n\n")
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            finally:
                hub.unsubscribe(q)
                self.close_connection = True

        def do_POST(self):
            path = self.path.split("?", 1)[0]
            try:
                body = self._body()
            except (json.JSONDecodeError, ValueError):
                return self._json({"error": "bad json"}, 400)
            try:
                if path == "/api/demo":
                    return set_demo(self, hub, body)
                if path == "/api/cmd":
                    line = str(body.get("line", "")).strip()
                    if not line or "\n" in line:
                        return self._json({"error": "empty or multi-line command"}, 400)
                    hub.send(line)
                    return self._json({"ok": True})
                if path == "/api/record":
                    if body.get("action") == "start":
                        return self._json({"ok": True, "path": hub.start_recording(body.get("name") or None)})
                    return self._json({"ok": True, "path": hub.stop_recording()})
                if path == "/api/marker":
                    text = str(body.get("text", "")).strip()
                    if not text:
                        return self._json({"error": "empty marker"}, 400)
                    hub.marker(text)
                    return self._json({"ok": True})
                if path == "/api/alias":
                    mac, alias = str(body.get("mac", "")).lower(), str(body.get("alias", "")).strip()
                    with cfg.lock:
                        if alias:
                            cfg.data["aliases"][mac] = alias
                        else:
                            cfg.data["aliases"].pop(mac, None)
                    cfg.save()
                    hub.publish({"type": "aliases", "aliases": cfg.data["aliases"]})
                    return self._json({"ok": True})
                if path == "/api/settings":
                    new = dict(cfg.data)
                    new.update({k: body[k] for k in SETTINGS_KEYS if k in body})
                    src = make_source(new)
                    with cfg.lock:
                        cfg.data = new
                    cfg.save()
                    hub.set_source(src)
                    return self._json({"ok": True, "source": src.describe()})
            except (RuntimeError, ValueError, KeyError, OSError) as e:
                return self._json({"error": str(e)}, 409)
            return self._json({"error": "not found"}, 404)

    return Handler


def set_demo(h, hub, body):
    s = str(body.get("state", "")).upper()
    hub.set_demo(None if s == "LIVE" else s)
    return h._json({"ok": True, **hub.demo.info()})


def make_phone_handler(hub):
    """Phone remote: only the demo page and its state endpoint, nothing that
    reaches the mesh, so this one may listen on the LAN."""

    class PhoneHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def _json(self, obj, code=200):
            body = json.dumps(obj).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            path = self.path.split("?", 1)[0]
            if path == "/api/demo":
                return self._json(hub.demo.info())
            if path not in ("/", "/phone"):
                return self._json({"error": "not found"}, 404)
            body = (STATIC / "phone.html").read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            if self.path.split("?", 1)[0] != "/api/demo":
                return self._json({"error": "not found"}, 404)
            try:
                n = int(self.headers.get("Content-Length") or 0)
                body = json.loads(self.rfile.read(n)) if n else {}
                return set_demo(self, hub, body)
            except (json.JSONDecodeError, ValueError) as e:
                return self._json({"error": str(e)}, 400)

    return PhoneHandler


def serve_phone(hub, host, port):
    httpd = ThreadingHTTPServer((host, port), make_phone_handler(hub))
    httpd.daemon_threads = True
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    return httpd


def serve(hub, cfg, host, port):
    httpd = ThreadingHTTPServer((host, port), make_handler(hub, cfg))
    httpd.daemon_threads = True
    return httpd
