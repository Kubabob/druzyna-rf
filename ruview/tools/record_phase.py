import json
import statistics
import sys
import time
import urllib.request
from collections import Counter

label, delay, duration = sys.argv[1], float(sys.argv[2]), float(sys.argv[3])
out = f"{sys.argv[4]}/phase_{label}.jsonl"
url = "http://localhost:3000/api/v1/sensing/latest"

time.sleep(delay)
rows = []
t0 = time.time()
with open(out, "w") as f:
    while time.time() - t0 < duration:
        try:
            d = json.load(urllib.request.urlopen(url, timeout=2))
        except Exception as e:
            time.sleep(0.5)
            continue
        r = {
            "t": round(time.time() - t0, 2),
            "presence": d["classification"]["presence"],
            "motion": d["classification"]["motion_level"],
            "conf": d["classification"]["confidence"],
            "persons": d.get("estimated_persons"),
            "nodes": {
                n["node_id"]: {
                    "motion": n["classification"]["motion_level"],
                    "var": n["features"]["variance"],
                    "mbp": n["features"]["motion_band_power"],
                    "bbp": n["features"]["breathing_band_power"],
                    "fps": n["frame_rate_hz"],
                }
                for n in d.get("node_features", [])
            },
        }
        rows.append(r)
        f.write(json.dumps(r) + "\n")
        time.sleep(0.5)

print(f"phase={label} samples={len(rows)}")
print(" presence_true=%.0f%%" % (100 * sum(r["presence"] for r in rows) / max(len(rows), 1)))
print(" motion_levels=", dict(Counter(r["motion"] for r in rows)))
print(" persons=", dict(Counter(r["persons"] for r in rows)))
for nid in sorted({k for r in rows for k in r["nodes"]}):
    v = [r["nodes"][nid]["var"] for r in rows if nid in r["nodes"]]
    m = [r["nodes"][nid]["mbp"] for r in rows if nid in r["nodes"]]
    fps = [r["nodes"][nid]["fps"] for r in rows if nid in r["nodes"]]
    lv = Counter(r["nodes"][nid]["motion"] for r in rows if nid in r["nodes"])
    print(f" node {nid}: var med={statistics.median(v):.1f} p90={sorted(v)[int(0.9*len(v))-1]:.1f} "
          f"motion_bp med={statistics.median(m):.1f} fps={statistics.median(fps):.1f} levels={dict(lv)}")
