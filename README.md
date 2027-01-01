# Muse Gadget on GNPE Pocket-Dongle-S3

[日本語](README.ja.md)

Run the [Muse Gadgets SDK](https://github.com/meta/muse-gadget-sdk)
(Apache-2.0) on the GNPE Pocket-Dongle-S3, an inexpensive ESP32-S3
dongle with a small display: 16 MB flash, 8 MB octal PSRAM, ST7735
80x160 LCD, one BOOT button, no LED, no microphone.

Verified on real hardware: BLE pairing, Wi-Fi connection, the tunnel
to the Muse VM, LAN device discovery (`device.discover`), a custom
`gnpe.notify` command that pushes a short status line from Muse to
the display, and full-screen image / animation / video streaming
commands (`gnpe.image`, `gnpe.anim`, `gnpe.fetch`, `gnpe.stream`)
at 30 fps on the 80x160 display.

This repository is not a fork. It carries a mergeable device entry
(overlay + partition table + display backend) that is applied to a
pinned SDK commit at build time, plus a version-conditional patch for
the ESP-IDF v6.1.1 build warnings
([meta/muse-gadget-sdk#948](https://github.com/meta/muse-gadget-sdk/issues/948)).

## Hardware caveat: the antenna is very weak

The GNPE Pocket-Dongle-S3's PCB antenna is, frankly, terrible.
Measured on real hardware: even under 2 m from an access point set
to low transmit power, RSSI fell to about -75 to -85 dBm. For
anything needing sustained throughput, such as `gnpe.stream` video,
put the dongle close to the AP (around 1 m already helps; sitting
on top of the AP it streamed a full loop with no rebuffering) or
lower the bitrate. QUIC/HTTP/3 held up much better than HTTP/2 on
that lossy link (about 300-350 KB/s with the buffer full, versus
about 200 KB/s and draining; see Transport below), but no protocol
fixes a weak physical layer -- occasional rebuffering at a bad spot
is the antenna, not the code. Ordinary `gnpe.notify` use does not
care.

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
- **`fast_gcm` AES-GCM acceleration with GHASH tables in PSRAM**:
  the SDK's faster GHASH is enabled on this S3 board, but its
  8-bit tables live in PSRAM, not internal RAM. Measured below
  under "AES-GCM acceleration (fast_gcm)".
\1 (not encryption): the SDK token and
  Wi-Fi passwords are XORed with a device-derived keystream before
  they are stored in NVS, so a raw dump does not show them in
  plaintext. The source is open, so treat this as a speed bump only.

## Display commands and file formats

All of these are display-only; none of them approves or executes
anything. The dongle does **not** decode mp4 (or any standard video
codec). Video is transcoded off-device into the small frame format
below, and the dongle plays raw/RLE RGB565 frames.

- **`gnpe.image`**: one 80x160 frame pushed over the tunnel, raw
  RGB565 big-endian (25,600 bytes) or RLE (repeated
  `{count u8 (1-255), colour u16 BE}`), shown for `hold_s`.
- **`gnpe.anim`**: build a clip in PSRAM one frame per chunk command
  (same two encodings, at most 90 frames, fps 1-60), then play it
  locally. `gnpe.anim demo` plays a built-in test pattern.
- **`gnpe.fetch {url, sha256?, loops?, fps?}`**: the tunnel carries
  only a URL; the dongle downloads a GNPC clip file over Wi-Fi,
  decodes it into PSRAM and plays it. `loops: 0` is forever. An
  optional whole-file SHA-256 is checked before playback.
- **`gnpe.stream {url, loops?, fps?}`**: HLS-like streaming. The URL
  is an m3u8-style playlist whose segment lines are GNPC files.
  Segments play from a PSRAM ring buffer (120 frames) while the
  next ones prefetch, so length is not capped at one clip and the
  server can be plain static hosting. A playlist with
  `#EXT-X-ENDLIST` is VOD (`loops: 0` is forever); without it the
  playlist is reloaded and new segments (by
  `#EXT-X-MEDIA-SEQUENCE`) keep playing, like live HLS. BOOT short
  press stops playback.
- **`gnpe.status`**: read-only diagnostics over the tunnel (the
  same payload as `gnpe.stream` with `action: "status"`): stream
  status, connected SSID, channel, RSSI, recent rx KB/s, ring
  buffer fill/minimum, underruns, prefetch slots, heap/PSRAM,
  uptime, and internal-RAM/DMA/lwIP diagnostics
  (`int_largest_kb`, `int_min_kb`, `dma_free_kb`,
  `dma_largest_kb`, `lwip_ip_memerr`, `lwip_ip_drop`,
  `lwip_link_memerr`, `lwip_link_drop`, `lwip_udp_memerr`,
  `lwip_udp_drop`, `lwip_udp_err`). Changes nothing; no
  password, token or URL is included.

### GNPC clip format (v1)

All integers little-endian:

- Header, 16 bytes: magic `GNPC`, version u8 = 1, fps u8 (1-60),
  frames u16 (at most 90), width u16 = 80, height u16 = 160,
  reserved u32 = 0.
- Per frame: payload length u32, encoding u8, payload.
  Encoding 0 = raw565 (25,600 bytes of RGB565 big-endian, wire
  order), encoding 1 = rle565 (repeated
  `{count u8 (1-255), colour u16 BE}`, counts summing to 12,800
  pixels). Per-frame payload cap 38,400 bytes; whole clip/segment
  download cap 3.5 MB.

### Stream playlist format

An m3u8 subset: `#EXTM3U`, `#EXT-X-MEDIA-SEQUENCE`, `#EXTINF`,
`#EXT-X-ENDLIST`. Every non-tag line is one GNPC segment (at most
90 frames), given as an absolute http/https URL or a path relative
to the playlist. Caps: playlist 64 KB, 512 segments per playlist,
10 s read timeout. There is no per-segment hash, so serve over
https (or a trusted LAN) for integrity. Note that a signed playlist
URL does not sign relative segment URLs.

`tools/make_stream.py` is the transcoder side: ffmpeg scales/crops
any input to 80x160 RGB565BE frames, RLE-encodes each frame when
that is smaller, packs GNPC segments and writes `index.m3u8`
(VOD, or `--live` for a rolling-window live playlist;
`--check` re-verifies a directory against the dongle's rules).
Serve the output directory with any static HTTP server or object
store; Muse then sends only the playlist URL. Raw rate is
768 KB/s at 30 fps before RLE; if Wi-Fi cannot keep up, lower fps
first.

### Transport: HTTP/3 first

`gnpe.fetch` / `gnpe.stream` over https try QUIC/HTTP/3 first
([78/esp-http3](https://github.com/78/esp-http3) 1.6.5,
Apache-2.0, fetched at build time and pinned in
`dependencies.lock`; see NOTICE), falling back to HTTP/1.1 with
keep-alive and redirects (at most 3, never https down to http).
Plain http (LAN hosting) is HTTP/1.1 from the start. Segment
prefetch runs as multiplexed HTTP/3 streams on one connection.
No credentials, cookies or token are sent on either transport.

Why QUIC: measured on real hardware (2026-12-28) on a weak-RF
link (RSSI about -78 dBm), HTTP/2 held about 200 KB/s and the
ring drained, while QUIC on the same link held 300-350 KB/s with
the ring full. HTTP/2 support was therefore removed again; the
full history is in [CHANGELOG.md](CHANGELOG.md).

Two caveats. Certificate date verification needs wall-clock time,
so the first HTTP/3 attempt runs a one-shot SNTP sync
(pool.ntp.org, then stops; no periodic polling). And esp-http3
takes one DER trust anchor per connection, so a short root list
(DigiCert G2/G3, ISRG Root X1, GTS Root R1, Amazon Root CA 1) is
tried in order; a host chaining elsewhere, without QUIC, or on a
non-443 port falls back to HTTP/1.1. Root rotation needs a
firmware update -- this is more fragile than the HTTP/1.1 CA
bundle, and esp-http3 itself is a young library (started
2025-11-29), so the version is pinned and updates get a diff
audit first.

### AES-GCM acceleration (fast_gcm): tables in PSRAM, internal RAM kept free

The GNPE overlay sets `CONFIG_HOMEHUB_FAST_GCM=y`. Upstream
defaults the SDK's faster AES-GCM GHASH (`fast_gcm`) on only for
ESP32-C5 + PSRAM. That C5-only default is a conservative default
based on measurement on the C5 alone, not an S3 limitation: the
ESP32-S3 also has hardware AES and no dedicated GCM engine, so it
meets the same conditions. `fast_gcm` wraps ESP-IDF's one-shot
GCM entry points, which the PSA driver calls for TLS records,
Noise transport and QUIC packet protection; CTR stays on the AES
DMA engine. (For contrast, the SDK's S3 full-UI board turns
hardware AES off entirely because of DMA bounce-buffer
contention. `fast_gcm` stages data through a 2 KB buffer, which
may avoid bouncing a whole TLS record; that possibility is
untested on a full-UI board.)

The decision that matters on this board is where the GHASH
tables live. The 8-bit tables are generated per key and reused
for the key's lifetime, so they are resident for as long as a
session lasts. Kept in internal RAM they occupy about 19 KB --
and internal RAM is exactly what everything else here fights
over:

```
internal RAM (scarce, DMA-capable)
[ display buffers 2 x 25.6 KB = 51.2 KB ][ Wi-Fi / lwIP / DMA / sockets ... ][ free ]
                                          ^ about 19 KB of GHASH tables here
                                            surfaced ENOMEM (Socket send failed 12)
                                            and PSA -132 during QUIC streaming
PSRAM (8 MB)
[ stream ring / clip buffers ... ][ 8-bit GHASH tables, per key ][ ... ]
```

So this build calls `fast_gcm_set_table_psram(true)` at init and
the tables live in PSRAM. That resolved the ENOMEM / PSA -132
failures during QUIC streaming and raised `heap_free` from
61 KB to 77 KB, at a speed cost of only about 5% (below). The
PSRAM-table build was verified on real hardware on 2027-01-01:
Doom QUIC streaming ran with no Socket-send error 12.

Measured on real hardware (2027-01-01, Doom clip over QUIC;
method below). QUIC packet protection dominates the AES-GCM
workload; Noise and TLS are within measurement noise by
comparison:

| GHASH route | QUIC packet protection |
| --- | --- |
| mode 2, 8-bit tables in internal RAM | 0.55 us/B |
| mode 2, 8-bit tables in PSRAM (this build) | 0.581 us/B |
| mode 1, 4-bit tables | 0.66 us/B |
| mode 0, stock ESP-IDF path | 0.80 us/B |

PSRAM tables cost about 5% against internal-RAM tables
(0.55 -> 0.581 us/B) and are still well ahead of the stock IDF
path (0.80 us/B). A same-content 16 KB table set (four 8-bit
GHASH tables' worth) referenced from internal RAM vs PSRAM took
68 ns per reference either way -- the working set fits in cache,
so placement is a memory decision, not a speed decision.

How this was measured: the measurement code is not in `main`;
it is kept on the **`fastgcm-measurement`** branch. That branch
adds profile counters (AES-GCM calls/bytes/microseconds per
route, `fast` vs `idf`, and per inferred caller class: 256-bit
key = Noise, 128-bit key + 13-byte AAD = TLS 1.2 record,
128-bit key + other AAD = QUIC), readable as a `gcm` object in
`gnpe.status`; serial `>gcm_mode=0|1|2` switches the GHASH
implementation for A/B runs (switch while no stream is running)
and `>gcm_prof_reset` zeroes the counters; serial `>gcm_bench`
times 1M random and 1M sequential lookups over the same 16 KB
table set in internal RAM vs PSRAM, with matching checksums.
The workload numbers above come from playing the Doom clip via
`gnpe.stream` over QUIC/HTTP/3, then reading the counters back
through `gnpe.status` and dividing microseconds by bytes per
caller class, while watching `heap_free` and the internal-RAM /
DMA / lwIP diagnostics in the same payload. Note the A/B caveat
found while measuring: switching modes does not free already
resident tables, so a mode comparison run after internal-RAM
tables exist is contaminated by their residency -- compare
across fresh boots.

## Serial-console commands

The wired console (USB Serial/JTAG, 115200) takes one command per
line after a leading `>`, ended with LF (Ctrl+J in Tera Term; there
is no echo). This is physical access, the same trust as the stock
`>sdk_token=` command. Besides that stock command, this build adds:

- `>wifi_add={"ssid":"...","password":"..."}` -- remember a Wi-Fi
  network. JSON, so SSIDs and passwords may contain spaces.
  `"password":""` is an open network (or, for an SSID already saved
  as secured, keeps the saved password -- it never silently becomes
  open). Optional `"hidden":true` for a non-broadcast SSID, and
  optional `"auth":"psk"|"sae"|"open"|"owe"` to pin the kind;
  without it the kind follows the saved record or a scan that heard
  the AP (WPA3-only is saved as SAE), else PSK (WPA2-or-better, so
  a WPA2/WPA3 transition hotspot works). Pin `"auth":"sae"` for a
  WPA3-only hotspot added while it is off. At most 8 networks are
  kept, most recently saved first; a ninth drops the oldest, and
  re-adding an SSID updates it. Saving only: the current connection
  is not dropped, the new network is joined from the next join on
  (a disconnect, a reboot, or a join scan that finds it), so a
  phone-tethering SSID can be remembered ahead of time.
- `>wifi_list` -- the saved SSIDs and kinds. Passwords are never
  printed.
- `>wifi_forget={"ssid":"..."}` -- forget one saved network.
- `>wifi_connect={"ssid":"..."}` -- be on this saved network now:
  it moves first in the saved list (the join priority, kept in NVS,
  so it survives a reboot) and is joined at once, dropping the
  connection to another AP. An SSID that is not saved is refused
  (`"error":"not_saved"`; `wifi_add` it first). A priority, not a
  pin: if that AP is off the join fails (`"error":"join_failed"`)
  and the dongle rejoins the AP it was on; the named network stays
  first, so at the next boot and on reconnect it joins whenever it
  is heard, even if another saved network is stronger. Only when
  it is out of range or its join fails does the strongest saved
  network in range take over, and that fallback does not replace
  the priority. Switching APs interrupts a
  running
  stream; its stall retry reconnects on the new network.
- `>stream=<playlist URL>` -- start `gnpe.stream` playback directly,
  no tunnel needed; loops forever. `>stream={"url":"...","loops":0,
  "fps":0}` specifies loops/fps. Same URL validation as the tunnel
  command. The firmware never echoes or logs the URL.
- `>stream_save={"name":"doom","url":"https://..."}` -- remember a
  playlist URL under a short name, so it can be played with
  `>stream=doom` (or `>stream={"name":"doom","loops":0,"fps":0}`)
  instead of typing the whole URL. At most 8 presets, names 1-16
  characters of `[A-Za-z0-9_-]`; re-saving a name replaces its URL,
  a ninth distinct name is refused (`"error":"full"`). Kept in NVS
  with the URL obfuscated like a Wi-Fi password (a raw flash dump
  does not show it; it is obfuscation, not encryption), and erased
  with the pairing on an owner change. The URL is validated on
  save with the same checks as playback.
- `>stream_list` -- the saved preset names. URLs are never printed.
- `>stream_forget={"name":"doom"}` -- forget one preset.
- `>stream_stop`, `>stream_status` -- stop / report playback.

Answers come back as `@wifi_add {"ok":true,...}` and the like.
Passwords are never printed or logged by the firmware (what you
type is, of course, in your own terminal scrollback).

Every command answers, including the failures -- nothing fails
silently. A failure is `@<cmd> {"ok":false,"error":"<reason>",...}`
with a reason such as `invalid_json`, `missing_field`,
`invalid_ssid`, `invalid_password`, `invalid_auth`,
`invalid_hidden`, `invalid_name`, `invalid_url`, `invalid_loops`,
`invalid_fps`, `not_saved` (forget/connect/play of something that
isn't saved), `full` (a ninth preset), `busy` (another console
command or stream is running), `not_playing` (`stream_stop` with
nothing playing), `join_failed`, `unsupported`, `storage` or
`memory`. A mistyped command answers `unknown_command` (the line
itself is never echoed back), and a line over the console's
1023-byte limit answers `@unknown {"ok":false,
"error":"line_too_long"}`. `tools/test_serial_console_errors.py`
checks the validators and answer shapes on the host.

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
