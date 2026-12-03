#!/usr/bin/env bash
# Package a finished build into release-style file names. Run from the project
# root after `idf.py build`, with the ESP-IDF environment exported.
#
# usage: package.sh <version-label> <target> <out-dir>
#   <variant> is the partition table (partitions/<size>.csv), e.g. 4m or 16m,
#   plus -quad / -octal on the ESP32-S3 for its PSRAM mode, e.g. 16m-octal
#   <out-dir>/gdb-server-esp32-<label>-<target>-full-<variant>.bin  bootloader + partition table + app, flash at 0x0
#   <out-dir>/gdb-server-esp32-<label>-<target>-ota-<variant>.bin   app only, for OTA upgrade in the admin page
#                                                                   (not for partition tables without OTA, e.g. 4m)
#   <out-dir>/gdb-server-esp32-<label>-<target>-<variant>.elf       symbols, for decoding backtraces
set -euo pipefail

label=$1
target=$2
out=$3

config() { sed -nE "s/^CONFIG_$1=\"?([^\"]*)\"?$/\1/p" sdkconfig; }

built=$(config IDF_TARGET)
if [[ "$built" != "$target" ]]; then
  echo "::error::build/ is for $built, not $target" >&2
  exit 1
fi

# partitions/16m.csv -> 16m; it must match the configured flash size (16MB -> 16m)
table=$(config PARTITION_TABLE_CUSTOM_FILENAME)
size=$(basename "$table" .csv)
flash=$(config ESPTOOLPY_FLASHSIZE)
if [[ -z "$table" || "$size" != "$(echo "${flash%B}" | tr 'M' 'm')" ]]; then
  echo "::error::partition table \"$table\" does not match the flash size $flash" >&2
  exit 1
fi

name="gdb-server-esp32-$label-$target"
# ESP32-S3: quad or octal PSRAM is chosen at build time, so it goes into the
# name (the other chips have one PSRAM mode, or none)
psram=""
if [[ "$target" == "esp32s3" && "$(config SPIRAM)" == "y" ]]; then
  if [[ "$(config SPIRAM_MODE_OCT)" == "y" ]]; then psram="-octal"; else psram="-quad"; fi
fi
variant="$size$psram"

mkdir -p "$out"
idf.py merge-bin -o "$name-full-$variant.bin" > /dev/null
mv "build/$name-full-$variant.bin" "$out/"
# No OTA file for a partition table without OTA partitions (4m)
if grep -qE '^[^#]*,[[:space:]]*app[[:space:]]*,[[:space:]]*ota_' "$table"; then
  cp build/gdb-server-esp32.bin "$out/$name-ota-$variant.bin"
fi
cp build/gdb-server-esp32.elf "$out/$name-$variant.elf"
ls -l "$out"
