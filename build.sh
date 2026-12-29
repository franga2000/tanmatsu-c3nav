#!/usr/bin/env bash
# Build c3nav: ./build.sh [why2025|tanmatsu] [idf.py arguments] (default: why2025). Output: build/<device>/application.bin
set -e
cd "$(dirname "$0")"
DEVICE=why2025
case "$1" in why2025|tanmatsu) DEVICE=$1; shift ;; esac
if [ ! -f why2025-tanmatsu/components/badge-bsp/CMakeLists.txt ]; then
  echo "why2025-tanmatsu/ (the BSP) is missing: git submodule update --init" >&2
  exit 1
fi

# ESP-IDF v6.0.2 from $IDF_PATH, else esp-idf/ in this directory. Only the WHY2025 build needs it patched (why2025-tanmatsu/tools/patch_esp_idf.sh, for the 120 MHz PSRAM speed).
export IDF_TOOLS_PATH=${IDF_TOOLS_PATH:-$HOME/.espressif}
source "${IDF_PATH:-$(pwd)/esp-idf}/export.sh" > /dev/null
idf.py -B build/$DEVICE -DSDKCONFIG=sdkconfig_$DEVICE -DSDKCONFIG_DEFAULTS="sdkconfigs/general;sdkconfigs/$DEVICE" -DIDF_TARGET=esp32p4 build "$@"

# The AppFS bootloader maps at most 50 x 64 KB of an app: keep it below that.
size=$(stat -c %s build/$DEVICE/application.bin)
if [ "$size" -ge $((50 * 65536)) ]; then
  echo "application.bin is $size bytes: too big for the AppFS bootloader (max $((50 * 65536)))." >&2
  exit 1
fi
