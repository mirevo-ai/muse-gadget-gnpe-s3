#!/bin/bash
# Build the GNPE Pocket-Dongle-S3 Muse Gadget firmware.
# Runs inside the espressif/idf:v6.1.1 container (CI) or any shell where
# ESP-IDF v6.1.1 is already sourced. No token or secret is used: the
# image is tokenless and the SDK token is entered afterwards.
set -euo pipefail

SDK_REPO="${SDK_REPO:-https://github.com/meta/muse-gadget-sdk.git}"
SDK_COMMIT="${SDK_COMMIT:-56692288481f887e656c9abca28842bc1227346b}"
VARIANT="${VARIANT:-jp}"            # jp | neutral
OUT_DIR="${OUT_DIR:-$PWD/out}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${WORK:-$PWD/work}"

# Reproducibility also depends on the build generator. GitHub CI runs
# in the espressif/idf container, where export.sh puts the bundled
# CMake/Ninja first, so CI builds with Ninja. A local shell that only
# partially sets PATH silently falls back to Unix Makefiles, and the
# different generator can change object/archive ordering and thus the
# merged hash. Pin Ninja explicitly and fail loudly instead of
# silently producing a different binary. To reproduce the CI hash
# locally, source ESP-IDF's export.sh (which provides the bundled
# CMake/Ninja), or build the same Ninja version yourself and use it.
command -v ninja >/dev/null 2>&1 || {
  echo "ERROR: ninja not found. Source ESP-IDF export.sh first" >&2
  echo "(CI uses the bundled Ninja; Make produces a different hash)." >&2
  exit 1
}
command -v cmake >/dev/null 2>&1 || {
  echo "ERROR: cmake not found. Source ESP-IDF export.sh first." >&2
  exit 1
}
echo "cmake: $(cmake --version | head -1) ($(command -v cmake))"
echo "ninja: $(ninja --version) ($(command -v ninja))"

# Reproducibility: pin every clock the toolchain might read.
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1766620800}"  # 2025-12-25T00:00:00Z
export ZERO_AR_DATE=1
export TZ=UTC
export LC_ALL=C

mkdir -p "$WORK" "$OUT_DIR"
if [ ! -d "$WORK/muse-gadget-sdk/.git" ]; then
  git clone --filter=blob:none "$SDK_REPO" "$WORK/muse-gadget-sdk"
fi
cd "$WORK/muse-gadget-sdk"
git fetch --depth 1 origin "$SDK_COMMIT" || true
git checkout -q "$SDK_COMMIT"
git checkout -q -- .
git clean -fdq esp32/devices esp32/main

# GNPE device entry (overlay, partitions, face backend, notify, obfuscation)
cp -r "$ROOT/gnpe-device-entry/esp32/devices/." esp32/devices/
cp "$ROOT/gnpe-device-entry/esp32/main/gnpe_face.c" \
   "$ROOT/gnpe-device-entry/esp32/main/gnpe_face.h" \
   "$ROOT/gnpe-device-entry/esp32/main/gnpe_glyphs.h" \
   "$ROOT/gnpe-device-entry/esp32/main/gnpe_h3.cc" \
   "$ROOT/gnpe-device-entry/esp32/main/gnpe_h3.h" \
   "$ROOT/gnpe-device-entry/esp32/main/gnpe_h3_roots.h" esp32/main/
python3 "$ROOT/gnpe-device-entry/apply_gnpe_entry.py"

# ESP-IDF v6.1.1 warning fix (version-conditional; meta/muse-gadget-sdk#948)
git apply --whitespace=nowarn "$ROOT/patches/idf611-warning-fix-versioned.patch" \
  || patch -p1 --forward < "$ROOT/patches/idf611-warning-fix-versioned.patch"

FRAGMENTS="sdkconfig.defaults;devices/sdkconfig.gnpe-pocket-dongle-s3"
if [ "$VARIANT" = "jp" ]; then
  FRAGMENTS="$FRAGMENTS;$ROOT/gnpe-device-entry/sdkconfig.user-jp.example"
fi
FRAGMENTS="$FRAGMENTS;$ROOT/scripts/sdkconfig.reproducible"

# Pin managed-component versions AND hashes: without the shipped
# lock the component manager re-resolves "~" ranges at build time
# and the same source can silently pick up newer components.
cp "$ROOT/gnpe-device-entry/esp32/dependencies.lock" esp32/dependencies.lock

cd esp32
rm -rf "build-gnpe-$VARIANT"
idf.py -G Ninja -B "build-gnpe-$VARIANT" -DIDF_TARGET=esp32s3 \
  -DSDKCONFIG="build-gnpe-$VARIANT/sdkconfig" \
  -DSDKCONFIG_DEFAULTS="$FRAGMENTS" build

cd "build-gnpe-$VARIANT"
OUT="$OUT_DIR/muse_gadget_gnpe_merged_${VARIANT}.bin"
python -m esptool --chip esp32s3 merge-bin -o "$OUT" @flash_args
# The merged image must stay clear of NVS at 0x800000.
SIZE=$(stat -c%s "$OUT")
[ "$SIZE" -lt 8388608 ] || { echo "merged image too large: $SIZE" >&2; exit 1; }
cd "$OUT_DIR"
sha256sum "$(basename "$OUT")" | tee SHA256SUMS
echo "built: $OUT ($SIZE bytes, variant=$VARIANT, sdk=$SDK_COMMIT)"
