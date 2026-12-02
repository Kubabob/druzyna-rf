#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
port=${1:?usage: flash.sh PORT}
cd build

write_cmd=write_flash
if python -c "import esptool" 2>/dev/null; then
  # esptool 5 renamed write_flash to write-flash.
  if python -c 'import esptool,sys; sys.exit(0 if int(esptool.__version__.split(".")[0]) >= 5 else 1)' 2>/dev/null; then
    write_cmd=write-flash
  fi
  esptool=(python -m esptool)
elif command -v uv >/dev/null; then
  esptool=(uv run --quiet --no-project --with "esptool>=5" python -m esptool)
  write_cmd=write-flash
elif command -v docker >/dev/null; then
  echo "esptool not found; flashing with the espressif/idf Docker image" >&2
  docker run --rm --device="$port" -v "$PWD:/project/build" -w /project/build \
    docker.io/espressif/idf:v5.4 \
    python -m esptool --chip esp32 --port "$port" -b 115200 write_flash @flash_args
  exit $?
else
  echo "esptool not found: pip install --user esptool, install uv, or use Docker" >&2
  exit 1
fi

# The CP2102 boards were unreliable at 460800; 115200 always worked.
# Even so, "Failed to start stub flasher" happens now and then and a plain
# retry fixes it, so try a few times.
for attempt in 1 2 3; do
  if "${esptool[@]}" --chip esp32 --port "$port" -b 115200 "$write_cmd" @flash_args; then
    exit 0
  fi
  echo "flash.sh: attempt $attempt failed" >&2
  sleep 1
done
exit 1
