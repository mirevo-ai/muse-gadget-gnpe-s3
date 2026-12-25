# Muse Gadget on GNPE Pocket-Dongle-S3

[日本語](README.ja.md)

Run the [Muse Gadgets SDK](https://github.com/meta/muse-gadget-sdk)
(Apache-2.0) on the GNPE Pocket-Dongle-S3, an inexpensive ESP32-S3
dongle with a small display: 16 MB flash, 8 MB octal PSRAM, ST7735
80x160 LCD, one BOOT button, no LED, no microphone.

Verified on real hardware: BLE pairing, Wi-Fi connection, the tunnel
to the Muse VM, LAN device discovery (`device.discover`), and a custom
`gnpe.notify` command that pushes a short status line from Muse to
the display.

This repository is not a fork. It carries a mergeable device entry
(overlay + partition table + display backend) that is applied to a
pinned SDK commit at build time, plus a version-conditional patch for
the ESP-IDF v6.1.1 build warnings
([meta/muse-gadget-sdk#948](https://github.com/meta/muse-gadget-sdk/issues/948)).

## What is different from a stock build

- **Status face** on the ST7735: boot animation, pairing prompt,
  WiFi/WS/TUN up/down state, a SAD face after a drop, and a
  token-not-set screen. State you can see at a glance.
- **NVS moved to 0x800000**, past the merged image, so reflashing a
  merged image at 0x0 keeps the SDK token, Wi-Fi credentials and
  pairing. `erase-flash` still clears everything.
- **Country is a user setting**, not a board fact. The device entry is
  country-neutral; `gnpe-device-entry/sdkconfig.user-jp.example` is the
  Japan fragment. Append your own fragment for your country.
- **Community-build hardening** in the overlay: `net.forward` off,
  error/bug reports off, OTA off. Drop that block for a stock profile.
- **No per-build random signature**: signed-app generation is off in
  the overlay, so the same source produces the same merged hash
  (see Reproducibility). Secure Boot stays off; enabling it means
  signing with your own key.
- **`gnpe.notify`**: Muse pushes a short ASCII line (info / activity /
  approval) to the display over the existing Noise session. Display
  only; it never approves anything.
- **Stored-secret obfuscation** (not encryption): the SDK token and
  Wi-Fi passwords are XORed with a device-derived keystream before
  they are stored in NVS, so a raw dump does not show them in
  plaintext. The source is open, so treat this as a speed bump only.

## Build

CI builds both variants (jp and neutral) on every push with ESP-IDF
v6.1.1 in the official `espressif/idf:v6.1.1` container and uploads the
merged image plus `SHA256SUMS` as artifacts. Prebuilt images are also
attached to Releases, for people who cannot build locally. Note that
the on-device display text includes Japanese. If you want English
display text, please patch it yourself -- the strings are easy to find.

Locally, with ESP-IDF v6.1.1 sourced:

```sh
VARIANT=jp bash scripts/build.sh        # or VARIANT=neutral
```

The image is tokenless. Flash the merged image at **0x0** and run
`verify-flash 0x0` right after; then send the SDK token from
<https://gadgets.muse.ai/install> and pair from the Muse app.
Step-by-step setup (Japanese): [docs/setup.ja.md](docs/setup.ja.md).

## Reproducibility

Why bother: two checks. First, that a local build and the GitHub
(CI) build do not differ. Second, that anyone who copies this tree
can first produce the same binary. If the hashes match, flashing
the CI artifact and rebuilding locally give the same firmware, and
you can verify that with SHA256. If they do not match, something in
the toolchain or the inputs has drifted.


The build pins the SDK commit, ESP-IDF v6.1.1, `SOURCE_DATE_EPOCH`,
`ZERO_AR_DATE`, and `CONFIG_APP_REPRODUCIBLE_BUILD=y` (no compile
date/time in the descriptors, path prefix mapping on). Two builds of
the same commit in the same container should produce byte-identical
merged images; compare `SHA256SUMS` between CI runs, or between CI and
a local container build, to check. Images built before this fragment
existed embed their build date/time and will not match.

One more piece was needed for that to actually hold: signed-app
generation is turned off in the GNPE overlay
(`CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=n`,
`CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT=n`,
`CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=n`). The stock
`sdkconfig.defaults` signs the app with the bundled dev key, and
espsecure uses RSA-PSS with a fresh random salt on every build, so
the merged hash changed even for identical source -- the signature
block was the only differing part. We deliberately do not sign, so
that the same source produces the same hash. Secure Boot itself
stays off; if you enable Secure Boot, you must sign with your own
key instead, and the hash will then depend on that signing step.
This profile deviates from stock, so real-hardware boot confirmation
is still required.

The generator matters too. GitHub CI builds with Ninja, because the
`espressif/idf` container's `export.sh` puts the bundled CMake/Ninja
first. A local shell with a partially set PATH silently falls back
to Unix Makefiles (idf.py picks Ninja only if it is on PATH), and the
different generator can change ordering inside the image, so the
merged hash differs even with identical source and toolchain. We
therefore build with Ninja locally as well: `scripts/build.sh`
requires `ninja` and `cmake` on PATH and passes `-G Ninja`
explicitly, failing loudly instead of silently producing a different
binary. If you want to reproduce the CI hash, source ESP-IDF's
`export.sh` so the bundled CMake/Ninja are used -- or build the same
Ninja version yourself and put it on PATH. Aligning everything on
GNU Make instead was considered, but CI uses the IDF-bundled tools,
so matching the build environment's own make (Ninja) is the smaller
assumption.

## Security notes

The link is not plaintext: TLS on the outside, a Noise XX session
(X25519 + AES-256-GCM) inside it, and BLE pairing uses an
application-layer P-256 ECDH + AES-256-GCM record. The weak side is
storage: secrets live in NVS (obfuscated, see above), so treat the
dongle like a key and revoke the token if you lose it.

## Testing

Besides real hardware, the merged image was boot-tested in the
Espressif QEMU fork for ESP32-S3: the VM stayed running with the PC
in the application IRAM range, confirming the bootloader reaches the
app. QEMU cannot verify the display, radio, or USB Serial JTAG
console output, so those still need real hardware.

## Purchase links

This is the listing I bought from.

Disclosure: the purchase links in this repository include affiliate
and referral links (advertising). The content is based on my own
measurements and work.

- Listing: https://s.click.aliexpress.com/e/_c4Vwa4Jj
    - The recommended variant is "With-Case No-SD". If it is sold
      out, try this listing instead: https://s.click.aliexpress.com/e/_c3AyCzHL
    - If you buy one, buying 2-3 from the start is a good idea.

The variants are case / no case x microSD / no microSD. The photo
shows the recommended With-Case No-SD.

![With-Case No-SD (recommended)](https://qiita-image-store.s3.ap-northeast-1.amazonaws.com/0/4527038/165b21e6-50cc-4498-a51d-76c6cbe489ef.jpeg)

※The links above are affiliate links. A purchase through them may
pay the author a referral fee. The price does not go up.

If you have a Rakuten ID, please consider registering for Rakuten
Rebates through this referral link and buying via Rebates -- it earns
Rakuten points and counts as a referral for the author:
https://www.rebates.jp/referrer?referrerid=uI2VCa%2BLf%2BQ%3D

## Issues and support

Issues are welcome. That said, this is a personal project with no
support guarantee: if nobody responds, please fix it yourself and use
your fixed version. Pull requests are welcome too, but the same applies.

## License

Apache License 2.0, same as the SDK. See [LICENSE](LICENSE) and
[NOTICE](NOTICE). Not an official Meta project.
