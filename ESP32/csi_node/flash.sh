#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
role=${1:?usage: flash.sh tx|rx PORT}
port=${2:?usage: flash.sh tx|rx PORT}
cd "build_$role"
python -m esptool --chip esp32 --port "$port" -b 115200 write-flash @flash_args
