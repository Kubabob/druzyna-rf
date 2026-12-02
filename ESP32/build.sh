#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

# Persistent settings live in the defaults files; build/sdkconfig is generated
# from them. ESP-IDF only applies defaults when it creates build/sdkconfig, so
# regenerate it whenever a defaults file or the Kconfig menu is newer.
defaults="sdkconfig.defaults"
if [[ -f sdkconfig.defaults.local ]]; then
  defaults+=";sdkconfig.defaults.local"
fi
if [[ -f build/sdkconfig ]]; then
  for f in sdkconfig.defaults sdkconfig.defaults.local main/Kconfig.projbuild; do
    if [[ -f $f && $f -nt build/sdkconfig ]]; then
      echo "build.sh: $f changed, regenerating build/sdkconfig (old one kept as build/sdkconfig.stale;" \
           "menuconfig changes are lost, put lasting settings in a defaults file)" >&2
      mv build/sdkconfig build/sdkconfig.stale
      break
    fi
  done
fi

docker run --rm -v "$PWD:/project" -w /project docker.io/espressif/idf:v5.4 \
  idf.py -B build -DSDKCONFIG=build/sdkconfig "-DSDKCONFIG_DEFAULTS=$defaults" "${@:-build}"
