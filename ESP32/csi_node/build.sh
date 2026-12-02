#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
roles=("${@:-tx rx}")
for role in ${roles[@]}; do
  defaults="sdkconfig.defaults;sdkconfig.defaults.$role"
  docker run --rm -v "$PWD:/project" -w /project docker.io/espressif/idf:v5.4 bash -c \
    "idf.py -B build_$role -DSDKCONFIG=build_$role/sdkconfig -DSDKCONFIG_DEFAULTS='$defaults' build"
done
