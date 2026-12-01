import argparse
import base64
import binascii
import socket
import struct
import threading
import time

import serial

MAGIC_NAMES = {
    0xC5110001: "csi",
    0xC5110002: "vitals",
    0xC5110003: "feature",
    0xC5110004: "fused",
    0xC5110005: "compressed",
    0xC5110006: "state",
    0xC5110007: "wasm",
}

stats = {}
lock = threading.Lock()


def pump(port, baud, target, log_other, dump):
    dumpf = open(f"{dump}/{port.split('/')[-1]}.bin", "ab", buffering=0) if dump else None
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s = serial.Serial(port, baud, timeout=1)
    s.dtr = False
    s.rts = True
    time.sleep(0.2)
    s.rts = False
    s.reset_input_buffer()
    st = stats.setdefault(port, {"pkts": 0, "bad": 0, "by_type": {}})
    while True:
        line = s.readline()
        if not line:
            continue
        i = line.find(b"#CSI:")
        if i < 0:
            if log_other:
                print(f"[{port}] {line.decode('utf-8', 'replace').rstrip()}")
            continue
        try:
            data = base64.b64decode(line[i + 5:].strip(), validate=True)
        except (binascii.Error, ValueError):
            with lock:
                st["bad"] += 1
            continue
        if len(data) < 4:
            continue
        sock.sendto(data, target)
        if dumpf and data[:4] == b"\x01\x00\x11\xc5":
            dumpf.write(struct.pack("<dH", time.time(), len(data)) + data)
        kind = MAGIC_NAMES.get(struct.unpack_from("<I", data)[0], "other")
        with lock:
            st["pkts"] += 1
            st["by_type"][kind] = st["by_type"].get(kind, 0) + 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ports", nargs="+")
    ap.add_argument("--baud", type=int, default=460800)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=5005)
    ap.add_argument("--log", action="store_true")
    ap.add_argument("--dump")
    args = ap.parse_args()

    for p in args.ports:
        threading.Thread(target=pump, args=(p, args.baud, (args.host, args.port), args.log, args.dump),
                         daemon=True).start()

    prev = {}
    while True:
        time.sleep(5)
        with lock:
            for p, st in stats.items():
                rate = (st["pkts"] - prev.get(p, 0)) / 5
                prev[p] = st["pkts"]
                print(f"{p}: {rate:.1f} pkt/s total={st['pkts']} bad={st['bad']} {st['by_type']}",
                      flush=True)


if __name__ == "__main__":
    main()
