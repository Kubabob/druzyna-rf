# RuView offline TX/RX setup (classic ESP32)

Sensing setup tested on 2026-12-01 with three ESP32 DevKit v1 boards (ESP32-D0WD-V3, 4 MB flash) and no WiFi network:

- **TX** (power bank) broadcasts ESP-NOW frames at 100 Hz on channel 6, HT20 MCS0 (OFDM, so receivers get CSI).
- **RX ×2** (USB to laptop) capture CSI filtered to the TX MAC and write RuView ADR-018 packets to the console UART as `#CSI:<base64>` lines at 460800 baud.
- `tools/serial_bridge.py` reads both RX ports and forwards packets to the RuView sensing server on UDP `127.0.0.1:5005`, optionally dumping raw CSI.

Upstream RuView only supports ESP32-S3/C6 and WiFi/UDP streaming; the patch here adds the offline roles and builds for the classic ESP32.

## Contents

| Path | What |
|---|---|
| `firmware/0001-offline-tx-rx-serial.patch` | Patch against [ruvnet/RuView](https://github.com/ruvnet/RuView) `20fba4d`, `firmware/esp32-csi-node`: `CONFIG_RV_OFFLINE_ROLE` (1 = TX beacon, 2 = RX over serial), `offline_link.c`, serial transport in `stream_sender.c` |
| `firmware/sdkconfig.defaults.classic` | Classic ESP32, 4 MB flash, CSI enabled, display off |
| `firmware/sdkconfig.defaults.tx` / `.rx` | Role overlays (TX: 100 Hz, 1 kHz tick; RX: 460800 baud console) |
| `tools/serial_bridge.py` | Serial → UDP bridge, `--dump DIR` writes raw CSI frames (`<dH` time+len header) |
| `tools/rssi_watch.py` | Live per-node RSSI/fps from the server, for placing boards |
| `tools/record_phase.py` | Records server sensing output for a labeled phase |
| `tools/analyze_csi.py` | Offline feature analysis of raw CSI per phase (AUC empty/occupied, still/walk) |
| `tools/detector.py` | Calibration from labeled phases + live EMPTY/STILL/MOVING detector |

## Build

```bash
git clone https://github.com/ruvnet/RuView && cd RuView && git checkout 20fba4d
git apply ../druzyna-rf/ruview/firmware/0001-offline-tx-rx-serial.patch
cp ../druzyna-rf/ruview/firmware/sdkconfig.defaults.* firmware/esp32-csi-node/
cd firmware/esp32-csi-node
for v in tx rx; do
  D="sdkconfig.defaults;sdkconfig.defaults.classic;sdkconfig.defaults.$v"
  docker run --rm -v "$PWD:/project" -w /project espressif/idf:v5.4 bash -c \
    "idf.py -B build_$v -DSDKCONFIG=sdkconfig.$v -DSDKCONFIG_DEFAULTS='$D' set-target esp32 && \
     idf.py -B build_$v -DSDKCONFIG=sdkconfig.$v -DSDKCONFIG_DEFAULTS='$D' build"
done
```

## Flash and provision

Use 115200 baud; the CP2102 boards were unreliable at 460800 for flashing.

```bash
cd build_rx   # or build_tx
python -m esptool --chip esp32 --port /dev/ttyUSB0 -b 115200 write-flash --flash-mode dio --flash-size 4MB --flash-freq 40m \
  0x1000 bootloader/bootloader.bin 0x8000 partition_table/partition-table.bin \
  0xf000 ota_data_initial.bin 0x20000 esp32-csi-node.bin
```

RX nodes need a node id, the channel and the TX MAC in NVS (no WiFi credentials):

```bash
python provision.py --port /dev/ttyUSB0 --reset --force-partial --node-id 3 --channel 6 --filter-mac <TX_MAC>
```

The TX needs no provisioning; it uses `CONFIG_CSI_WIFI_CHANNEL` (6) unless NVS sets a channel.

## Run

```bash
docker run -d --name ruview --network host -e CSI_SOURCE=esp32 -e RUVIEW_BIND_ADDR=127.0.0.1 \
  -e RUVIEW_UDP_ALLOW=127.0.0.1/32 ruvnet/wifi-densepose:latest
python tools/serial_bridge.py /dev/ttyUSB0 /dev/ttyUSB1 --dump raw/
python tools/detector.py --raw raw --calib calib.json --recal 60   # leave the room for the first 60 s
```

No API token is set, so the server's HTTP API is unauthenticated; `RUVIEW_BIND_ADDR=127.0.0.1` keeps it reachable from this machine only.

`detector.py` and `analyze_csi.py` map `ttyUSB1` → node 3 and `ttyUSB0` → node 4 (`PORT_NODE` / `NODES`); adjust if the ports differ. `detector.py --from-run DIR` builds `calib.json` from a run recorded with `record_phase.py` plus a `marks.txt` of `phase start end` epoch lines.

## Results (2026-12-01, one session, one person)

Boards 3–5 m apart, RX RSSI −65 to −70 dBm, ~31 CSI fps per RX. 2 s windows, gain-normalized amplitude.

| Feature | Node 3 AUC empty vs occupied | Node 3 AUC still vs walk | Node 4 AUC empty vs occupied | Node 4 AUC still vs walk |
|---|---|---|---|---|
| Distance from empty-room profile | 1.00 | 0.17 | 1.00 | 0.52 |
| Adjacent-subcarrier phase spread | 0.43 | 0.99 | 0.32 | 0.67 |
| Normalized amplitude std | 0.53 | 0.97 | 0.94 | 0.70 |

Live detector after a 60 s recalibration: 97 s EMPTY (one 1 s STILL blip) with nobody in the room, then MOVING on re-entry.

Known limits:

- RuView server's built-in presence/motion reported "present" in every phase, including an empty room; use the detector instead.
- Boards too close to the TX (RSSI −14 dBm) showed no separation at all.
- Node 3's motion feature sits near its threshold in an empty room; the threshold should be raised ~30%.
- Thresholds come from a single session; drift over hours and other rooms are untested. Recalibrate after moving any board.
