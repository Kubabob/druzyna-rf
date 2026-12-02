# Drużyna RF (Robimy Fuszerkę)

## Idea

A system that watches over elderly people without cameras or wearables. A few cheap ESP32 boards in a room measure how Wi-Fi signals change (CSI). From that they tell whether the room is **EMPTY**, someone is **STILL**, or someone is **MOVING**.

## Structure of repo

```
  |- ESP32/          firmware for the boards (ESP-IDF, C)
  |   |- csi_node/   older fixed TX/RX firmware, kept as reference
  |   |- test_host/  runs the on-board signal processing on a PC
  |- csi_host/       Python tools and the browser dashboard
  |- docs/           devlog
  |- README.md
```

## How it works

```mermaid
flowchart LR
  A[ESP32 node] <-- ESP-NOW --> B[ESP32 node]
  B <-- ESP-NOW --> C[ESP32 node, gateway]
  A <-- ESP-NOW --> C
  C -- USB serial or Wi-Fi UDP --> D[PC: dashboard]
  D -- HTTP --> E[Browser / phone]
```

- Every board runs the same firmware. The boards find each other and pick one to send radio "pings".
- The other boards measure those pings and decide on their own: EMPTY / STILL / MOVING.
- One board is the **gateway**. It collects the results and sends them to the PC.
- The PC runs the dashboard. You open it in a browser.

More detail: [ESP32/README.md](ESP32/README.md) and [csi_host/README.md](csi_host/README.md).

## Usage

You need: Docker, Python 3, 2–3 classic ESP32 boards, USB cables. Your user must be in the `dialout` group to use serial ports.

### 1. Settings (only for Wi-Fi uplink)

Skip this if the gateway stays on USB.

```bash
cp ESP32/sdkconfig.defaults.local.example ESP32/sdkconfig.defaults.local
```

Fill in the router name, password, and the PC's IP. The router must be on the same Wi-Fi channel as the mesh (`CONFIG_CSI_CHANNEL`).

### 2. Build

```bash
./ESP32/build.sh
```

Runs in the `espressif/idf:v5.4` Docker image. Output goes to `ESP32/build/`.

### 3. Flash

Plug in one board at a time and flash it:

```bash
./ESP32/flash.sh /dev/ttyUSB0
```

All boards must run the same build.

### 4. Install Python tools

```bash
cd csi_host
pip install -r requirements.txt
```

### 5. Pick the gateway

Run once on the board that will be the gateway. The setting is saved on the board. Best pick: the coordinator (the board with the lowest MAC), because calibration runs on its port.

```bash
python gateway.py /dev/ttyUSB0 send gw on
```

### 6. Calibrate

Do this after you place or move the boards. The script tells you when to leave the room, sit still, and walk.

```bash
python gateway.py /dev/ttyUSB0 calib
```

### 7. Start the dashboard

From `csi_host/`, then open http://127.0.0.1:8080/.

```bash
python -m dashboard --serial /dev/ttyUSB0   # gateway on USB
python -m dashboard --udp 5005              # gateway over Wi-Fi
python -m dashboard --fake                  # no hardware, fake data
```

Calibration can also be run from the dashboard's **Control** tab.

### Demo with a phone remote

```bash
python -m dashboard --udp 5005 --udp-dest GATEWAY_IP:5005 --phone-port 8081 --demo EMPTY
```

Open `http://LAPTOP_IP:8081/` on a phone in the same Wi-Fi. Open port 8081 in the PC firewall.

## Used libraries

- [ESP-IDF](https://github.com/espressif/esp-idf) - Apache-2.0
- [NumPy](https://numpy.org/) - BSD-3-Clause
- [pySerial](https://github.com/pyserial/pyserial) - BSD-3-Clause

## Team

- Hubert Mucha (team lead, dev logger)
- Adrian Czekański (esp master, firmware developer)
- Patryk Fryza (esp master, rf engineer)
- Jakub Bożek (bestia, frontend master, backend master)

## License

Idk, what should we use, tbh
