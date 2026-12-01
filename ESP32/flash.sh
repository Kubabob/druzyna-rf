#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
port=${1:?usage: flash.sh PORT}
cd build
if python -c "import esptool" 2>/dev/null; then
  esptool=(python -m esptool)
elif command -v uv >/dev/null; then
  esptool=(uv run --quiet --no-project --with "esptool>=5" python -m esptool)
else
  echo "esptool not found: pip install esptool, or install uv" >&2
  exit 1
fi
# The CP2102 boards were unreliable at 460800; 115200 always worked.
"${esptool[@]}" --chip esp32 --port "$port" -b 115200 write-flash @flash_args
