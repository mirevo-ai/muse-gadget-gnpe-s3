#pragma once
#include "led_status.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* GNPE Pocket-Dongle-S3 ST7735 80x160 status face (display only; pairing
 * press semantics unchanged). Call init once, then feed every state. */
void gnpe_face_init(void);
void gnpe_face_set_state(led_state_t state);
/* Client-display push (display only; never executes an approval).
 * kind: 0=info, 1=activity, 2=approval. ASCII text, shown for hold_s. */
void gnpe_face_notify(int kind, const char *text, int hold_s);

/* Tunnel-pushed bitmap/animation (display only).
 * encoding: 0 = raw RGB565 big-endian 80x160 (25600 bytes),
 *           1 = RLE: repeated {count u8 (1-255), colour u16 BE}. */
bool gnpe_face_image(const uint8_t *data, size_t len, int encoding, int hold_s);
bool gnpe_face_anim_begin(int fps, int frames);
bool gnpe_face_anim_chunk(const uint8_t *data, size_t len, int encoding);
bool gnpe_face_anim_play(int loops);
void gnpe_face_anim_stop(void);
bool gnpe_face_anim_demo(int fps, int seconds);

/* gnpe.fetch: download a GNPC clip file from an http(s) URL over Wi-Fi,
 * decode into PSRAM and play locally. sha256_hex may be NULL (64 hex
 * chars when given; playback only on match). loops 0 = forever,
 * fps_override 0 = clip header. Asynchronous; poll the status string
 * ("idle" / "fetching" / "done: ..." / "error: ..."). Display only. */
bool gnpe_face_fetch(const char *url, const char *sha256_hex, int loops,
                     int fps_override);
void gnpe_face_fetch_status(char *out, size_t cap);

/* gnpe.stream: HLS-like streaming. The URL points at an m3u8-style
 * playlist whose segment lines are GNPC clip files (<=90 frames each,
 * relative or absolute http/https URLs). Segments are downloaded in
 * order into a PSRAM ring buffer and played while later segments are
 * prefetched, so length is not capped at one clip. A playlist with
 * #EXT-X-ENDLIST is VOD (loops: default 1, 0 = forever); without it
 * the playlist is reloaded and new segments (by
 * #EXT-X-MEDIA-SEQUENCE) keep playing until stopped, like live HLS.
 * fps_override 0 = segment header. Asynchronous; poll the status
 * string. Display only; BOOT short press stops it. */
bool gnpe_face_stream(const char *url, int loops, int fps_override);
void gnpe_face_stream_status(char *out, size_t cap);
void gnpe_face_stream_stop(void);
bool gnpe_face_stream_playing(void);
/* Why the last gnpe_face_stream() refused: "invalid_url",
 * "invalid_loops", "invalid_fps", "busy" or "memory". */
const char *gnpe_face_stream_start_error(void);

/* Stream/Wi-Fi diagnostics as one JSON object string, for the tunnel
 * (gnpe.status, and gnpe.stream action=status): stream status,
 * connected SSID/channel/RSSI, recent rx rate, ring fill/minimum,
 * underruns, prefetch slots, heap/PSRAM, uptime. Read-only; carries
 * no password, token or URL. Truncated safely if cap is too small
 * (callers use 2048; the TEMP fast_gcm profile object rides along
 * while CONFIG_HOMEHUB_FAST_GCM measurement is in). */
void gnpe_face_diag_json(char *out, size_t cap);

/* Serial-console Wi-Fi provisioning (physical access only, like the
 * >sdk_token= command): one line after the leading '>', either
 *   wifi_add={"ssid":"...","password":"..."}   (password may be ""
 *     for an open network; optional "hidden":true, optional
 *     "auth":"psk"|"sae"|"open"|"owe" to pin the kind)
 *   wifi_list                                    (SSIDs only)
 *   wifi_forget={"ssid":"..."}
 *   wifi_connect={"ssid":"..."}
 * Every answer is one line, @<cmd> {"ok":true,...} or
 * @<cmd> {"ok":false,"error":"<reason>",...} -- failures included,
 * nothing fails silently (unknown wifi_/stream_ words answer
 * unknown_command here; anything else is the stock dispatch's,
 * whose fallback answers @unknown). Passwords are never printed
 * or logged. Saving only: the
 * current connection is not dropped, the new network is used from
 * the next join (disconnect, reboot, or a join scan that finds it).
 * wifi_connect instead names a saved network to be on now: it moves
 * first in the saved list (the join priority, kept in NVS across
 * reboots) and is joined at once, dropping another AP's connection.
 * A priority, not a pin: if it is off, the join fails and the
 * dongle rejoins the AP it was on, the named network staying
 * first for the next boot.
 * Returns true when the line was one of these commands.
 *
 * The same entry also takes stream control, no tunnel needed:
 *   stream=<playlist URL>          (loops forever)
 *   stream={"url":"...","loops":0,"fps":0}
 *   stream_save={"name":"doom","url":"https://..."}
 *   stream=doom                    (a saved preset, by name)
 *   stream={"name":"doom","loops":0,"fps":0}
 *   stream_list                    (names only)
 *   stream_forget={"name":"doom"}
 *   stream_stop
 *   stream_status
 * Presets: at most 8, names 1..16 of [A-Za-z0-9_-], kept in NVS
 * with the URL obfuscated like a Wi-Fi password. The URL is
 * validated on save and on play, and is never echoed back or
 * logged by the firmware. */
bool gnpe_serial_console_command(const char *line);
