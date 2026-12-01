import argparse
import sys
from pathlib import Path

from .hub import Hub
from .server import Config, serve
from .sources import make_source

HERE = Path(__file__).parent


def main():
    ap = argparse.ArgumentParser(prog="python -m dashboard", description="Development dashboard for the CSI mesh")
    src = ap.add_mutually_exclusive_group()
    src.add_argument("--serial", metavar="PORT", help="gateway node on a USB serial port")
    src.add_argument("--udp", metavar="LISTEN_PORT", type=int, help="receive gateway output over UDP")
    src.add_argument("--replay", metavar="FILE", help="replay a recorded .jsonl session")
    src.add_argument("--fake", action="store_true", help="simulated gateway, no hardware")
    ap.add_argument("--baud", type=int)
    ap.add_argument("--udp-dest", metavar="IP:PORT", help="where to send commands in UDP mode")
    ap.add_argument("--speed", type=float, default=1.0, help="replay speed factor")
    ap.add_argument("--host", default="127.0.0.1", help="HTTP bind address (default: localhost only)")
    ap.add_argument("--port", type=int, default=8080, help="HTTP port")
    ap.add_argument("--config", default=str(HERE / "config.json"))
    ap.add_argument("--recordings", default=str(HERE.parent / "recordings"))
    a = ap.parse_args()

    cfg = Config(a.config)
    d = cfg.data
    if a.serial:
        d.update(source="serial", serial_port=a.serial)
    elif a.udp:
        d.update(source="udp", udp_listen=a.udp)
    elif a.replay:
        d.update(source="replay", replay_file=a.replay, replay_speed=a.speed)
    elif a.fake:
        d["source"] = "fake"
    if a.baud:
        d["baud"] = a.baud
    if a.udp_dest:
        ip, _, port = a.udp_dest.rpartition(":")
        d.update(udp_dest_ip=ip, udp_dest_port=int(port))
    cfg.save()

    hub = Hub(a.recordings)
    try:
        hub.set_source(make_source(d))
    except (ValueError, KeyError) as e:
        print(f"source: {e}", file=sys.stderr)
    httpd = serve(hub, cfg, a.host, a.port)
    print(f"dashboard on http://{a.host}:{a.port}/  source: {hub.source.describe() if hub.source else 'none'}",
          flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.server_close()
        hub.close()


if __name__ == "__main__":
    sys.exit(main())
