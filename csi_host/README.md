# csi_host

Python tools that read CSI from `ESP32/csi_node` RX boards (or mesh nodes built with `CONFIG_CSI_RAW_DUMP`) over USB serial. Requires Python 3 with `numpy` and `pyserial` (`requirements.txt`). Serial ports need read/write access (`dialout` group).

| Script | Purpose |
|---|---|
| `csi.py` | Shared library: serial reader (multiple ports), frame decoding, `.csilog` read/write, features |
| `monitor.py PORT...` | Per-RX frame rate, RSSI, TX MAC and CSI length every second; use it to place boards |
| `record.py PORT... --label L --out DIR` | Records raw frames to `DIR/L.csilog` (`--delay`, `--duration`) |
| `analyze.py DIR` | Compares features of all phases in `DIR` against `empty.csilog`, prints medians and AUC |
| `detector.py calibrate DIR` | Builds `calib.json` from `empty`, `still`, `walk` recordings |
| `detector.py live PORT...` | Prints EMPTY / STILL / MOVING every second (`--recal N`, `--dump FILE`) |
| `gateway.py PORT [watch\|calib\|recal\|send]` | Mesh firmware (`ESP32/`): room state from the gateway node, guided on-device calibration |

Opening a port resets the board (DTR/RTS), so only one tool can use the RX boards at a time.

## Typical session

```bash
python monitor.py /dev/ttyUSB0 /dev/ttyUSB1
python record.py /dev/ttyUSB0 /dev/ttyUSB1 --label empty --delay 60 --out data/s1   # leave the room
python record.py /dev/ttyUSB0 /dev/ttyUSB1 --label still --delay 10 --out data/s1
python record.py /dev/ttyUSB0 /dev/ttyUSB1 --label walk  --delay 10 --out data/s1
python analyze.py data/s1
python detector.py calibrate data/s1 --out calib.json
python detector.py live /dev/ttyUSB0 /dev/ttyUSB1 --calib calib.json --recal 60      # leave the room for 60 s
```

## Features

Computed per RX over 2 s windows on subcarriers whose mean amplitude is above 2:

- `ref_dist`: distance of the gain-normalized mean amplitude profile from the empty-room reference (presence).
- `dphase_std`: spread of the phase difference between adjacent subcarriers (motion).
- `norm_std`, `norm_diff`, `decorr`, `raw_std`: amplitude variability measures.

Gain normalization divides each frame's amplitudes by their mean, removing per-frame AGC changes.

The detector reports present if any RX's `ref_dist` exceeds its threshold, and moving if an RX whose motion feature separated still from walking with AUC ≥ 0.9 exceeds its motion threshold. Values are averaged over `--smooth` seconds (default 3). Recalibrate after moving any board.
