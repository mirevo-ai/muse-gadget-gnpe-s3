# GNPE Pocket-Dongle-S3 device entry (mergeable form)

Upstream-shaped port, following `esp32/devices/AGENTS.md` ("Adding a
device"): status-screen kind, overlay + display backend, no fork-only
hacks in shared code beyond guarded hooks.

## Files (paths mirror the repository)

- `esp32/devices/sdkconfig.gnpe-pocket-dongle-s3` — board overlay.
  Country-neutral: the same dongle is used in many countries, so no
  country is baked in. 16 MB flash, octal PSRAM, BOOT GPIO0, ST7735
  backend. The last blocks (net.forward / error_report / bug_report /
  OTA off, and signed-app generation off) are community-build choices,
  not board facts; drop them for a stock profile. Signed generation
  is off because espsecure's RSA-PSS salt is random per build, which
  breaks same-source/same-hash reproducibility; Secure Boot stays off,
  and enabling it requires signing with your own key. Real-hardware
  boot confirmation is still required for this profile.
- `esp32/devices/partitions.gnpe-pocket-dongle-s3.csv` — stock layout
  with NVS at 0x800000 (past the merged image), so a merged reflash at
  0x0 keeps token/Wi-Fi/pairing. Same placement style as the OLIGHKER
  board's device-local partition file.
- `esp32/main/gnpe_face.{c,h}`, `gnpe_glyphs.h` — ST7735 status face
  backend (boot animation, pairing prompt, up/down state, SAD face).
- `apply_gnpe_entry.py` — the shared-code delta, as an idempotent
  script (equivalent to a small patch):
  1. `HOMEHUB_LED_BACKEND_GNPE_ST7735` added to the existing backend
     choice in `main/Kconfig.projbuild`.
  2. `HOMEHUB_WIFI_COUNTRY` (default "US") and `HOMEHUB_REGION_TEXT`
     (default "USA") Kconfig strings; `wifi_mgr.c` and the
     product-info stub read them. Defaults keep every other board's
     behavior unchanged. Country is a user setting, set in a fragment
     appended after the overlay — see `sdkconfig.user-jp.example`.
  3. Guarded hooks in `led_status.c` (`#if CONFIG_..._GNPE_ST7735`)
     and one `elseif` in `main/CMakeLists.txt`.
- `sdkconfig.user-jp.example` — user-side fragment for Japan. Not part
  of the device entry.

## Build

```sh
idf.py -B build-gnpe -DIDF_TARGET=esp32s3 \
  -DSDKCONFIG=build-gnpe/sdkconfig \
  -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.gnpe-pocket-dongle-s3" build
# in Japan, append the user fragment:
#   ...;devices/sdkconfig.gnpe-pocket-dongle-s3;<path>/sdkconfig.user-jp.example
```

## Still missing for a full upstream PR

- `tools/board.sh` case, `devices/README.md` row + Features column +
  Build row, `../AGENTS.md` and `../README.md` board tables
  (devices/AGENTS.md step 7).
- The face backend draws its own screen instead of the shared
  status-bars/animation path (`HOMEHUB_DISPLAY`); upstream may prefer
  folding ST7735 into that path (80 px wide fits the 56-cell animation
  at scale 1).
- CLA is required for a PR; an issue with this entry attached is the
  no-CLA route.

文書版数： Ver 1.01
