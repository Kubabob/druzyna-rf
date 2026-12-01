#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
docker run --rm -v "$PWD:/project" -w /project docker.io/espressif/idf:v5.4 \
  idf.py -B build -DSDKCONFIG=build/sdkconfig "${@:-build}"
