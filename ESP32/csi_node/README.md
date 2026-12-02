# csi_node

ESP-IDF v5.4 firmware for classic ESP32 boards (tested on ESP32-D0WD-V3 DevKit v1, 4 MB flash). One project, two roles, no WiFi network needed:

- **TX** broadcasts ESP-NOW frames at `CONFIG_CSI_TX_RATE_HZ` (default 100 Hz) on `CONFIG_CSI_CHANNEL` (default 6), sent as HT20 MCS0 so receivers get OFDM CSI.
- **RX** captures CSI in promiscuous mode, keeps frames from `CONFIG_CSI_FILTER_MAC` only, and writes each frame to the console UART (921600 baud) as a `#C:<base64>` line. Boot and stats logs stay plain text on the same UART.

## Frame format

Little-endian, header defined in `main/csi_frame.h`, followed by `iq_len` bytes of int8 CSI as delivered by ESP-IDF (`imag, real` pairs; 256 bytes = 128 subcarriers: L-LTF + HT-LTF).

| Offset | Field | Type |
|---|---|---|
| 0 | magic `0xC5A1` | u16 |
| 2 | version (1) | u8 |
| 3 | flags (bit0 = first word invalid) | u8 |
| 4 | seq (per RX) | u32 |
| 8 | ts_us (RX `esp_timer`) | u64 |
| 16 | rx_mac | 6 B |
| 22 | tx_mac | 6 B |
| 28 | rssi, noise_floor | i8, i8 |
| 30 | channel, sig_mode, mcs, cwb | u8 ×4 |
| 34 | iq_len | u16 |

## Build and flash

Builds run in the `espressif/idf:v5.4` Docker image:

```bash
./build.sh          # both roles -> build_tx/, build_rx/
./build.sh rx       # one role
./flash.sh rx /dev/ttyUSB0
```

`flash.sh` needs `esptool` on `python` (`pip install esptool`). It flashes at 115200 baud; the CP2102 boards were unreliable faster.

The RX filter MAC is set in `sdkconfig.defaults.rx`; change it to your TX board's MAC (printed by the TX at boot: `role=TX ... mac=...`) and rebuild. Leave it empty to keep CSI from every transmitter on the channel.
