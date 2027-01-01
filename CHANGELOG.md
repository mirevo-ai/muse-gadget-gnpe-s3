# Changelog

## Unreleased

- fast_gcm enabled, GHASH tables in PSRAM (2027-01-01): the GNPE
  overlay now sets `CONFIG_HOMEHUB_FAST_GCM=y` and init calls
  `fast_gcm_set_table_psram(true)`, so the SDK's faster AES-GCM
  GHASH runs on this S3 board with its 8-bit tables in PSRAM
  instead of internal RAM. Upstream defaults `fast_gcm` on only
  for ESP32-C5 + PSRAM -- a conservative default from measuring
  on the C5 alone; the S3 meets the same conditions (hardware
  AES, no GCM engine). It wraps ESP-IDF's one-shot GCM entry
  points, which the PSA driver calls for TLS records, Noise
  transport and QUIC packet protection; CTR stays on the AES
  DMA engine. (The SDK's S3 full-UI board turns hardware AES off
  over DMA bounce-buffer contention; `fast_gcm`'s 2 KB staging
  may avoid bouncing a whole TLS record, untested on a full-UI
  board.) The tables are generated per key and reused for the
  key's lifetime. Measured on real hardware (Doom clip over
  QUIC; QUIC packet protection dominates, Noise/TLS within
  noise): mode 2 (8-bit tables) 0.55 us/B with tables in
  internal RAM, 0.581 us/B in PSRAM (about 5% slower), mode 1
  (4-bit) 0.66 us/B, stock ESP-IDF path 0.80 us/B. A same-content
  16 KB table set referenced from internal RAM vs PSRAM took
  68 ns per reference either way (the working set fits in
  cache). Internal-RAM residency (about 19 KB, on top of the
  51.2 KB of double-buffered display buffers) surfaced ENOMEM
  (Socket send failed 12) / PSA -132 during QUIC streaming;
  PSRAM placement resolved both and raised `heap_free` from
  61 KB to 77 KB. Verified on real hardware 2027-01-01: Doom
  QUIC streaming with the PSRAM-table build, no error 12.
  `gnpe.status` keeps the internal-RAM/DMA/lwIP diagnostics
  (`int_largest_kb`, `int_min_kb`, `dma_free_kb`,
  `dma_largest_kb`, `lwip_ip_memerr`, `lwip_ip_drop`,
  `lwip_link_memerr`, `lwip_link_drop`, `lwip_udp_memerr`,
  `lwip_udp_drop`, `lwip_udp_err`; `CONFIG_LWIP_STATS=y` in the
  overlay). The measurement code (profile counters in
  `gnpe.status`, serial `>gcm_mode=0|1|2` A/B switching,
  `>gcm_prof_reset`, `>gcm_bench`) is not in `main`; it is kept
  on the `fastgcm-measurement` branch, and the README (EN/JA)
  documents how the numbers were measured. Binary hash changes;
  no format or protocol change.

- Wi-Fi join priority (2026-12-31): at boot and on reconnect the
  first saved network (the one `>wifi_connect` named, kept first
  in NVS) now joins whenever a scan hears it, even when another
  saved network is stronger. Previously a weak first network
  (below the quick-join RSSI floor) fell through to a full scan
  and the strongest saved network won -- measured 2026-12-31:
  `wifi_connect` back to the home AP, reboot, and a nearby phone
  tethering AP took over on RSSI. Only when the priority network
  is out of range or its join fails does the strongest saved
  network in range take over, and that fallback join no longer
  moves itself first in the saved list, so the priority survives
  a trip away from it. Bounded by the existing join tries and
  timeout; no new retry loop.

- Tunnel diagnostics (2026-12-31): new read-only `gnpe.status`
  command, and `gnpe.stream` `action: "status"` now returns the
  same diagnostics payload (stream status, connected SSID,
  channel, RSSI, recent rx KB/s, ring fill/minimum, underruns,
  prefetch slots, heap/PSRAM, uptime). Previously the status
  string was put in a bare result field, which the result
  envelope (`wrap_result_json`) silently drops -- it forwards
  only `ok`/`payload`/`error` -- so callers saw just
  `{"ok":true}`. `gnpe.fetch` status/start answers moved into
  `payload` for the same reason.

- Serial-console Wi-Fi provisioning and stream control
  (2026-12-28): the wired console (the same physical-access trust
  as `>sdk_token=`) now takes `>wifi_add={"ssid":"...","password":
  "..."}` (optional `"hidden":true`, optional `"auth":"psk"|"sae"|
  "open"|"owe"` to pin the kind; without it the kind follows the
  saved record or a scan that heard the AP, else PSK), `>wifi_list`
  (SSIDs and kinds only, never passwords) and
  `>wifi_forget={"ssid":"..."}`. Saving has the Settings entry's
  semantics (`app_wifi_set_credentials()`, not compiled in this
  board's build, so the GNPE backend reproduces them over
  `wifi_known_remember()`): a secured network re-entered without
  a password keeps its saved password and never silently becomes
  open, and the change ends any Wi-Fi trial. The saved list holds at most 8 networks, most
  recently saved first; a ninth drops the oldest, re-adding an
  SSID updates it. Saving only: the current connection is not
  dropped, the new network is joined from the next join on -- a
  phone-tethering SSID can be remembered ahead of time.
  `>wifi_connect={"ssid":"..."}` names a saved network to be on
  now: it moves first in the saved list (the join priority, kept
  in NVS across reboots) and is joined at once with
  `wifi_mgr_connect()`, dropping another AP's connection; an
  unsaved SSID is refused. A priority, not a pin: if that AP is
  off, the join fails and the dongle rejoins the AP it was on,
  the named network staying first for the next boot. Also
  `>stream=<playlist URL>` (loops forever;
  `>stream={"url":"...","loops":0,"fps":0}` to specify),
  `>stream_stop` and `>stream_status`, reusing the `gnpe.stream`
  implementation and its URL validation without the tunnel.
  Stream presets for the long URLs: `>stream_save={"name":"doom",
  "url":"https://..."}` remembers a playlist URL under a short
  name (at most 8, names 1-16 of `[A-Za-z0-9_-]`, re-saving
  replaces, a ninth distinct name is refused), `>stream=doom`
  plays it, `>stream_list` lists names only and
  `>stream_forget={"name":"doom"}` deletes one. Kept in NVS
  (`gnpe_streams`) with each URL obfuscated like a Wi-Fi password
  and erased with the pairing on an owner change; the URL is
  validated on save as on play. The
  firmware never echoes or logs the password or the stream URL.
  Every console command answers its failures too, in one shape:
  `@<cmd> {"ok":false,"error":"<reason>",...}` (`invalid_json`,
  `missing_field`, `invalid_ssid`/`invalid_password`/
  `invalid_auth`/`invalid_hidden`/`invalid_name`/`invalid_url`/
  `invalid_loops`/`invalid_fps`, `not_saved`, `full`, `busy`,
  `not_playing`, `join_failed`, `unsupported`, `storage`,
  `memory`); a mistyped command answers `unknown_command` and an
  over-long line `line_too_long`, neither echoing the line.
  `wifi_forget` of an unsaved SSID is `not_saved` (it used to
  report success), and `wifi_list`/`stream_list`/`stream_status`
  gained the same `"ok"` field. Host checks:
  `tools/test_serial_console_errors.py`.
  Hash changes. `>wifi_list` real-device verified 2026-12-28;
  the rest not yet.

- Docs only (2026-12-28): README (EN/JA) now warns that the
  dongle's PCB antenna is very weak (measured RSSI about -75 to
  -85 dBm under 2 m from a low-power AP) and that streaming wants
  the dongle near the AP or a lower bitrate. No code change; the
  v0.2.0 binaries and hashes are unchanged.

## v0.2.0 - 2026-12-28

Full-screen display and video: DMA double-buffered ST7735 output,
`gnpe.image` / `gnpe.anim` / `gnpe.fetch` / `gnpe.stream` (GNPC
clips and HLS-like playlists, see README), HTTP/3 (QUIC) transport
with HTTP/1.1 fallback, one-shot SNTP wall-clock sync, and segment
stall recovery. The entries below are the whole development
history of this release, including the HTTP/2 and TCP-window work
that measurement later removed -- kept as a record, not cleaned up.
`tools/make_stream.py` (ffmpeg -> GNPC segments + playlist) ships
in the repository from this version.

- Transport reorganization (2026-12-28): gnpe.fetch / gnpe.stream
  are now HTTP/3 (QUIC) first with HTTP/1.1 fallback only; HTTP/2
  is removed. Real-device measurement on the weak-RF link:
  HTTP/2 held about 200 KB/s and the ring drained, QUIC on the
  same link held 300-350 KB/s with the ring full and underrun 0,
  so the HTTP/2 layer (espressif/sh2lib + espressif/nghttp
  dependencies, connection/queue/priority code, NOTICE entries)
  and the TCP receive-window tuning
  (CONFIG_LWIP_TCP_WND_DEFAULT=65535 and the
  validate_config.cmake exception that allowed it) are deleted;
  the stock window returns. Parallel segment prefetch (2 slots)
  now runs on HTTP/3 streams only. Also in this build: the
  gnpe_stream task stack is 16384 (was 32768; measured use about
  11.2 KB) with par_pump's 8 KB chunk buffer moved to static
  storage, and segment stall recovery (drop the connection and
  retry the same segment on a fresh one, HTTP/3 first, at most
  five retries with backoff) replaces the old STREAM ERR stop
  after 10 s without data. SNTP one-shot wall-clock sync and the
  h3ck checkpoints (GNPE_H3_DIAG) are kept. Binary hash changes;
  no format or protocol change.
- DIAGNOSTIC BUILD ONLY (2026-12-28, stream stack trim; not a
  release): gnpe_stream task stack 32768 -> 16384. The diag2
  real-device run (QUIC connected, rx ~300-350 KB/s, underrun 0
  at RSSI ~-78 dBm) left heap 15-29K, min 2K, while the stack
  high-water mark at CK10 was 21512 bytes free of 32768 (about
  11.2 KB used, including par_pump's 8 KB chunk buffer), so
  16 KB should leave about 4.7 KB and return 16 KB to the heap.
  Also adds segment stall recovery: after playback has started,
  a segment fetch that dies (10 s without data; observed at
  RSSI -83..-85 dBm after about four loops, ending in STREAM
  ERR) now drops the connection and retries the same segment on
  a fresh one, HTTP/3 first then the usual fallback, skipping
  frames already in the ring, at most five retries with
  2/4/6/8/10 s backoff and a "stream retry N/5" log line;
  cancel is honored throughout. Binary hash changes; no format
  or protocol change.
- DIAGNOSTIC BUILD ONLY (2026-12-28, QUIC wall clock; not a
  release): real-device log showed HTTP/3 was never attempted
  ("http3 skipped: wall clock not set" -> HTTP/2 fallback);
  nothing set the clock on this board. gnpe.fetch / gnpe.stream
  now run one-shot SNTP (pool.ntp.org, 5 s wait, deinit after
  sync, retry at most every 10 min) before the first HTTP/3
  attempt and log "wall clock set: <epoch> via sntp". No
  periodic polling. Binary hash changes; no format or
  protocol change.
- DIAGNOSTIC BUILD ONLY (2026-12-28, QUIC reboot hunt; not a
  release): numbered checkpoints CK01..CK12 from stream start to
  the first ring frame, one serial line each (number + root name /
  status / byte counts / heap / stack high-water mark, never a
  URL, query or hostname; the http3 connected/failed lines also
  drop the hostname), with the last checkpoint kept in RTC
  no-init memory and reported once on the next boot, so a panic
  reboot still shows where the previous boot died. Gated by
  GNPE_H3_DIAG in gnpe_h3.h; remove or disable for a permanent
  build. Binary hash changes; no format or protocol change.
- gnpe.fetch / gnpe.stream over https now try QUIC/HTTP/3 first
  (78/esp-http3 1.6.5, Apache-2.0, fetched at build time, see
  NOTICE; audited 2026-12-27: no telemetry or other-destination
  traffic, fail-closed certificate verification), falling back
  to HTTP/2, then HTTP/1.1 with redirects. UDP avoids the 16KB
  TCP receive window that caps HTTP/2 at window/RTT over WAN
  (about 2.6 Mbps at 50 ms, below the 30 s test clip's
  ~2.7 Mbps, which kept underrunning 2-3 times per loop even
  with parallel prefetch cut to two streams); HTTP/3
  per-stream flow-control windows are 256KB. The component
  takes one DER trust anchor per connection, so a short root
  list (DigiCert G2/G3, ISRG Root X1, GTS Root R1, Amazon Root
  CA 1) is tried in order; hosts chaining elsewhere, without
  QUIC, on non-443 ports, or before the wall clock is set fall
  back. Its INFO path logging is held at WARN so signed URL
  queries stay out of the serial log. Parallel segment prefetch
  runs over HTTP/3 streams the same way as HTTP/2 (status shows
  h3xN). Binary hash changes; no format or protocol change.
- TCP receive window raised 16384 -> 65535 in the GNPE board
  overlay (with SPIRAM_TRY_ALLOCATE_WIFI_LWIP; RX buffers and
  the TCP receive mailbox were already 64, OOSEQ 4), and
  validate_config.cmake's measured-setup exception (previously
  ESP32-C5 only) extended to this backend under the same
  conditions. For comparison against HTTP/3 and for the
  HTTP/2/HTTP/1.1 fallback paths. Binary hash changes.
- gnpe.stream refill is now always-full with no low-water gate:
  every decoded frame, every ring-full wait and every segment-slot
  release immediately retries unsubmitted prefetches, so a freed
  block is re-requested for the next unread segment at once.
  Runway moves from decoded to compressed storage (ring
  180 -> 120 frames, parallel prefetch six -> ten segments,
  per-stream window 128KB -> 96KB, connection window unchanged):
  a compressed second is cheaper in PSRAM than a decoded one, so
  total runway grows to ring + 9 segments for less PSRAM. RFC
  9218 urgency is re-asserted by current queue position
  (PRIORITY_UPDATE), so a segment submitted fifth in line no
  longer competes as an equal when it becomes head. Diagnostics:
  a `stream stat` line every 2s (ring level/minimum, head segment
  state/bytes, ready/downloading/need slot counts, compressed
  buffered bytes, rx KB/s, rx idle time, pump call count/avg/max,
  submits/failures, overflow discards, connection losses,
  underrun count, RSSI, internal heap, PSRAM free/largest block)
  plus underrun/resume lines with counts and buffering duration,
  to split remaining BUFFERING drops into aggregate-rate,
  backpressure-idle, head-starvation, refetch, or CPU causes.
  Binary hash changes; no format or protocol change.
- gnpe.stream buffer refill reworked so playback keeps a full
  runway: VOD playback (re)starts only once the 180-frame ring is
  completely full after start/underrun (live playlists resume at
  4s, as the live edge may never supply a full ring), the producer
  tops the ring up continuously, retries blocked prefetch
  submissions at or below half a ring, and pumps the HTTP/2
  session while decoding ready segments so later slots keep
  receiving. Parallel prefetch widens from four to six segments
  (per-stream flow-control window 256KB -> 128KB, connection
  window 768KB; slot buffers grow in 64KB steps instead of
  doubling, PSRAM reserve 512KB -> 256KB), so total buffered
  runway grows from ring + 3 segments to ring + 5 segments.
  Status shows buffered ring frames (bufN); underrun/resume and
  per-segment ring/slot/PSRAM state are logged. Binary hash
  changes; no format or protocol change.
- gnpe.stream over https now prefetches up to four segments
  concurrently as multiplexed HTTP/2 streams on the one kept
  connection (bounded by the server's MAX_CONCURRENT_STREAMS),
  including across VOD loop boundaries, instead of downloading
  segments one at a time. The head segment decodes into the ring
  incrementally; later segments buffer whole up to 640KB each in
  PSRAM, and a segment over the cap, a refused stream, or an
  invalid prefetched body falls back to the sequential fetch for
  that segment (including the HTTP/1.1 redirect fallback), so
  ordering, backpressure, and validation are unchanged. Repeated
  empty prefetches disable parallelism for the rest of the stream.
  A dead kept HTTP/2 connection now reconnects HTTP/2 once before
  falling back to HTTP/1.1. Plain http stays sequential HTTP/1.1
  keep-alive. Status shows the live stream count (h2xN).
- gnpe.fetch / gnpe.stream over https now use HTTP/2 first
  (espressif/sh2lib 1.1.0, Apache-2.0, over espressif/nghttp
  1.69.0 = nghttp2, MIT; fetched at build time, see NOTICE) on one
  persistent connection, so stream segments no longer pay a TLS
  handshake each. Plain http (LAN) stays HTTP/1.1 keep-alive.
  sh2lib reports no status/headers and does not follow redirects,
  so bodies are validated as before (GNPC magic / #EXTM3U, caps,
  optional SHA-256) and an invalid HTTP/2 body retries once over
  HTTP/1.1, which follows redirects. Flow-control windows raised
  to 256KB; server push refused.
- Managed components are now pinned by a shipped
  dependencies.lock (versions + hashes); scripts/build.sh installs
  it before building. Previously "~" ranges re-resolved at build
  time, so the same source could pick up newer components.
- Binary hash changes (new components linked in); no change to
  commands, clip/playlist formats, or the tunnel protocol.

## v0.1.1 - 2026-12-26

- Pin the CMake generator to Ninja (`idf.py -G Ninja`) and make
  `scripts/build.sh` fail early when ninja/cmake are missing, printing
  their versions and paths.
- Document why: GitHub Actions builds use the ESP-IDF-bundled
  CMake/Ninja via `export.sh`; without ninja on PATH, idf.py silently
  falls back to Unix Makefiles, and the generator difference changes
  layout order, so the same source can produce a different hash.
  To reproduce the same hash, source `export.sh` to use the bundled
  Ninja, or build the same Ninja version yourself and put it on PATH.
- No functional change to the firmware itself, but the binary hash
  changes compared with builds made with a different generator.
