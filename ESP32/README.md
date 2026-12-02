# ESP32 mesh CSI firmware

One firmware for every node. Nodes find each other over ESP-NOW and agree on a coordinator (the lowest MAC). The coordinator sends sounding frames. Every other node captures CSI from those frames, then calibrates and detects EMPTY / STILL / MOVING on the device. One node, chosen with an NVS flag, is the gateway: it collects the results and prints the room state on its UART.

Target: classic ESP32 (tested design: ESP32-D0WD-V3 DevKit), ESP-IDF v5.4.

## Build and flash

```bash
./build.sh                     # Docker espressif/idf:v5.4, output in build/
./flash.sh /dev/ttyUSB0        # flash one board
./build.sh menuconfig          # "CSI mesh" menu: channel, sounding rate, raw dump, detection tunables
```

Settings that should last go in the defaults files, not menuconfig:

- `sdkconfig.defaults` (committed): settings the whole team shares.
- `sdkconfig.defaults.local` (git-ignored): router SSID and password, host IP, command token. Copy `sdkconfig.defaults.local.example`.

`build.sh` loads both and regenerates `build/sdkconfig` when either file or `main/Kconfig.projbuild` is newer. The old file is kept as `build/sdkconfig.stale`, and menuconfig changes in it are lost.

All nodes must run the same build: the wire format is versioned (`PROTO_VERSION` in `main/proto.h`), and nodes drop packets from other versions.

## Roles

| Role | Chosen by | Does |
|---|---|---|
| Coordinator / sounder | Lowest MAC in the mesh, automatic | Broadcasts `MSG_SOUND` at `CONFIG_SOUND_RATE_HZ` (100 Hz), HT20 MCS0 |
| Receiver | Every other node | Captures CSI from the coordinator only, runs calibration and detection, sends `MSG_RESULT` to the gateway every second |
| Gateway | NVS flag (`gw on` on its console) | Also a receiver or the sounder. Collects results and prints `#J:` JSON lines once per second |

When the coordinator changes, receivers switch their CSI filter to the new one and load the calibration stored for it. Calibration describes one TX->RX link, so it is stored in NVS per transmitter MAC. A transmitter with no stored calibration reports `UNCALIBRATED`.

Limits: full mesh only (no forwarding), at most 8 peers, 2.4 GHz channel fixed at build time.

## Console (UART, 921600 baud)

On any node: `status`, `gw on|off`, `help`, and the calibration commands. The
round-robin session is orchestrated by the coordinator (lowest MAC), so run it
on the coordinator's UART.

```
calib start [s]       # snapshot peers, start a session (default 20 s/phase)
calib phase empty     # every target takes a turn; operator leaves the room
calib phase still     # every target takes a turn; operator sits still
calib phase walk      # every target takes a turn; operator walks
calib finalize        # compute and store every directed link
calib abort           # stop the session and restore normal roles
calib status          # session state plus locally cached links
```

With 3 boards the session is 9 slots (3 targets × 3 phases), but the operator
only changes state once per phase. During a non-coordinator target's slot the
coordinator pauses and probes that target; for the coordinator's own slot it
sounds normally, then pauses briefly so receiver reports get through.

`csi_host/gateway.py PORT calib` runs the session with prompts. `gateway.py
PORT` prints the room state. Set `gw on` on the coordinator so the normal
`#J:state` lines and the calibration `#J:cal` lines share one UART.

`calib status` prints two things: `cal links` is the **RAM cache** used during
the current round-robin session, and `nvs links` is the persistent per-link
calibration. After a reboot `cal links` is empty by design; the stored links
are loaded on demand when the node acts as a receiver. A coordinator does not
load one because it is the sounder.

Gateway output, one line per second:

```
#J:{"t":..,"ev":"state","tx":"..","state":"MOVING","nodes":[{"rx":"..","state":"MOVING","pr":1.40,"mr":2.10,"n":188,"rssi":-52,"cal":1,"mu":1}]}
```

`pr` and `mr` are the presence and motion features divided by their thresholds. A value above 1 means detected. The room is present if any receiver is STILL or MOVING, and moving if any receiver is MOVING.

## UDP uplink (gateway)

With `CONFIG_UPLINK_ENABLE` (menu "CSI mesh"), the gateway joins the router `UPLINK_WIFI_SSID` and talks to `UPLINK_HOST_IP` over UDP port `UPLINK_PORT`. It uses the same port on both ends. With an empty SSID the uplink stays off.

Gateway to host:

- Console output, as text lines packed into datagrams. `UPLINK_MIRROR` selects `#J:` events only, events plus command replies (default), or everything including log lines. Raw CSI `#C:` lines are never sent.
- With `UPLINK_AGG_ENABLE`, one bare JSON report every `UPLINK_INTERVAL_S` seconds:

```
{"t":..,"ev":"agg","interval_s":10,"samples":10,"counts":{"UNKNOWN":0,"EMPTY":7,"STILL":3,"MOVING":0,"CALIBRATING":0},"snapshot":{<same object as the #J: state line>}}
```

Host to gateway (`UPLINK_CMD_ENABLE`): console commands, one per line, as `[TOKEN ][@ID ]command`, for example `@17 calib start 20`. With an id the gateway answers `#J:{"ev":"ack","id":17,"dup":0}` after running it, and acknowledges a repeated id with `"dup":1` without running it again, so the host can resend lost commands. `csi_host/udp_link.py` does this.

Access: only `UPLINK_HOST_IP` may send commands. With `UPLINK_CMD_ANY_SOURCE`, any address may, and output follows the last sender (then `UPLINK_HOST_IP` may be empty). `UPLINK_CMD_TOKEN` adds a shared prefix. Both are plain text on the network: anyone on it can forge a source address or read the token.

The router must be on `CSI_CHANNEL`; otherwise the gateway leaves the mesh channel. Each reconnect scans channels and briefly disturbs CSI, so `UPLINK_RETRY_S` limits retries.

## Signal processing

`main/csi_dsp.c` is pure C and ports `csi_host/csi.py` / `detector.py`:

- Features over 2 s windows: `ref_dist` (presence), `norm_std` and `dphase_std` (motion).
- Calibration: mask, reference and thresholds as in `detector.py calibrate`. The device does it in one pass: the mask comes from the first quarter of the empty phase, the reference from the second quarter, and the empty-room windows from the second half.
- Detection: 1 s ticks, smoothing over 3 windows, hysteresis (enter above 1.0, leave below 0.85).

`test_host/` builds the same file on the PC, replays `.csilog` recordings through it and compares the result with a numpy implementation of the same algorithm:

```bash
make -C test_host
test_host/dsp_replay DATA_DIR RX_MAC > c.txt
python test_host/dsp_ref.py DATA_DIR RX_MAC > py.txt   # needs numpy
python test_host/compare.py c.txt py.txt
```

`DATA_DIR` holds `empty.csilog`, `still.csilog` and `walk.csilog` from `csi_host/record.py`.

## Raw CSI

With `CONFIG_CSI_RAW_DUMP=y` every receiver also streams `#C:` lines in the `csi_node` format, so `csi_host/monitor.py`, `record.py` and `analyze.py` work on mesh nodes.

`csi_node/` is the earlier fixed-role TX/RX firmware, kept as a reference.
