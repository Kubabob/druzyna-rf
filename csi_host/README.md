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
| `gateway.py PORT\|udp:5005 [watch\|calib\|send]` | Mesh firmware (`ESP32/`): room state from a gateway node, guided round-robin on-device calibration |
| `python -m dashboard` | Browser dev dashboard for the mesh firmware, see below |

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

## Mesh round-robin calibration

`gateway.py PORT calib` drives the on-device session: `calib start`, then one
`calib phase empty|still|walk` per room state, then `calib finalize`. The
coordinator makes every node sound in turn, so each receiver ends up with a
calibration for every other node:

```bash
python gateway.py /dev/ttyUSB0 calib --duration 20 --delay 10
python gateway.py /dev/ttyUSB0            # watch the room state
```

With three boards the operator leaves, sits still, and walks once; the firmware
cycles all three sounders inside each phase. The NVS stores one calibration per
transmitter MAC, so a coordinator change can reuse the link that is already
known.

## Features

Computed per RX over 2 s windows on subcarriers whose mean amplitude is above 2:

- `ref_dist`: distance of the gain-normalized mean amplitude profile from the empty-room reference (presence).
- `dphase_std`: spread of the phase difference between adjacent subcarriers (motion).
- `norm_std`, `norm_diff`, `decorr`, `raw_std`: amplitude variability measures.

Gain normalization divides each frame's amplitudes by their mean, removing per-frame AGC changes.

The detector reports present if any RX's `ref_dist` exceeds its threshold, and moving if an RX whose motion feature separated still from walking with AUC ≥ 0.9 exceeds its motion threshold. Values are averaged over `--smooth` seconds (default 3). Recalibrate after moving any board.

## Dev dashboard

Browser UI that replaces the serial monitor for the mesh firmware. Run it from `csi_host/`, then open http://127.0.0.1:8080/.

```bash
python -m dashboard --serial /dev/ttyUSB0          # gateway node on USB
python -m dashboard --udp 5005                     # gateway over its Wi-Fi uplink
python -m dashboard --replay recordings/FILE.jsonl --speed 4
python -m dashboard --fake                         # simulated gateway, no hardware
```

Tabs:

- **Sensing**: one card per receiver with state, presence and motion ratios against the 1.0 / 0.85 thresholds, RSSI, and the latest calibration.
- **Mesh**: topology, nodes with aliases, and join / leave / role events, as seen by the source node.
- **Control**: guided round-robin calibration (`calib start`, three phases, `calib finalize`), raw console commands, and per-link calibration reports.
- **Logs**: firmware log with level, tag and text filters.
- **Settings**: source type, serial port, UDP listen port, gateway address and command token, aliases.

The header records sessions to `recordings/*.jsonl` and adds markers. Settings and aliases are saved in `dashboard/config.json`.

The server needs only `requirements.txt` (no web framework). It binds to localhost by default because it can send commands to the mesh. Do not use `--host 0.0.0.0` on untrusted networks.

UDP mode talks to the firmware uplink (`CONFIG_UPLINK_ENABLE`, see `ESP32/README.md`) through `udp_link.py`. It receives the gateway's console output and "agg" reports, and sends commands with an id, resending up to 3 times when no ack arrives within 1 s. Commands go to `--udp-dest IP:PORT`, or by default to the address the gateway sends from. The gateway only takes commands from its `UPLINK_HOST_IP`, so run the dashboard on that host. Pass `--udp-token` if the gateway has `UPLINK_CMD_TOKEN`. If the host firewall blocks the listen port (for example NixOS `networking.firewall`), either open it (`allowedUDPPorts = [ 5005 ]`) or pass `--udp-dest GATEWAY_IP:5005`: the link then sends first and keeps the firewall's connection tracking open with a blank datagram every 15 s. An older `dashboard/config.json` may still hold `udp_dest_port` 5006; set it to 0.

`gateway.py udp:5005 calib` runs the same guided calibration over Wi-Fi (`--udp-dest`, `--udp-token` as above).

### Demo mode (room state from a remote)

For showing mesh renegotiation while sensing is still being tuned. The mesh data stays live: which receivers report, RSSI, frame counts, joins, leaves and coordinator changes. Only the sensing result of each live link (state and presence / motion ratios) comes from a remote control.

```bash
python -m dashboard --udp 5005 --udp-dest GATEWAY_IP:5005 --phone-port 8081 --demo EMPTY
```

- Open `http://LAPTOP_IP:8081/` on a phone on the same Wi-Fi: buttons Empty / Still / Moving / Live sensing. The Control tab has the same buttons, and the header shows "remote" while the state is set by hand.
- The phone port serves only that page and `/api/demo`, nothing that reaches the mesh, so it listens on all interfaces. The main dashboard stays on localhost.
- Open the port in the host firewall. NixOS: add `8081` to `networking.firewall.allowedTCPPorts` and rebuild, or for one session `sudo iptables -I nixos-fw -p tcp --dport 8081 -j nixos-fw-accept`.
- The Mesh tab needs the gateway's log lines, so this branch builds with `CONFIG_UPLINK_MIRROR_ALL`.
- Keep the gateway plugged in during the demo. Unplug other boards: when the coordinator goes, the mesh elects the next lowest MAC, and the dashboard shows the leave, the new coordinator and the links coming back.
