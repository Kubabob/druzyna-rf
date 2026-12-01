import json
import time
import urllib.request

while True:
    try:
        d = json.load(urllib.request.urlopen("http://localhost:3000/api/v1/sensing/latest", timeout=2))
        parts = [f"node {n['node_id']}: {n['rssi_dbm']:6.1f} dBm {n['frame_rate_hz']:5.1f} fps"
                 for n in sorted(d.get("node_features", []), key=lambda n: n["node_id"])]
        print(time.strftime("%H:%M:%S"), " | ".join(parts), flush=True)
    except Exception as e:
        print("error:", e, flush=True)
    time.sleep(1)
