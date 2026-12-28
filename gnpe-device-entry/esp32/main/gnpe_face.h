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
