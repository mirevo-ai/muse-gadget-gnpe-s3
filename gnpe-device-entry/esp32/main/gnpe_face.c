/* GNPE Pocket-Dongle-S3 ST7735 (80x160) status face for Muse Gadgets SDK.
 * Pins/init from the 4GLTECELL gnpe_ui driver (hardware-verified there):
 * SCLK10 MOSI11 CS12 DC13 RST14, col offset 24, MADCTL 0xC8, SPI2 20MHz.
 * Display only: pairing press counting is untouched (BACKEND_NONE semantics).
 * Shows a Muse face, pairing prompt, button-pressed feedback, link state.
 *
 * Full-screen DMA flush (2026-12-26): internal-SRAM double buffer held
 * in wire order (RGB565 big-endian), one queued DMA transaction per
 * frame at 20MHz (25,600B = 10.24ms, ~97fps transfer ceiling, so
 * 30fps has large margin). Drawing into the back buffer overlaps the
 * front buffer's transfer; the CPU only waits at the next flush.
 * Design follows the esp_lcd SPI-IO DMA queue pattern (Apache-2.0);
 * no library code is copied. Sprite/palette layers, if added, sit
 * above this full-screen transfer. */
#include "gnpe_face.h"
#include "cJSON.h"
#include "config_store.h"   /* stream presets in NVS, obfuscated */
#include "identity.h"
#include "link_pairing.h"
#include "noise_control.h"
#include "noise_tunnel.h"
#include "pixel_font.h"
#include "tunnel_netif.h"
#include "wifi_known.h"
#include "wifi_mgr.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"  /* TEMP gcm_bench placement check */
#include "esp_http_client.h"
#include "gnpe_h3.h"  /* 78/esp-http3 (Apache-2.0) QUIC/HTTP/3 wrapper */
#include <time.h>
#include "esp_log.h"
#include "esp_system.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "psa/crypto.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "gnpe.face";

/* TEMP fast_gcm profile (2027-01-01 measurement; remove with
 * apply_gnpe_entry.py section 7g): counters live in the SDK's
 * main/fast_gcm.c wrap points. [route][class][calls, bytes, us],
 * route 0 = fast path, 1 = IDF fallback (everything while the
 * mode is OFF, for the A/B); class inferred from key size / AAD
 * length: 0 = 256-bit key (Noise), 1 = 128-bit + AAD 13 (TLS 1.2
 * record), 2 = 128-bit + other AAD (QUIC header), 3 = other. */
#include "sdkconfig.h"
#if CONFIG_HOMEHUB_FAST_GCM
#include "fast_gcm.h"
extern void gnpe_fastgcm_profile(unsigned out[2][4][3]);
extern void gnpe_fastgcm_profile_reset(void);
/* TEMP diag (2027-01-01): allocated 8-bit GHASH tables and
 * whether they live in PSRAM (apply section 7g). */
extern void gnpe_fastgcm_table_info(int *count, int *psram);
#endif
#if CONFIG_LWIP_STATS
#include "lwip/stats.h"  /* TEMP diag: mem/udp error counters */
#endif

#if GNPE_H3_DIAG
/* Diagnostic checkpoints (see gnpe_h3.h). RTC no-init memory
 * survives a panic reboot (not a power loss), so the last
 * checkpoint reached is still readable on the next boot. */
#define H3CK_MAGIC 0x48334B31u        /* "H3K1" */
static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    int32_t ck;                       /* last checkpoint, 0 = none */
    int32_t root_try;                 /* last root trial, -1 = none */
    uint32_t boots;
} s_h3ck_rtc;
static int s_h3ck_last;               /* this boot, first-pass gate */

void gnpe_h3ck(int ck, int root_try, const char *fmt, ...)
{
    /* First pass only, so loop iterations cannot overwrite the
     * initial-connection evidence; CK01 (new stream job) resets,
     * CK03/CK05 repeat per root trial by design. */
    if (ck == 1) s_h3ck_last = 0;
    if (ck <= s_h3ck_last && ck != 3 && ck != 5) return;
    if (ck > s_h3ck_last) s_h3ck_last = ck;
    s_h3ck_rtc.magic = H3CK_MAGIC;
    s_h3ck_rtc.ck = ck;
    if (root_try >= 0) s_h3ck_rtc.root_try = root_try;
    char detail[96] = "";
    if (fmt && fmt[0]) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(detail, sizeof(detail), fmt, ap);
        va_end(ap);
    }
    ESP_LOGI("h3ck", "CK%02d root_try=%d heap=%uK stk_hwm=%u %s", ck,
             (int)s_h3ck_rtc.root_try,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) /
                        1024),
             (unsigned)uxTaskGetStackHighWaterMark(NULL), detail);
}

void gnpe_h3ck_boot_report(void)
{
    if (s_h3ck_rtc.magic == H3CK_MAGIC) {
        ESP_LOGW("h3ck", "prev boot last CK%02d root_try=%d boots=%u "
                 "(diag build)", (int)s_h3ck_rtc.ck,
                 (int)s_h3ck_rtc.root_try, (unsigned)s_h3ck_rtc.boots);
        s_h3ck_rtc.boots++;
    } else {
        s_h3ck_rtc.magic = H3CK_MAGIC;
        s_h3ck_rtc.boots = 1;
        ESP_LOGI("h3ck", "diag checkpoints armed, no prev boot record");
    }
    s_h3ck_rtc.ck = 0;
    s_h3ck_rtc.root_try = -1;
    s_h3ck_last = 0;
}
#else
void gnpe_h3ck(int ck, int root_try, const char *fmt, ...)
{ (void)ck; (void)root_try; (void)fmt; }
void gnpe_h3ck_boot_report(void) { }
#endif
#define PIN_SCLK 10
#define PIN_MOSI 11
#define PIN_CS 12
#define PIN_DC 13
#define PIN_RST 14
#define PIN_BOOT 0
#define W 80
#define H 160
#define COL_OFFSET 24
#define SPI_CHUNK 64
#define FB_BYTES (W * H * 2)

/* White background, black text (owner feedback: cyan/yellow text unreadable
 * on this panel). Accents are dark green / red only, never cyan/yellow. */
/* Colours are stored pre-swapped (wire order) so flush is zero-copy. */
#define SWAP16(c) ((uint16_t)(((c) >> 8) | ((c) << 8)))
#define C_BG SWAP16(0xFFFF)
#define C_FG SWAP16(0x0000)
#define C_DIM SWAP16(0x4208)
#define C_ACC SWAP16(0x0000)
#define C_OK SWAP16(0x04A0)
#define C_WARN SWAP16(0xF800)
#define C_ERR SWAP16(0xF800)
#define C_CHEEK SWAP16(0xFBEF)

#include "gnpe_glyphs.h"

static spi_device_handle_t s_spi;
/* Internal SRAM (DMA-capable), 2 x 25.6KB. Drawing targets s_draw;
 * the other buffer may still be transferring. */
static DRAM_ATTR __attribute__((aligned(4))) uint16_t s_fb[2][W * H];
static uint16_t *s_draw = s_fb[0];
static int s_draw_idx;
static spi_transaction_t s_trans;
static bool s_pending;
static bool s_ok;
static atomic_int s_state = LED_STATE_BOOT;

void gnpe_face_set_state(led_state_t state) { atomic_store(&s_state, state); }

static bool spi_tx(const uint8_t *d, size_t n)
{
    while (n) {
        size_t chunk = n > SPI_CHUNK ? SPI_CHUNK : n;
        spi_transaction_t t = {.length = chunk * 8, .tx_buffer = d};
        if (spi_device_polling_transmit(s_spi, &t) != ESP_OK) return false;
        d += chunk; n -= chunk;
    }
    return true;
}
static void lcd_cmd(uint8_t c) { gpio_set_level(PIN_DC, 0); spi_tx(&c, 1); }
static void lcd_cmd_data(uint8_t c, const uint8_t *d, size_t n)
{
    lcd_cmd(c);
    if (n) { gpio_set_level(PIN_DC, 1); spi_tx(d, n); }
}
static void wait_pending(void)
{
    if (!s_pending) return;
    spi_transaction_t *done = NULL;
    spi_device_get_trans_result(s_spi, &done, portMAX_DELAY);
    s_pending = false;
}
static void flush(void)
{
    if (!s_ok) return;
    /* Previous frame must finish before DC toggles for commands. */
    wait_pending();
    uint8_t caset[4] = {0, COL_OFFSET, 0, COL_OFFSET + W - 1};
    uint8_t raset[4] = {0, 0, 0, H - 1};
    lcd_cmd_data(0x2A, caset, 4);
    lcd_cmd_data(0x2B, raset, 4);
    lcd_cmd(0x2C);
    gpio_set_level(PIN_DC, 1);
    memset(&s_trans, 0, sizeof(s_trans));
    s_trans.length = FB_BYTES * 8;
    s_trans.tx_buffer = s_draw;
    if (spi_device_queue_trans(s_spi, &s_trans, portMAX_DELAY) == ESP_OK) {
        s_pending = true;
        /* Next drawing goes to the other buffer while DMA runs. */
        s_draw_idx ^= 1;
        s_draw = s_fb[s_draw_idx];
    }
}
static void px(int x, int y, uint16_t c)
{
    if (x >= 0 && x < W && y >= 0 && y < H) s_draw[y * W + x] = c;
}
static void rect(int x, int y, int w, int h, uint16_t c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > W) w = W - x;
    if (y + h > H) h = H - y;
    if (w <= 0 || h <= 0) return;
    uint32_t pair = (uint32_t)c | ((uint32_t)c << 16);  /* 2 px at once */
    for (int j = y; j < y + h; j++) {
        uint16_t *row = &s_draw[j * W + x];
        int i = 0;
        if (((uintptr_t)row & 2) && w > 0) row[i++] = c;
        for (; i + 1 < w; i += 2) *(uint32_t *)(row + i) = pair;
        if (i < w) row[i] = c;
    }
}
static void disc(int cx, int cy, int r, uint16_t c)
{
    for (int y = -r; y <= r; y++)
        for (int x = -r; x <= r; x++)
            if (x * x + y * y <= r * r) px(cx + x, cy + y, c);
}
static void ring(int cx, int cy, int r, uint16_t c)
{
    for (int y = -r - 1; y <= r + 1; y++)
        for (int x = -r - 1; x <= r + 1; x++) {
            int d = x * x + y * y;
            if (d <= r * r && d > (r - 2) * (r - 2)) px(cx + x, cy + y, c);
        }
}
/* ASCII via pixel_font, scaled. */
static void text_ascii(int x, int y, const char *s, int scale, uint16_t c)
{
    for (; *s; s++, x += (PIXEL_FONT_WIDTH + 1) * scale) {
        if (*s < PIXEL_FONT_FIRST || *s > PIXEL_FONT_LAST) continue;
        const uint8_t *g = pixel_font[*s - PIXEL_FONT_FIRST];
        for (int col = 0; col < PIXEL_FONT_WIDTH; col++)
            for (int row = 0; row < PIXEL_FONT_HEIGHT; row++)
                if (g[col] & (1 << row))
                    rect(x + col * scale, y + row * scale, scale, scale, c);
    }
}
/* One line of 20x20 glyphs by index, centered. */
static void text_glyphs(int y, const uint8_t *idx, int n, uint16_t c)
{
    int x = (W - n * 20) / 2;
    for (int k = 0; k < n; k++, x += 20) {
        const uint8_t *g = gnpe_glyph20[idx[k]];
        for (int row = 0; row < 20; row++)
            for (int col = 0; col < 20; col++)
                if (g[row * 3 + col / 8] & (0x80 >> (col % 8)))
                    px(x + col, y + row, c);
    }
}
/* glyph order: 0ボ 1タ 2ン 3を 4押 5せ 6！ 7れ 8た 9接 10続 11中 12待 13機 */

typedef enum { FACE_NORMAL, FACE_EXCITED, FACE_HAPPY, FACE_ERROR,
               FACE_SLEEP, FACE_WAKE, FACE_STRETCH, FACE_SAD } face_t;

static void draw_face(face_t f, uint16_t accent)
{
    ring(40, 42, 34, accent);
    disc(16, 54, 5, C_CHEEK);
    disc(64, 54, 5, C_CHEEK);
    if (f == FACE_SLEEP) {            /* closed eyes, Zzz */
        rect(22, 38, 10, 2, C_FG); rect(48, 38, 10, 2, C_FG);
        text_ascii(58, 10, "Z", 1, C_DIM);
        text_ascii(64, 4, "Z", 1, C_DIM);
    } else if (f == FACE_WAKE) {      /* half-open eyes */
        rect(23, 37, 8, 3, C_FG); rect(49, 37, 8, 3, C_FG);
        disc(27, 36, 2, C_FG); disc(53, 36, 2, C_FG);
    } else if (f == FACE_STRETCH) {   /* ^^ eyes + arms up */
        for (int i = 0; i < 8; i++) {
            rect(20 + i, 38 - i / 2, 2, 2, C_FG); rect(34 - i, 38 - i / 2, 2, 2, C_FG);
            rect(46 + i, 38 - i / 2, 2, 2, C_FG); rect(60 - i, 38 - i / 2, 2, 2, C_FG);
        }
        for (int i = 0; i < 12; i++) {  /* arms raised diagonally */
            rect(8 - i / 2, 44 - i, 3, 3, accent);
            rect(69 + i / 2, 44 - i, 3, 3, accent);
        }
        disc(3, 30, 3, accent); disc(77, 30, 3, accent);
    } else if (f == FACE_SAD) {       /* ・×・ SAD Mac style */
        disc(27, 36, 2, C_FG); disc(53, 36, 2, C_FG);
        for (int i = 0; i < 7; i++) {   /* droopy brows */
            rect(21 + i, 29 + i / 2, 2, 2, C_FG);
            rect(57 - i, 29 + i / 2, 2, 2, C_FG);
        }
    } else if (f == FACE_EXCITED) {          /* ^^ eyes */
        for (int i = 0; i < 8; i++) {
            rect(20 + i, 38 - i / 2, 2, 2, C_FG); rect(34 - i, 38 - i / 2, 2, 2, C_FG);
            rect(46 + i, 38 - i / 2, 2, 2, C_FG); rect(60 - i, 38 - i / 2, 2, 2, C_FG);
        }
    } else if (f == FACE_ERROR) {     /* xx eyes */
        for (int i = 0; i < 9; i++) {
            rect(23 + i, 32 + i, 2, 2, C_ERR); rect(31 - i, 32 + i, 2, 2, C_ERR);
            rect(49 + i, 32 + i, 2, 2, C_ERR); rect(57 - i, 32 + i, 2, 2, C_ERR);
        }
    } else {
        disc(27, 36, 4, C_FG);
        disc(53, 36, 4, C_FG);
        disc(28, 35, 1, C_BG);
        disc(54, 35, 1, C_BG);
    }
    if (f == FACE_SAD) {              /* × mouth */
        for (int i = 0; i < 9; i++) {
            rect(36 + i, 52 + i, 2, 2, C_ERR);
            rect(44 - i, 52 + i, 2, 2, C_ERR);
        }
    } else if (f == FACE_SLEEP) {     /* small o mouth */
        ring(40, 56, 3, C_FG);
    } else if (f == FACE_STRETCH) {   /* yawn */
        disc(40, 57, 6, C_FG);
        disc(40, 57, 3, C_BG);
    } else if (f == FACE_HAPPY) {            /* open mouth */
        disc(40, 56, 7, C_FG);
        disc(40, 54, 7, C_BG);
        rect(33, 56, 14, 3, C_FG);
    } else if (f == FACE_ERROR) {
        rect(32, 58, 16, 2, C_FG);
    } else {                          /* smile arc */
        for (int x = -12; x <= 12; x++) {
            int y = 52 + (144 - x * x) / 24;
            rect(40 + x, y, 2, 2, C_FG);
        }
    }
    text_ascii(22, 84, "Muse", 2, accent);
}


/* heartbeat-equivalent status lines (up/up form), ASCII scale 1, 13 chars max */
static void draw_status(int y, int lines)
{
    char buf[32];
    bool wifi = wifi_mgr_is_connected();
    bool ws = noise_ctrl_is_connected();
    bool tun = noise_tunnel_is_connected();
    snprintf(buf, sizeof(buf), "WiFi %s", wifi ? "up" : "down");
    text_ascii(2, y, buf, 1, wifi ? C_OK : C_ERR);
    snprintf(buf, sizeof(buf), "WS   %s", ws ? "up" : "down");
    text_ascii(2, y + 10, buf, 1, ws ? C_OK : C_ERR);
    snprintf(buf, sizeof(buf), "TUN  %s", tun ? "up" : "down");
    text_ascii(2, y + 20, buf, 1, tun ? C_OK : C_ERR);
    unsigned long up = (unsigned long)(esp_timer_get_time() / 1000000);
    if (up < 3600) snprintf(buf, sizeof(buf), "up %lus", up);
    else snprintf(buf, sizeof(buf), "up %luh%02lum", up / 3600, (up % 3600) / 60);
    text_ascii(2, y + 30, buf, 1, C_DIM);
    if (lines < 5) return;
    snprintf(buf, sizeof(buf), "heap %uK",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    text_ascii(2, y + 40, buf, 1, C_DIM);
    tunnel_stats_t t;
    tunnel_netif_get_stats(&t);
    snprintf(buf, sizeof(buf), "rx%luK tx%luK",
             (unsigned long)(t.rx_bytes / 1024), (unsigned long)(t.tx_bytes / 1024));
    text_ascii(2, y + 50, buf, 1, C_DIM);
}

static bool s_ever_up;

/* Notify overlay pushed by the gnpe.notify command (display only). */
static char s_notify_text[65];
static int s_notify_kind;
static int64_t s_notify_until;
void gnpe_face_notify(int kind, const char *text, int hold_s)
{
    s_notify_kind = kind;
    snprintf(s_notify_text, sizeof(s_notify_text), "%s", text ? text : "");
    s_notify_until = esp_timer_get_time() + (int64_t)hold_s * 1000000;
}
static bool notify_active(void) { return esp_timer_get_time() < s_notify_until; }
/* Dismiss the notify overlay (short BOOT press); the normal status
 * screen comes back immediately. hold_s expiry does the same. */
static void notify_dismiss(void) { s_notify_until = 0; }

/* --- Tunnel-pushed image / animation -------------------------------------
 * Frames are stored decoded in PSRAM (raw wire-order RGB565). One invoke
 * JSON fits the 64KB inbound scratch (PSRAM boards), so a raw frame
 * (25.6KB, ~34KB base64) or an RLE frame arrives in a single command;
 * animation clips are built one frame per gnpe.anim chunk command and
 * then played locally at fps, so playback does not depend on tunnel
 * throughput. Max 90 frames = 2.3MB PSRAM. */
#define EXT_MAX_FRAMES 90
static uint8_t *s_ext_frame;          /* single image, FB_BYTES */
static int64_t s_ext_until;
static uint8_t *s_clip;               /* frames * FB_BYTES */
static int s_clip_frames, s_clip_got, s_clip_fps = 15;
static atomic_int s_clip_playing;     /* loops remaining, -1 = forever */
static atomic_int s_fetch_cancel;     /* set by anim stop / BOOT press */
/* gnpe.stream ring buffer: producer task decodes segment frames into
 * PSRAM slots, face_task displays them at fps. head/tail are total
 * frame counts (slot = count % STREAM_RING_FRAMES); the producer
 * waits while the ring is full, which is also the network
 * backpressure. 120 frames = 4s at 30fps, 3.07MB PSRAM. The
 * ring is deliberately smaller than the compressed prefetch
 * pool behind it: a decoded second costs 768KB of PSRAM, a
 * compressed testsrc2 second about 335KB, so runway seconds
 * are cheaper stored compressed. Total runway is ring (4s) +
 * up to nine prefetched segments, against ring (6s) + five
 * before, for less PSRAM.
 * Refill policy: always-full. The producer never waits for a
 * low-water mark: every frame decoded, every ring-full wait
 * and every segment-slot release immediately retries any
 * unsubmitted prefetch, so a freed block is re-requested for
 * the next unread segment at once and the pool stays full.
 * Playback (re)starts only once the ring is completely full
 * after start/underrun -- resuming at a partial level just
 * spends the runway that was meant to absorb the next stall.
 * Live playlists are the exception: the live edge may never
 * supply a full ring, so they resume at 4s. */
#define STREAM_RING_FRAMES 120
static uint8_t *s_ring;
static atomic_int s_ring_head;        /* frames produced */
static atomic_int s_ring_tail;        /* frames displayed */
static atomic_int s_stream_playing;
static atomic_int s_stream_buffering; /* 1 until ring full / after underrun */
static atomic_int s_stream_live;      /* playlist has no ENDLIST */
static atomic_int s_stream_producer_done; /* no more frames will arrive */
static atomic_int s_stream_underruns; /* BUFFERING drops this stream */
static int64_t s_stream_buffering_since; /* face_task only */
static int s_stream_fps = 30;
static void stream_stop_internal(void)
{
    atomic_store(&s_stream_playing, 0);
    atomic_store(&s_fetch_cancel, 1);
}
static int64_t s_demo_until;
static int s_demo_fps = 30;
static bool decode_frame(const uint8_t *data, size_t len, int encoding, uint8_t *dst)
{
    if (encoding == 0) {
        if (len != FB_BYTES) return false;
        memcpy(dst, data, FB_BYTES);
        return true;
    }
    if (encoding != 1) return false;
    size_t px = 0;
    for (size_t i = 0; i + 2 < len + 1 && i + 3 <= len; i += 3) {
        int count = data[i];
        if (!count || px + count > (size_t)(W * H)) return false;
        for (int k = 0; k < count; k++, px++) {
            dst[px * 2] = data[i + 1];
            dst[px * 2 + 1] = data[i + 2];
        }
    }
    return px == (size_t)(W * H);
}
bool gnpe_face_image(const uint8_t *data, size_t len, int encoding, int hold_s)
{
    if (!s_ext_frame)
        s_ext_frame = heap_caps_malloc(FB_BYTES, MALLOC_CAP_SPIRAM);
    if (!s_ext_frame || !decode_frame(data, len, encoding, s_ext_frame))
        return false;
    atomic_store(&s_clip_playing, 0);
    stream_stop_internal();
    s_demo_until = 0;
    s_ext_until = esp_timer_get_time() + (int64_t)hold_s * 1000000;
    return true;
}
bool gnpe_face_anim_begin(int fps, int frames)
{
    if (frames < 1 || frames > EXT_MAX_FRAMES) return false;
    if (s_clip) { free(s_clip); s_clip = NULL; }
    s_clip = heap_caps_malloc((size_t)frames * FB_BYTES, MALLOC_CAP_SPIRAM);
    if (!s_clip) return false;
    s_clip_frames = frames; s_clip_got = 0;
    s_clip_fps = fps < 1 ? 1 : fps > 60 ? 60 : fps;
    atomic_store(&s_clip_playing, 0);
    return true;
}
bool gnpe_face_anim_chunk(const uint8_t *data, size_t len, int encoding)
{
    if (!s_clip || s_clip_got >= s_clip_frames) return false;
    if (!decode_frame(data, len, encoding, s_clip + (size_t)s_clip_got * FB_BYTES))
        return false;
    s_clip_got++;
    return true;
}
bool gnpe_face_anim_play(int loops)
{
    if (!s_clip || s_clip_got < 1) return false;
    s_clip_frames = s_clip_got;
    stream_stop_internal();
    s_ext_until = 0; s_demo_until = 0;
    atomic_store(&s_clip_playing, loops == 0 ? -1 : loops);
    return true;
}
void gnpe_face_anim_stop(void)
{
    atomic_store(&s_clip_playing, 0);
    atomic_store(&s_stream_playing, 0);
    s_ext_until = 0; s_demo_until = 0;
    atomic_store(&s_fetch_cancel, 1);   /* BOOT press cancels fetch too */
}
bool gnpe_face_anim_demo(int fps, int seconds)
{
    s_demo_fps = fps < 1 ? 1 : fps > 60 ? 60 : fps;
    if (seconds < 1) seconds = 1;
    if (seconds > 120) seconds = 120;
    atomic_store(&s_clip_playing, 0);
    stream_stop_internal();
    s_ext_until = 0;
    s_demo_until = esp_timer_get_time() + (int64_t)seconds * 1000000;
    return true;
}
/* --- gnpe.fetch: clip download over Wi-Fi --------------------------------
 * The tunnel only carries a URL (plus an optional SHA-256); the clip
 * itself is fetched by the dongle over HTTP(S) and decoded into the
 * same PSRAM clip buffer gnpe.anim uses, then played locally. This is
 * the deterministic path for large clips: no base64 through the invoke
 * JSON, nothing transcribed by hand or by a model.
 *
 * Clip file format "GNPC" v1 (all integers little-endian):
 *   header 16B: magic "GNPC", version u8=1, fps u8, frames u16,
 *               width u16=80, height u16=160, reserved u32=0
 *   per frame:  length u32, encoding u8 (0=raw565, 1=rle565), payload
 *
 * Security posture (display only; never approves or executes anything):
 * - Only http:// and https:// URLs, <=512 chars, no userinfo, no
 *   whitespace/control characters, no fragment. The command itself is
 *   only reachable over the authenticated tunnel, and fetching a LAN
 *   address is an intended use (hosting the clip at home), so private
 *   addresses are not blocked; but the fetch sends no credentials,
 *   cookies or token, and the response is parsed strictly as clip
 *   frames with hard caps (frames<=90, fps 1..60, per-frame payload
 *   <=38400B, total download <=3.5MB, 10s read timeout, <=3 redirects,
 *   an https URL may not redirect down to http).
 * - If the caller passes sha256 (64 hex chars) the whole file is
 *   hashed while streaming and playback starts only on a match; use
 *   it whenever the clip is served over plain http.
 * - One fetch at a time; BOOT short press (anim stop) cancels it. */
#define FETCH_URL_MAX 512
#define FETCH_FRAME_MAX 38400
#define FETCH_TOTAL_MAX 3500000
#define FETCH_MAX_REDIRECTS 3
static atomic_int s_fetch_busy;
static char s_fetch_status[64] = "idle";

static void fetch_set_status(const char *s)
{
    snprintf(s_fetch_status, sizeof(s_fetch_status), "%s", s);
}
void gnpe_face_fetch_status(char *out, size_t cap)
{
    if (out && cap) snprintf(out, cap, "%s", s_fetch_status);
}
static bool fetch_url_valid(const char *url, bool *is_https)
{
    if (!url) return false;
    size_t len = strlen(url);
    if (len < 10 || len > FETCH_URL_MAX) return false;
    const char *auth;
    if (strncasecmp(url, "https://", 8) == 0) { *is_https = true; auth = url + 8; }
    else if (strncasecmp(url, "http://", 7) == 0) { *is_https = false; auth = url + 7; }
    else return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)url[i];
        if (c <= 0x20 || c == 0x7f || c == '"' || c == '<' || c == '>' ||
            c == '\\' || c == '#') return false;
    }
    /* Authority: host[:port], no userinfo. */
    const char *end = auth;
    while (*end && *end != '/' && *end != '?') end++;
    if (end == auth) return false;
    const char *colon = NULL;
    for (const char *p = auth; p < end; p++) {
        if (*p == '@') return false;
        if (*p == ':') colon = p;
    }
    if (colon) {
        if (colon == auth || colon + 1 == end) return false;
        long port = 0;
        for (const char *p = colon + 1; p < end; p++) {
            if (*p < '0' || *p > '9') return false;
            port = port * 10 + (*p - '0');
            if (port > 65535) return false;
        }
        if (port < 1) return false;
    }
    return true;
}
static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
/* --- HTTP transport: HTTP/3 first, then HTTP/1.1 -------------------
 * https URLs go over one persistent QUIC/HTTP/3 connection when
 * the host offers it (78/esp-http3, exact version pinned; UDP, so
 * the small stock TCP receive window that caps TCP at window/RTT
 * over WAN does not apply, and per-stream flow-control windows
 * are 256KB). Real-device measurement (2026-12-28) is why there
 * is no HTTP/2 here any more: on the weak-RF link HTTP/2 managed
 * about 200 KB/s and the ring drained, while QUIC on the same
 * link held 300-350 KB/s with the ring full. esp-http3 takes one
 * DER trust anchor per connection, so gnpe_h3.cc tries a short
 * root list; a host chaining elsewhere, without QUIC, or before
 * the wall clock is set (certificate dates) falls back to
 * esp_http_client HTTP/1.1 with keep-alive. HTTP/3 reports real
 * status/Content-Length but does not follow redirects, so a 3xx
 * or a body that fails validation (GNPC magic / #EXTM3U, hard
 * caps, optional SHA-256) is retried once over HTTP/1.1, which
 * reports status and follows <=3 redirects, never https->http.
 * Plain http (LAN hosting) is HTTP/1.1 from the start.
 * gnpe.stream prefetches up to PAR_SLOTS segments concurrently as
 * multiplexed HTTP/3 streams on the one kept connection.
 * No credentials, cookies or token are sent on either transport.
 * One fetch/stream at a time (s_fetch_busy). */
typedef struct {
    bool h3;                          /* transport of the open conn */
    bool h3_disabled;                 /* fell back: stay on HTTP/1.1 */
    gnpe_h3_conn_t *h3conn;
    gnpe_h3_stream_t *h3stream;       /* sequential GET in flight */
    bool open;
    char origin[FETCH_URL_MAX + 1];   /* scheme://host[:port] */
    esp_http_client_handle_t h1;
    bool conn_used;                   /* a GET already ran on it */
    int64_t clen;                     /* -1 if unknown */
} http_conn_t;

/* --- Parallel segment prefetch slots (gnpe.stream over HTTP/3) ------
 * Up to PAR_SLOTS segments are in flight at once on the kept
 * connection, in playlist order. The head slot is decoded into the
 * ring incrementally as its bytes arrive (its buffer is a sliding
 * window, compacted as the decoder consumes), so a head segment of
 * any allowed size streams without being held whole. Later slots
 * buffer their whole body up to PAR_BUF_CAP; a segment that
 * grows past the cap (or past the PSRAM reserve) is discarded
 * and fetched sequentially when its turn
 * comes, so correctness never depends on the cap. Any other
 * prefetch failure (refused stream, dead connection, invalid body)
 * likewise falls back to the sequential path for that segment,
 * which keeps the HTTP/1.1 redirect fallback. Decoding is strictly
 * in slot order, so frames enter the ring in playlist order
 * regardless of arrival order. Ring-full waits pump the session
 * (prefetch keeps filling) unless the head buffer is nearly full,
 * in which case not pumping is the backpressure. */
#define PAR_SLOTS 2
#define PAR_BUF_CAP (640 * 1024)
#define PAR_PSRAM_RESERVE (256 * 1024)
typedef enum {
    SLOT_EMPTY, SLOT_NEED_SEQ, SLOT_DOWNLOADING, SLOT_READY, SLOT_FAILED
} slot_state_t;
typedef struct {
    slot_state_t state;
    char *url;
    long seq;
    uint8_t *buf;                     /* PSRAM, grow on demand */
    size_t len, alloc, consumed, total;
    bool eof, overflow, rst_pending;
    gnpe_h3_stream_t *h3stream;       /* HTTP/3 prefetch stream */
    int64_t last_data_us;
} par_slot_t;
static par_slot_t *s_par_slots;       /* active stream job's slots */
static http_conn_t *s_par_owner;      /* its connection */
/* Stream diagnostics, reset per gnpe.stream. All writers are the
 * producer task (data callbacks run inside its pump), so plain
 * counters are safe. Logged every 2s by stream_stats_log() to
 * split an underrun into: aggregate rx rate below playback rate
 * (network/server), rx idle while slots are READY (backpressure
 * idle -- pool too small), head segment lagging while later
 * slots are READY (priority/head starvation), overflow discards
 * or connection loss (refetch stalls), or pump time dominating
 * (CPU/TLS bound). */
static struct {
    uint32_t rx_bytes;                /* prefetch DATA bytes */
    int64_t last_data_us;
    int pump_calls;
    int64_t pump_us, pump_max_us;
    int submits, submit_fails, overflows, conn_lost;
    int64_t last_log_us;
    uint32_t last_log_rx;
    int ring_min;                     /* since last log */
    /* Snapshot of the last 2s window, for gnpe_face_diag_json(). */
    int last_rx_kbps;
    int snap_ring_min;
    int snap_ready, snap_down, snap_need;
    unsigned snap_buffered_kb;
    int64_t snap_us;                  /* when the snapshot was taken */
} s_stat;
/* Connection is going away: in-flight prefetches die with it and go
 * back to sequential fetch; completed (READY) bodies survive. */
static void par_slots_conn_lost(http_conn_t *c)
{
    if (!s_par_slots || s_par_owner != c) return;
    bool any = false;
    for (int i = 0; i < PAR_SLOTS; i++)
        if (s_par_slots[i].state == SLOT_DOWNLOADING) any = true;
    if (any) {
        s_stat.conn_lost++;
        ESP_LOGW(TAG, "stream conn lost with prefetches in flight "
                 "(total %d)", s_stat.conn_lost);
    }
    for (int i = 0; i < PAR_SLOTS; i++) {
        par_slot_t *sl = &s_par_slots[i];
        if (sl->state != SLOT_DOWNLOADING) continue;
        gnpe_h3_stream_close(sl->h3stream);
        sl->h3stream = NULL;
        free(sl->buf);
        sl->buf = NULL;
        sl->len = sl->alloc = sl->consumed = sl->total = 0;
        sl->eof = sl->overflow = sl->rst_pending = false;
        sl->state = SLOT_NEED_SEQ;
    }
}
static int par_slot_data_cb(int idx, const char *data, size_t len, int flags)
{
    if (!s_par_slots) return 0;
    par_slot_t *sl = &s_par_slots[idx];
    (void)flags;
    if (sl->state != SLOT_DOWNLOADING) return 0;  /* aborted/reset */
    if (!len) return 0;
    sl->last_data_us = esp_timer_get_time();
    s_stat.rx_bytes += (uint32_t)len;
    s_stat.last_data_us = sl->last_data_us;
    sl->total += len;
    if (sl->total > FETCH_TOTAL_MAX ||
        (sl->len - sl->consumed) + len > PAR_BUF_CAP) {
        if (!sl->rst_pending) s_stat.overflows++;
        sl->overflow = true;          /* discard + sequential refetch */
        sl->rst_pending = true;
        return 0;
    }
    if (sl->consumed && (sl->consumed >= 65536 ||
                         sl->len + len > sl->alloc)) {
        /* Same task as the decoder (callbacks run inside its pump),
         * so compacting the consumed prefix here is safe. */
        memmove(sl->buf, sl->buf + sl->consumed, sl->len - sl->consumed);
        sl->len -= sl->consumed;
        sl->consumed = 0;
    }
    if (sl->len + len > sl->alloc) {
        size_t need = sl->len + len;
        /* Grow in 64KB steps, not by doubling: with ten slots a
         * 300KB segment in a 512KB allocation wastes ~200KB of
         * PSRAM per slot that could hold another segment. */
        size_t na = (need + 65535) & ~(size_t)65535;
        if (na > PAR_BUF_CAP + 65536) na = PAR_BUF_CAP + 65536;
        /* Keep a PSRAM reserve for TLS/tunnel/playlist allocations;
         * running into it is just another overflow fallback. */
        if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) <
            PAR_PSRAM_RESERVE + (na - sl->alloc)) {
            if (!sl->rst_pending) s_stat.overflows++;
            sl->overflow = true;
            sl->rst_pending = true;
            return 0;
        }
        uint8_t *nb = heap_caps_realloc(sl->buf, na, MALLOC_CAP_SPIRAM);
        if (!nb) {
            if (!sl->rst_pending) s_stat.overflows++;
            sl->overflow = true;
            sl->rst_pending = true;
            return 0;
        }
        sl->buf = nb;
        sl->alloc = na;
    }
    memcpy(sl->buf + sl->len, data, len);
    sl->len += len;
    return 0;
}
static bool conn_origin(const char *url, char *out, size_t cap)
{
    const char *auth = strstr(url, "://");
    if (!auth) return false;
    auth += 3;
    const char *end = auth;
    while (*end && *end != '/' && *end != '?') end++;
    size_t n = (size_t)(end - url);
    if (n >= cap) return false;
    memcpy(out, url, n);
    out[n] = 0;
    return true;
}
static void conn_reset(http_conn_t *c)
{
    par_slots_conn_lost(c);
    if (c->h1) {
        esp_http_client_close(c->h1);
        esp_http_client_cleanup(c->h1);
        c->h1 = NULL;
    }
    gnpe_h3_stream_close(c->h3stream);
    c->h3stream = NULL;
    gnpe_h3_close(c->h3conn);
    c->h3conn = NULL;
    c->h3 = false;
    c->conn_used = false;
    c->open = false;
    c->clen = -1;
    /* origin and h3_disabled survive: a fallback retry targets the
     * same origin and must not re-probe HTTP/3. */
}
/* HTTP/3 connect for an https origin. Only port 443 (the component
 * sends :authority as the bare hostname) and only once the wall
 * clock is set -- certificate date verification needs it, and the
 * tunnel/phone clock normally lands long before a fetch command.
 * Per-stream window 256KB, up to PAR_SLOTS+2 streams advertised
 * (prefetch slots plus the sequential playlist/segment GET), so
 * the connection window is about 1MB at two slots. */
/* Wall clock for HTTP/3 certificate date verification. Nothing
 * else sets it on this board (the SDK daily-wake SNTP path is not
 * compiled in), so QUIC was never even attempted. One-shot SNTP
 * on first need: sync, log, deinit -- no periodic polling. A
 * failed attempt is retried at most every 10 minutes. */
#define WALL_CLOCK_MIN 1766620800   /* 2025-12-25: clock not set */
static bool ensure_wall_clock(void)
{
    if (time(NULL) >= WALL_CLOCK_MIN) return true;
    static int64_t last_try_us;
    int64_t now_us = esp_timer_get_time();
    if (last_try_us && now_us - last_try_us < 600LL * 1000000)
        return false;
    last_try_us = now_us;
    bool ours = false;
    if (!esp_sntp_enabled()) {
        esp_sntp_config_t cfg =
            ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        if (esp_netif_sntp_init(&cfg) != ESP_OK) return false;
        ours = true;
    }
    esp_err_t err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(5000));
    if (ours) esp_netif_sntp_deinit();   /* one-shot: stop polling */
    if (err != ESP_OK || time(NULL) < WALL_CLOCK_MIN) {
        ESP_LOGW(TAG, "wall clock SNTP sync failed (%s)",
                 esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "wall clock set: %lld via sntp",
             (long long)time(NULL));
    return true;
}
#define H3_RECV_BUF (256 * 1024)
static bool h3_connect(http_conn_t *c, const char *origin)
{
    const char *auth = strstr(origin, "://");
    if (!auth) return false;
    auth += 3;
    char host[FETCH_URL_MAX + 1];
    size_t alen = strlen(auth);
    if (alen >= sizeof(host)) return false;
    memcpy(host, auth, alen + 1);
    char *colon = strrchr(host, ':');
    if (colon) {
        if (strcmp(colon + 1, "443") != 0) return false;
        *colon = 0;
    }
    if (!ensure_wall_clock()) {
        ESP_LOGW(TAG, "http3 skipped: wall clock not set");
        return false;
    }
    c->h3conn = gnpe_h3_connect(host, 443, PAR_SLOTS + 2, H3_RECV_BUF);
    if (!c->h3conn) return false;
    c->h3 = true;
    c->open = true;
    return true;
}
/* Open the sequential GET on the kept HTTP/3 connection and wait
 * for headers. True only on 200; anything else (redirect, error,
 * dead idle connection) returns false with the stream closed so
 * the caller can fall through to HTTP/1.1. */
static bool h3_open_get(http_conn_t *c, const char *url, int *status_out)
{
    const char *auth = strstr(url, "://") + 3;
    const char *path = strchr(auth, '/');
    if (!path) path = "/";
    gnpe_h3_stream_close(c->h3stream);
    c->h3stream = gnpe_h3_open(c->h3conn, path);
    if (!c->h3stream) return false;
    int status = gnpe_h3_status(c->h3stream, 10000);
    H3CK(6, -1, "status=%d clen=%lld", status,
         (long long)gnpe_h3_content_length(c->h3stream));
    if (status != 200) {
        ESP_LOGW(TAG, "http3 status %d, falling back", status);
        gnpe_h3_stream_close(c->h3stream);
        c->h3stream = NULL;
        return false;
    }
    *status_out = status;
    c->clen = gnpe_h3_content_length(c->h3stream);
    return true;
}
/* Open a GET for url on conn, reusing the kept connection when the
 * origin matches. https tries HTTP/3 first unless disabled (or the
 * connect fails, which falls back to HTTP/1.1 here; a body-level
 * failure is the caller's cue to retry with h3_disabled set).
 * *reused_out: an existing connection was reused, so a failure
 * before any body byte may just be a server-closed idle connection
 * and is worth one fresh retry. */
static bool conn_open(http_conn_t *c, const char *url, bool is_https,
                      int *status_out, bool *reused_out)
{
    char origin[FETCH_URL_MAX + 1];
    *status_out = 0;
    *reused_out = false;
    c->clen = -1;
    if (!conn_origin(url, origin, sizeof(origin))) return false;
    if (c->open && strcmp(c->origin, origin) != 0) {
        conn_reset(c);
        c->h3_disabled = false;       /* new origin: probe again */
    }
    snprintf(c->origin, sizeof(c->origin), "%s", origin);
    if (is_https && !c->h3_disabled) {
        if (!c->open && !h3_connect(c, origin)) {
            ESP_LOGW(TAG, "http3 connect failed, HTTP/1.1 fallback");
            c->h3_disabled = true;
        }
        if (c->open && c->h3) {
            *reused_out = c->conn_used;
            if (h3_open_get(c, url, status_out)) {
                c->conn_used = true;  /* connection has carried a GET */
                return true;
            }
            /* Dead idle QUIC connection or redirect: one fresh
             * HTTP/3 try, then HTTP/1.1. */
            bool was_used = c->conn_used;
            conn_reset(c);
            if (was_used && h3_connect(c, origin) &&
                h3_open_get(c, url, status_out)) {
                c->conn_used = true;
                return true;
            }
            conn_reset(c);
            c->h3_disabled = true;    /* fall through to HTTP/1.1 */
        }
    }
    if (c->open && c->h3) conn_reset(c);
    if (!c->h1) {
        esp_http_client_config_t cfg = {
            .url = url,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .timeout_ms = 10000,
            .buffer_size = 4096,
            .buffer_size_tx = 512,
            .disable_auto_redirect = true,
        };
        c->h1 = esp_http_client_init(&cfg);
        if (!c->h1) return false;
    } else {
        *reused_out = true;
        if (esp_http_client_set_url(c->h1, url) != ESP_OK) {
            conn_reset(c);
            return false;
        }
    }
    esp_err_t err = ESP_FAIL;
    for (int redir = 0;; redir++) {
        err = esp_http_client_open(c->h1, 0);
        if (err != ESP_OK) break;
        esp_http_client_fetch_headers(c->h1);
        *status_out = esp_http_client_get_status_code(c->h1);
        bool redirect = *status_out == 301 || *status_out == 302 ||
                        *status_out == 303 || *status_out == 307 ||
                        *status_out == 308;
        if (!redirect || redir == FETCH_MAX_REDIRECTS) break;
        err = esp_http_client_set_redirection(c->h1);
        esp_http_client_close(c->h1); /* redirect: new connection */
        if (err != ESP_OK) break;
        if (is_https) {               /* never downgrade https -> http */
            char now[16];
            if (esp_http_client_get_url(c->h1, now, sizeof(now)) != ESP_OK ||
                strncasecmp(now, "https://", 8) != 0) {
                err = ESP_FAIL;
                break;
            }
        }
        char cur[FETCH_URL_MAX + 1];
        if (esp_http_client_get_url(c->h1, cur, sizeof(cur)) == ESP_OK)
            conn_origin(cur, c->origin, sizeof(c->origin));
    }
    if (err != ESP_OK) {
        conn_reset(c);
        return false;
    }
    c->open = true;
    c->clen = esp_http_client_get_content_length(c->h1);
    return true;
}
/* Read up to len body bytes: >0 bytes, 0 = end of body, -1 = error
 * or 10s without data or cancelled. */
static int conn_read(http_conn_t *c, uint8_t *buf, size_t len)
{
    if (c->h3) {
        /* The component's event-loop task receives in background;
         * poll with cancel checks, 10s without data is an error. */
        int64_t deadline = esp_timer_get_time() + 10000000;
        for (;;) {
            if (atomic_load(&s_fetch_cancel)) return -1;
            int n = gnpe_h3_try_read(c->h3stream, buf, len);
            if (n > 0) return n;
            if (n == -1) return 0;    /* end of body */
            if (n == -2) return -1;
            if (esp_timer_get_time() > deadline) return -1;
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    return esp_http_client_read(c->h1, (char *)buf, (int)len);
}
/* After the expected body was read: true iff the body ended exactly
 * there (Content-Length matched when known; otherwise the stream
 * ended with no trailing bytes, draining to end-of-body so the
 * connection stays reusable). */
static bool conn_body_exact(http_conn_t *c, size_t total)
{
    if (c->h3 && c->clen >= 0) {
        if ((int64_t)total != c->clen) return false;
        uint8_t scratch[64];
        return conn_read(c, scratch, sizeof(scratch)) == 0;
    }
    if (!c->h3)
        return c->clen >= 0 && (int64_t)total == c->clen;
    uint8_t scratch[512];
    size_t extra = 0;
    for (;;) {
        int n = conn_read(c, scratch, sizeof(scratch));
        if (n < 0) return false;
        if (n == 0) return extra == 0;
        extra += (size_t)n;
        if (extra > FETCH_TOTAL_MAX) return false;
    }
}
/* Body consumed exactly: keep the connection for the next request.
 * Anything else resets it. */
static void conn_done(http_conn_t *c, bool exact)
{
    if (!exact) conn_reset(c);
}

typedef struct {
    http_conn_t *conn;
    psa_hash_operation_t hash;
    bool hashing;
    size_t total;
    size_t cap;                       /* hard download cap for this body */
} fetch_reader_t;
/* Read exactly len bytes, hashing and counting as they pass. */
static bool fetch_read(fetch_reader_t *r, uint8_t *buf, size_t len)
{
    size_t have = 0;
    while (have < len) {
        if (atomic_load(&s_fetch_cancel)) return false;
        int n = conn_read(r->conn, buf + have, len - have);
        if (n < 0) return false;
        if (n == 0) return false;     /* EOF before len bytes */
        if (r->hashing &&
            psa_hash_update(&r->hash, buf + have, (size_t)n) != PSA_SUCCESS)
            return false;
        r->total += (size_t)n;
        if (r->total > r->cap) return false;
        have += (size_t)n;
    }
    return true;
}
typedef struct {
    char url[FETCH_URL_MAX + 1];
    uint8_t sha256[32];
    bool have_sha256;
    bool is_https;
    int loops;
    int fps_override;
} fetch_job_t;

static void fetch_fail(fetch_job_t *job, const char *why)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "error: %s", why);
    fetch_set_status(buf);
    ESP_LOGW(TAG, "gnpe.fetch %s", buf);
    gnpe_face_notify(2, "FETCH ERR", 15);
    free(job);
    atomic_store(&s_fetch_busy, 0);
}
/* One download attempt. On failure *was_h3 says the body failed
 * validation over HTTP/3 (redirect page, HTTP/1.1-only server):
 * the caller retries once over HTTP/1.1. A SHA-256 mismatch of a
 * valid clip is not retried. */
static bool fetch_attempt(fetch_job_t *job, http_conn_t *conn,
                          char *why, size_t whycap, bool *was_h3)
{
    *was_h3 = false;
    int status = 0;
    bool reused = false;
    if (!conn_open(conn, job->url, job->is_https, &status, &reused) ||
        status != 200) {
        *was_h3 = conn->h3;
        snprintf(why, whycap, "http %d", status);
        conn_reset(conn);
        return false;
    }
    if (conn->clen > FETCH_TOTAL_MAX) {
        snprintf(why, whycap, "too large");
        conn_reset(conn);
        return false;
    }
    fetch_reader_t r = {.conn = conn, .hashing = job->have_sha256,
                        .total = 0, .cap = FETCH_TOTAL_MAX};
    if (r.hashing && (psa_crypto_init() != PSA_SUCCESS ||
                      psa_hash_setup(&r.hash, PSA_ALG_SHA_256) != PSA_SUCCESS)) {
        snprintf(why, whycap, "hash init");
        conn_reset(conn);
        return false;
    }
    uint8_t header[16];
    bool header_ok = fetch_read(&r, header, sizeof(header)) &&
                     memcmp(header, "GNPC", 4) == 0 && header[4] == 1;
    int fps = header_ok ? header[5] : 0;
    int frames = header_ok ? header[6] | (header[7] << 8) : 0;
    int width = header_ok ? header[8] | (header[9] << 8) : 0;
    int height = header_ok ? header[10] | (header[11] << 8) : 0;
    header_ok = header_ok && fps >= 1 && fps <= 60 && frames >= 1 &&
                frames <= EXT_MAX_FRAMES && width == W && height == H;
    if (!header_ok) {
        *was_h3 = conn->h3;
        snprintf(why, whycap, "%s",
                 atomic_load(&s_fetch_cancel) ? "cancelled" : "bad clip");
        if (r.hashing) psa_hash_abort(&r.hash);
        conn_reset(conn);
        return false;
    }
    bool ok = true;
    atomic_store(&s_clip_playing, 0);
    s_demo_until = 0; s_ext_until = 0;
    if (s_clip) { free(s_clip); s_clip = NULL; }
    s_clip = heap_caps_malloc((size_t)frames * FB_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t *payload = heap_caps_malloc(FETCH_FRAME_MAX, MALLOC_CAP_SPIRAM);
    ok = s_clip && payload;
    if (ok) {
        s_clip_frames = frames;
        s_clip_got = 0;
        s_clip_fps = job->fps_override > 0 ? job->fps_override : fps;
    }
    for (int i = 0; ok && i < frames; i++) {
        uint8_t fh[5];
        ok = fetch_read(&r, fh, sizeof(fh));
        uint32_t len = ok ? (uint32_t)fh[0] | ((uint32_t)fh[1] << 8) |
                            ((uint32_t)fh[2] << 16) | ((uint32_t)fh[3] << 24) : 0;
        int encoding = ok ? fh[4] : -1;
        ok = ok && len >= 1 && len <= FETCH_FRAME_MAX &&
             (encoding == 0 || encoding == 1) &&
             fetch_read(&r, payload, len) &&
             decode_frame(payload, len, encoding,
                          s_clip + (size_t)i * FB_BYTES);
        if (ok) s_clip_got = i + 1;
    }
    bool exact = ok && conn_body_exact(conn, r.total);
    if (ok && !exact) ok = false;     /* trailing or missing bytes */
    if (ok && r.hashing) {
        uint8_t digest[32];
        size_t got = 0;
        ok = psa_hash_finish(&r.hash, digest, sizeof(digest), &got) ==
                 PSA_SUCCESS &&
             got == 32 && memcmp(digest, job->sha256, 32) == 0;
        if (!ok) snprintf(why, whycap, "sha256 mismatch");
    } else if (r.hashing) {
        psa_hash_abort(&r.hash);
    }
    free(payload);
    conn_done(conn, exact);
    if (!ok) {
        s_clip_got = 0;
        atomic_store(&s_clip_playing, 0);
        if (!why[0])
            snprintf(why, whycap, "%s",
                     atomic_load(&s_fetch_cancel) ? "cancelled" : "bad clip");
        return false;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "done: %d frames %dfps %uB%s", frames,
             s_clip_fps, (unsigned)r.total, conn->h3 ? " h3" : "");
    fetch_set_status(buf);
    ESP_LOGI(TAG, "gnpe.fetch %s", buf);
    notify_dismiss();
    atomic_store(&s_clip_playing, job->loops == 0 ? -1 : job->loops);
    return true;
}
static void fetch_task(void *arg)
{
    fetch_job_t *job = arg;
    http_conn_t conn = {0};
    char why[40] = "";
    for (int attempt = 0; attempt < 2; attempt++) {
        bool was_h3 = false;
        why[0] = 0;
        if (fetch_attempt(job, &conn, why, sizeof(why), &was_h3)) {
            conn_reset(&conn);
            free(job);
            atomic_store(&s_fetch_busy, 0);
            vTaskDelete(NULL);
            return;
        }
        if (!was_h3 || conn.h3_disabled ||
            atomic_load(&s_fetch_cancel))
            break;
        ESP_LOGW(TAG, "gnpe.fetch h3 body invalid, HTTP/1.1 retry");
        conn.h3_disabled = true;
    }
    conn_reset(&conn);
    fetch_fail(job, why[0] ? why : "bad clip");
    vTaskDelete(NULL);
}
/* Start an asynchronous clip fetch. sha256_hex may be NULL; loops 0 =
 * forever; fps_override 0 = use the clip header. False if the URL or
 * hash is invalid, or a fetch is already running. */
bool gnpe_face_fetch(const char *url, const char *sha256_hex, int loops,
                     int fps_override)
{
    bool is_https = false;
    if (!fetch_url_valid(url, &is_https)) return false;
    if (loops < 0 || loops > 1000) return false;
    if (fps_override < 0 || fps_override > 60) return false;
    fetch_job_t *job = calloc(1, sizeof(*job));
    if (!job) return false;
    snprintf(job->url, sizeof(job->url), "%s", url);
    job->is_https = is_https;
    job->loops = loops;
    job->fps_override = fps_override;
    if (sha256_hex && sha256_hex[0]) {
        if (strlen(sha256_hex) != 64) { free(job); return false; }
        for (int i = 0; i < 32; i++) {
            int hi = hex_val(sha256_hex[i * 2]);
            int lo = hex_val(sha256_hex[i * 2 + 1]);
            if (hi < 0 || lo < 0) { free(job); return false; }
            job->sha256[i] = (uint8_t)(hi * 16 + lo);
        }
        job->have_sha256 = true;
    }
    int expected = 0;
    if (!atomic_compare_exchange_strong(&s_fetch_busy, &expected, 1)) {
        free(job);
        return false;
    }
    atomic_store(&s_fetch_cancel, 0);
    fetch_set_status("fetching");
    gnpe_face_notify(1, "FETCHING", 30);
    if (xTaskCreate(fetch_task, "gnpe_fetch", 12288, job, 3, NULL) != pdPASS) {
        atomic_store(&s_fetch_busy, 0);
        fetch_set_status("error: no task");
        free(job);
        return false;
    }
    return true;
}

/* --- gnpe.stream: HLS-like segmented streaming ---------------------------
 * The tunnel carries only a playlist URL. The playlist is a small
 * m3u8 subset (#EXTM3U, #EXT-X-MEDIA-SEQUENCE, #EXTINF,
 * #EXT-X-ENDLIST); every non-tag line is a GNPC segment (same format
 * as gnpe.fetch, <=90 frames), given as an absolute http/https URL or
 * a path relative to the playlist. Segments download in order into
 * the PSRAM ring buffer and play while later segments prefetch, so a
 * stream is not capped at one 90-frame clip and the server can be
 * plain static hosting (ffmpeg writes segments + playlist, a dumb
 * HTTP server / object store serves them; the dongle pulls).
 *
 * VOD (ENDLIST present) plays loops times (0 = forever). Live (no
 * ENDLIST) starts near the live edge, reloads the playlist and plays
 * segments with a media sequence it has not seen yet, until stopped
 * or an ENDLIST appears. BOOT short press / action=stop ends it.
 * Over https, up to PAR_SLOTS segments prefetch concurrently as
 * multiplexed HTTP/3 streams on the one kept connection (see the
 * prefetch slot comment above), including across a VOD loop
 * boundary; plain http stays sequential HTTP/1.1 keep-alive.
 *
 * Security posture matches gnpe.fetch: same URL validation for the
 * playlist and every resolved segment, no credentials sent, <=3
 * redirects, no https->http downgrade, hard caps (playlist <=64KB,
 * <=512 segments per playlist, per segment <=3.5MB / <=90 frames,
 * 10s read timeout). There is no per-segment hash: live segments
 * change by design, so use https (or a trusted LAN) for integrity.
 * One fetch/stream at a time (shares s_fetch_busy with gnpe.fetch).
 * Display only; never approves or executes anything. */
#define STREAM_PLAYLIST_MAX 65536
#define STREAM_MAX_SEGMENTS 512
static char s_stream_status[80] = "idle";
static void stream_set_status(const char *s)
{
    snprintf(s_stream_status, sizeof(s_stream_status), "%s", s);
}
void gnpe_face_stream_status(char *out, size_t cap)
{
    if (out && cap) snprintf(out, cap, "%s", s_stream_status);
}

/* Diagnostics snapshot for the tunnel. The result envelope only
 * forwards ok/payload/error (noise_control.cpp wrap_result_json),
 * so callers put this string in payload_json; a plain "status"
 * field on the result is silently dropped. Counters are written by
 * the stream producer task; aligned 32-bit reads here can at worst
 * show a value one update stale, which is fine for diagnostics. */
void gnpe_face_diag_json(char *out, size_t cap)
{
    if (!out || !cap) return;
    snprintf(out, cap, "{\"status\":\"%s\"}", s_stream_status);
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    int64_t now = esp_timer_get_time();
    cJSON_AddStringToObject(root, "status", s_stream_status);
    cJSON_AddStringToObject(root, "fetch_status", s_fetch_status);
    cJSON_AddBoolToObject(root, "playing",
                          atomic_load(&s_stream_playing) != 0);
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddBoolToObject(root, "wifi_connected", true);
        cJSON_AddStringToObject(root, "ssid", (const char *)ap.ssid);
        cJSON_AddNumberToObject(root, "channel", ap.primary);
        cJSON_AddNumberToObject(root, "rssi_dbm", ap.rssi);
    } else {
        cJSON_AddBoolToObject(root, "wifi_connected", false);
    }
    cJSON_AddNumberToObject(root, "rx_kbps", s_stat.last_rx_kbps);
    cJSON_AddNumberToObject(root, "rx_bytes_total", s_stat.rx_bytes);
    cJSON_AddNumberToObject(root, "rx_idle_ms",
        s_stat.last_data_us ? (double)((now - s_stat.last_data_us) / 1000)
                            : -1);
    cJSON_AddNumberToObject(root, "ring_frames",
        atomic_load(&s_ring_head) - atomic_load(&s_ring_tail));
    cJSON_AddNumberToObject(root, "ring_capacity", STREAM_RING_FRAMES);
    cJSON_AddNumberToObject(root, "ring_min_recent", s_stat.snap_ring_min);
    cJSON_AddNumberToObject(root, "underruns",
                            atomic_load(&s_stream_underruns));
    cJSON_AddNumberToObject(root, "slots_ready", s_stat.snap_ready);
    cJSON_AddNumberToObject(root, "slots_downloading", s_stat.snap_down);
    cJSON_AddNumberToObject(root, "slots_need_seq", s_stat.snap_need);
    cJSON_AddNumberToObject(root, "buffered_kb", s_stat.snap_buffered_kb);
    cJSON_AddNumberToObject(root, "overflows", s_stat.overflows);
    cJSON_AddNumberToObject(root, "conn_lost", s_stat.conn_lost);
    cJSON_AddNumberToObject(root, "submits", s_stat.submits);
    cJSON_AddNumberToObject(root, "submit_fails", s_stat.submit_fails);
    cJSON_AddNumberToObject(root, "diag_age_ms",
        s_stat.snap_us ? (double)((now - s_stat.snap_us) / 1000) : -1);
    cJSON_AddNumberToObject(root, "heap_free_kb",
        (double)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    cJSON_AddNumberToObject(root, "heap_min_kb",
        (double)(esp_get_minimum_free_heap_size() / 1024));
    cJSON_AddNumberToObject(root, "psram_free_kb",
        (double)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    cJSON_AddNumberToObject(root, "psram_largest_kb",
        (double)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) /
                 1024));
    /* TEMP internal-RAM diagnostics (2027-01-01 fast_gcm PSRAM
     * table measurement): heap_free_kb alone hid whether the
     * largest contiguous / DMA-capable block or the lwIP pools
     * ran out first during QUIC streaming (Socket send failed
     * 12 / PSA -132). All sizes in KB. */
    cJSON_AddNumberToObject(root, "int_largest_kb",
        (double)(heap_caps_get_largest_free_block(
                     MALLOC_CAP_INTERNAL) / 1024));
    cJSON_AddNumberToObject(root, "int_min_kb",
        (double)(heap_caps_get_minimum_free_size(
                     MALLOC_CAP_INTERNAL) / 1024));
    cJSON_AddNumberToObject(root, "dma_free_kb",
        (double)(heap_caps_get_free_size(MALLOC_CAP_DMA) / 1024));
    cJSON_AddNumberToObject(root, "dma_largest_kb",
        (double)(heap_caps_get_largest_free_block(MALLOC_CAP_DMA) /
                 1024));
#if CONFIG_LWIP_STATS
    /* No lwip_stats.mem here: ESP lwIP uses libc malloc, so
     * MEM_STATS is off; ip/link memerr+drop are the pool
     * exhaustion signals available. */
    cJSON_AddNumberToObject(root, "lwip_ip_memerr",
                            lwip_stats.ip.memerr);
    cJSON_AddNumberToObject(root, "lwip_ip_drop",
                            lwip_stats.ip.drop);
    cJSON_AddNumberToObject(root, "lwip_link_memerr",
                            lwip_stats.link.memerr);
    cJSON_AddNumberToObject(root, "lwip_link_drop",
                            lwip_stats.link.drop);
    cJSON_AddNumberToObject(root, "lwip_udp_memerr",
                            lwip_stats.udp.memerr);
    cJSON_AddNumberToObject(root, "lwip_udp_drop",
                            lwip_stats.udp.drop);
    cJSON_AddNumberToObject(root, "lwip_udp_err",
                            lwip_stats.udp.err);
#endif
#if CONFIG_HOMEHUB_FAST_GCM
    {
        int g8_count = 0, g8_psram = 0;
        gnpe_fastgcm_table_info(&g8_count, &g8_psram);
        cJSON_AddNumberToObject(root, "g8_tables", g8_count);
        cJSON_AddBoolToObject(root, "g8_psram", g8_psram != 0);
    }
#endif
    cJSON_AddNumberToObject(root, "uptime_s",
                            (double)(now / 1000000));
#if CONFIG_HOMEHUB_FAST_GCM
    /* TEMP profile (see top of file): "gcm":{"mode":2,
     * "fast":[[calls,bytes,us] x4 classes], "idf":[[...] x4]}.
     * 32-bit counters; reset with serial >gcm_prof_reset. */
    {
        unsigned prof[2][4][3];
        gnpe_fastgcm_profile(prof);
        cJSON *gcm = cJSON_AddObjectToObject(root, "gcm");
        if (gcm) {
            cJSON_AddNumberToObject(gcm, "mode",
                                    (int)fast_gcm_get_mode());
            static const char *const route_name[2] = {"fast", "idf"};
            for (int r = 0; r < 2; r++) {
                cJSON *route = cJSON_AddArrayToObject(gcm,
                                                      route_name[r]);
                if (!route) continue;
                for (int c = 0; c < 4; c++) {
                    cJSON *cls = cJSON_CreateArray();
                    if (!cls) continue;
                    for (int k = 0; k < 3; k++)
                        cJSON_AddItemToArray(cls,
                            cJSON_CreateNumber((double)prof[r][c][k]));
                    cJSON_AddItemToArray(route, cls);
                }
            }
        }
    }
#endif
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json) {
        snprintf(out, cap, "%s", json);
        cJSON_free(json);
    }
}
void gnpe_face_stream_stop(void) { stream_stop_internal(); }
bool gnpe_face_stream_playing(void)
{
    return atomic_load(&s_stream_playing) != 0
        || atomic_load(&s_fetch_busy) != 0;
}
/* Why the last gnpe_face_stream() refused to start, as a short
 * code for the serial console's error answer. */
static const char *s_stream_start_error = "invalid_url";
const char *gnpe_face_stream_start_error(void)
{
    return s_stream_start_error;
}

typedef struct {
    char url[FETCH_URL_MAX + 1];
    bool is_https;
    int loops;                        /* VOD loops, 0 = forever */
    int fps_override;
    int segments_done;
    long frames_done;
    http_conn_t conn;                 /* kept open between segments */
    par_slot_t slots[PAR_SLOTS];   /* ordered prefetch queue */
    int par_head, par_pending;
    bool par_disabled;                /* repeated empty prefetches */
    bool par_submit_blocked;          /* submit failed; retry next head */
    int par_fail_streak;
    int par_peak;                     /* max concurrent streams seen */
} stream_job_t;

/* Periodic diagnostics (see s_stat). One line every 2s while a
 * stream runs, from wherever the producer happens to be waiting,
 * so the log keeps flowing even when decode is blocked. */
static void stream_stats_log(stream_job_t *job)
{
    int64_t now = esp_timer_get_time();
    int ring = atomic_load(&s_ring_head) - atomic_load(&s_ring_tail);
    if (ring < s_stat.ring_min) s_stat.ring_min = ring;
    if (now - s_stat.last_log_us < 2000000) return;
    int64_t dt = now - s_stat.last_log_us;
    uint32_t rx = s_stat.rx_bytes - s_stat.last_log_rx;
    int ready = 0, down = 0, need = 0;
    size_t buffered = 0;
    for (int k = 0; k < job->par_pending; k++) {
        par_slot_t *sl = &job->slots[(job->par_head + k) % PAR_SLOTS];
        if (sl->state == SLOT_READY) ready++;
        else if (sl->state == SLOT_DOWNLOADING) down++;
        else if (sl->state == SLOT_NEED_SEQ) need++;
        buffered += sl->len - sl->consumed;
    }
    par_slot_t *head = job->par_pending
                           ? &job->slots[job->par_head] : NULL;
    wifi_ap_record_t ap;
    int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
    ESP_LOGI(TAG, "stream stat: ring %d/%d min%d head %ld st%d "
             "%u/%uB slots rdy%d dl%d need%d buf %uK rx %uKB/s "
             "idle %lldms pump %d avg%lldus max%lldus sub %d/%d "
             "ovf %d lost %d und %d rssi %d heap %uK psram %uK/%uK",
             ring, STREAM_RING_FRAMES, s_stat.ring_min,
             head ? head->seq : -1L, head ? (int)head->state : -1,
             head ? (unsigned)(head->len - head->consumed) : 0,
             head ? (unsigned)head->total : 0,
             ready, down, need, (unsigned)(buffered / 1024),
             (unsigned)(dt > 0 ? (uint64_t)rx * 1000000 / dt / 1024 : 0),
             (long long)(s_stat.last_data_us
                             ? (now - s_stat.last_data_us) / 1000 : -1),
             s_stat.pump_calls,
             (long long)(s_stat.pump_calls
                             ? s_stat.pump_us / s_stat.pump_calls : 0),
             (long long)s_stat.pump_max_us,
             s_stat.submits, s_stat.submit_fails, s_stat.overflows,
             s_stat.conn_lost, atomic_load(&s_stream_underruns), rssi,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) /
                        1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) /
                        1024),
             (unsigned)(heap_caps_get_largest_free_block(
                            MALLOC_CAP_SPIRAM) / 1024));
    s_stat.last_rx_kbps =
        (int)(dt > 0 ? (uint64_t)rx * 1000000 / dt / 1024 : 0);
    s_stat.snap_ring_min = s_stat.ring_min;
    s_stat.snap_ready = ready;
    s_stat.snap_down = down;
    s_stat.snap_need = need;
    s_stat.snap_buffered_kb = (unsigned)(buffered / 1024);
    s_stat.snap_us = now;
    s_stat.last_log_us = now;
    s_stat.last_log_rx = s_stat.rx_bytes;
    s_stat.ring_min = ring;
    s_stat.pump_calls = 0;
    s_stat.pump_us = s_stat.pump_max_us = 0;
}

typedef struct {
    char **segs;                      /* resolved segment URLs */
    int count;
    long seq0;                        /* media sequence of segs[0] */
    bool endlist;
} playlist_t;

static void playlist_free(playlist_t *pl)
{
    if (!pl) return;
    for (int i = 0; i < pl->count; i++) free(pl->segs[i]);
    free(pl->segs);
    memset(pl, 0, sizeof(*pl));
}
/* Drain each prefetch slot's HTTP/3 stream into its buffer.
 * QUIC receives on the component's event-loop task; this just
 * moves arrived bytes through the same accounting/caps as the
 * sequential path. The chunk buffer is static (the producer task
 * is the only caller, one fetch/stream at a time) instead of
 * 8 KB of the 16 KB stream-task stack. */
static void par_pump(stream_job_t *job)
{
    http_conn_t *c = &job->conn;
    if (!c->open || !c->h3) return;
    static uint8_t chunk[8192];
    int64_t pump_t0 = esp_timer_get_time();
    H3CK(9, -1, "");
    for (int i = 0; i < PAR_SLOTS; i++) {
        par_slot_t *sl = &job->slots[i];
        if (sl->state != SLOT_DOWNLOADING || !sl->h3stream) continue;
        for (;;) {
            int n = gnpe_h3_try_read(sl->h3stream, chunk, sizeof(chunk));
            if (n > 0) {
                H3CK(10, -1, "n=%d slot=%d", n, i);
                par_slot_data_cb(i, (const char *)chunk, (size_t)n, 0);
                if (sl->rst_pending) break;
                continue;
            }
            if (n == -1) sl->eof = true;
            if (n == -2) sl->state = SLOT_FAILED;
            break;
        }
        if (sl->rst_pending) {
            ESP_LOGW(TAG, "stream prefetch seg %ld discarded (%s), "
                     "sequential refetch", sl->seq,
                     sl->total > PAR_BUF_CAP ? "over buffer cap"
                                             : "no PSRAM headroom");
            gnpe_h3_stream_close(sl->h3stream);
            sl->h3stream = NULL;
            free(sl->buf);
            sl->buf = NULL;
            sl->len = sl->alloc = sl->consumed = 0;
            sl->rst_pending = false;
            sl->state = SLOT_FAILED;
        }
        if (sl->state == SLOT_DOWNLOADING && sl->eof) {
            sl->state = SLOT_READY;
            H3CK(11, -1, "slot=%d bytes=%u", i, (unsigned)sl->total);
        }
    }
    int64_t pump_dt = esp_timer_get_time() - pump_t0;
    s_stat.pump_calls++;
    s_stat.pump_us += pump_dt;
    if (pump_dt > s_stat.pump_max_us) s_stat.pump_max_us = pump_dt;
    stream_stats_log(job);
}
/* Ring-full wait: keep prefetching while there is buffer room, but
 * never pump when the head slot's buffer is nearly full and frames
 * from it are already in the ring -- an overflow there could not be
 * repaired by refetch. Not pumping is the backpressure; the server
 * is held by the flow-control windows. */
static void par_pump_gated(stream_job_t *job)
{
    par_slot_t *head = &job->slots[job->par_head];
    if (head->state == SLOT_DOWNLOADING &&
        (head->len - head->consumed) > PAR_BUF_CAP - 131072)
        return;
    for (int i = 0; i < PAR_SLOTS; i++) {
        par_slot_t *sl = &job->slots[i];
        if (sl->state == SLOT_DOWNLOADING &&
            (sl->len - sl->consumed) < PAR_BUF_CAP - 131072) {
            par_pump(job);
            return;
        }
    }
}
static int par_active_count(stream_job_t *job)
{
    int n = 0;
    for (int k = 0; k < job->par_pending; k++) {
        slot_state_t st =
            job->slots[(job->par_head + k) % PAR_SLOTS].state;
        if (st == SLOT_DOWNLOADING || st == SLOT_READY) n++;
    }
    return n;
}
/* Make sure an HTTP/3 connection to the head segment's origin is
 * up so prefetches can submit. Mirrors conn_open's probing: a
 * failed connect disables HTTP/3 and the sequential path uses
 * HTTP/1.1. */
static void par_ensure_conn(stream_job_t *job, const char *head_url)
{
    http_conn_t *c = &job->conn;
    bool is_https = false;
    if (job->par_disabled || c->h3_disabled) return;
    if (!fetch_url_valid(head_url, &is_https) || !is_https) return;
    char origin[FETCH_URL_MAX + 1];
    if (!conn_origin(head_url, origin, sizeof(origin))) return;
    if (c->open && strcmp(c->origin, origin) == 0) return;
    if (c->open) conn_reset(c);       /* origin change */
    snprintf(c->origin, sizeof(c->origin), "%s", origin);
    if (!h3_connect(c, origin)) {
        ESP_LOGW(TAG, "http3 connect failed, HTTP/1.1 fallback");
        c->h3_disabled = true;
    }
}
/* Submit prefetches for queued slots, in order, up to the slot
 * count. Lookahead stops at
 * the first segment that is not https on the connection's origin
 * (it and everything behind it fetch sequentially / later), so a
 * mixed-origin playlist never strands prefetches on a connection
 * that is about to switch. */
static void par_submit(stream_job_t *job)
{
    http_conn_t *c = &job->conn;
    if (job->par_disabled || job->par_submit_blocked) return;
    if (c->open && c->h3) {
        int active = 0;
        for (int i = 0; i < PAR_SLOTS; i++)
            if (job->slots[i].state == SLOT_DOWNLOADING) active++;
        for (int k = 0; k < job->par_pending; k++) {
            int idx = (job->par_head + k) % PAR_SLOTS;
            par_slot_t *sl = &job->slots[idx];
            if (sl->state != SLOT_NEED_SEQ) continue;
            if (active >= PAR_SLOTS) break;
            bool is_https = false;
            char origin[FETCH_URL_MAX + 1];
            if (!fetch_url_valid(sl->url, &is_https) || !is_https ||
                !conn_origin(sl->url, origin, sizeof(origin)) ||
                strcmp(origin, c->origin) != 0)
                break;                /* stop lookahead here */
            const char *auth = strstr(sl->url, "://") + 3;
            const char *path = strchr(auth, '/');
            if (!path) path = "/";
            H3CK(8, -1, "slots=%d active=%d", PAR_SLOTS, active);
            sl->h3stream = gnpe_h3_open(c->h3conn, path);
            if (!sl->h3stream) {
                s_stat.submit_fails++;
                job->par_submit_blocked = true;
                break;
            }
            s_stat.submits++;
            sl->eof = sl->overflow = sl->rst_pending = false;
            sl->last_data_us = esp_timer_get_time();
            sl->state = SLOT_DOWNLOADING;
            active++;
            if (active > job->par_peak) {
                job->par_peak = active;
                ESP_LOGI(TAG, "stream http3 parallel: %d streams", active);
            }
        }
        if (active > 0) par_pump(job);
        return;
    }
}
/* Always-full refill, called from the decode loops for every
 * frame: drain the prefetch streams so later slots keep
 * receiving even while a ready head segment is being decoded
 * into ring space, and immediately retry any
 * prefetch submission that was blocked or concurrency-limited
 * earlier -- no low-water gate, a freed block is re-requested
 * for the next unread segment at once. The scheduler tops the
 * queue itself up to PAR_SLOTS segments; this only makes
 * sure everything queued is actually in flight. */
static void stream_refill(stream_job_t *job)
{
    /* Throttle: burst-decoding a ready head calls this per frame;
     * one drain per 2ms is far faster than the network round
     * trip. */
    static int64_t last_us;
    int64_t now = esp_timer_get_time();
    if (now - last_us < 2000) return;
    last_us = now;
    job->par_submit_blocked = false;
    par_submit(job);
    par_pump_gated(job);
    stream_stats_log(job);
}
/* Resolve a playlist segment line against the playlist URL. Supports
 * absolute http/https, absolute path (/x) and relative path (x, ../
 * is not normalised; static hosting layouts do not need it). Query
 * strings pass through, so a signed segment URL can be listed as-is;
 * note a signed playlist URL does not sign its relative segments. */
static bool stream_resolve_url(const char *base, const char *ref,
                               char *out, size_t cap)
{
    if (strncasecmp(ref, "http://", 7) == 0 ||
        strncasecmp(ref, "https://", 8) == 0)
        return snprintf(out, cap, "%s", ref) < (int)cap;
    const char *auth = strstr(base, "://");
    if (!auth) return false;
    auth += 3;
    const char *path = strchr(auth, '/');
    if (ref[0] == '/') {
        size_t pre = path ? (size_t)(path - base) : strlen(base);
        return snprintf(out, cap, "%.*s%s", (int)pre, base, ref) < (int)cap;
    }
    if (!path) return snprintf(out, cap, "%s/%s", base, ref) < (int)cap;
    const char *slash = strrchr(path, '/');
    size_t pre = (size_t)(slash - base) + 1;   /* keep trailing '/' */
    /* Drop any query on the playlist URL itself. */
    const char *q = strchr(base, '?');
    if (q && (size_t)(q - base) < pre) pre = (size_t)(q - base);
    return snprintf(out, cap, "%.*s%s", (int)pre, base, ref) < (int)cap;
}
static bool stream_fetch_playlist_once(stream_job_t *job, playlist_t *pl,
                                       bool *was_h3, bool *reused,
                                       size_t *body_bytes)
{
    memset(pl, 0, sizeof(*pl));
    *was_h3 = false;
    *reused = false;
    *body_bytes = 0;
    int status = 0;
    H3CK(2, -1, "");
    if (!conn_open(&job->conn, job->url, job->is_https, &status, reused) ||
        status != 200) {
        *was_h3 = job->conn.h3;
        conn_reset(&job->conn);
        return false;
    }
    char *body = heap_caps_malloc(STREAM_PLAYLIST_MAX + 1, MALLOC_CAP_SPIRAM);
    bool ok = body && job->conn.clen <= STREAM_PLAYLIST_MAX;
    size_t have = 0;
    while (ok && have < STREAM_PLAYLIST_MAX) {
        if (atomic_load(&s_fetch_cancel)) { ok = false; break; }
        int n = conn_read(&job->conn, (uint8_t *)body + have,
                          STREAM_PLAYLIST_MAX - have);
        if (n < 0) { ok = false; break; }
        if (n == 0) break;
        have += (size_t)n;
    }
    bool exact = ok && conn_body_exact(&job->conn, have);
    if (have == STREAM_PLAYLIST_MAX && !exact) ok = false;
    *was_h3 = job->conn.h3;
    *body_bytes = have;
    conn_done(&job->conn, exact);
    H3CK(7, -1, "bytes=%u", (unsigned)have);
    if (!ok || have == 0) { free(body); return false; }
    body[have] = 0;
    pl->segs = calloc(STREAM_MAX_SEGMENTS, sizeof(char *));
    if (!pl->segs) { free(body); return false; }
    bool saw_header = false;
    char *save = NULL;
    for (char *line = strtok_r(body, "\r\n", &save); line;
         line = strtok_r(NULL, "\r\n", &save)) {
        while (*line == ' ' || *line == '\t') line++;
        size_t ll = strlen(line);
        while (ll && (line[ll - 1] == ' ' || line[ll - 1] == '\t'))
            line[--ll] = 0;
        if (!ll) continue;
        if (!saw_header) {
            if (strcmp(line, "#EXTM3U") != 0) { ok = false; break; }
            saw_header = true;
            continue;
        }
        if (line[0] == '#') {
            if (strncmp(line, "#EXT-X-MEDIA-SEQUENCE:", 22) == 0)
                pl->seq0 = strtol(line + 22, NULL, 10);
            else if (strcmp(line, "#EXT-X-ENDLIST") == 0)
                pl->endlist = true;
            continue;                 /* other tags are advisory here */
        }
        if (pl->count >= STREAM_MAX_SEGMENTS) { ok = false; break; }
        char resolved[FETCH_URL_MAX + 1];
        bool seg_https = false;
        if (!stream_resolve_url(job->url, line, resolved, sizeof(resolved)) ||
            !fetch_url_valid(resolved, &seg_https)) { ok = false; break; }
        pl->segs[pl->count] = strdup(resolved);
        if (!pl->segs[pl->count]) { ok = false; break; }
        pl->count++;
    }
    free(body);
    if (!ok || !saw_header || pl->count == 0) {
        playlist_free(pl);
        return false;
    }
    return true;
}
static bool stream_fetch_playlist(stream_job_t *job, playlist_t *pl)
{
    bool tried_fresh = false, tried_h1 = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        bool was_h3 = false, reused = false;
        size_t body_bytes = 0;
        if (stream_fetch_playlist_once(job, pl, &was_h3, &reused,
                                       &body_bytes))
            return true;
        if (atomic_load(&s_fetch_cancel)) return false;
        /* Body arrived over HTTP/3 but was not a playlist (redirect
         * page / HTTP/1.1-only server): retry over HTTP/1.1, which
         * reports status and follows redirects. No body at all on a
         * reused connection is more likely a dead idle connection:
         * retry on a fresh connection first, keeping HTTP/3, and
         * only then fall back to HTTP/1.1. */
        if (was_h3 && body_bytes > 0 && !tried_h1) {
            job->conn.h3_disabled = true;
            tried_h1 = true;
        } else if (body_bytes == 0 && reused && !tried_fresh) {
            tried_fresh = true;
        } else if (was_h3 && body_bytes == 0 && !tried_h1) {
            job->conn.h3_disabled = true;
            tried_h1 = true;
        } else {
            return false;
        }
        conn_reset(&job->conn);
    }
    return false;
}
/* Download one GNPC segment, decoding frames into the ring as they
 * arrive. Blocks (with cancel checks) while the ring is full: that
 * wait is the backpressure, and also why a playback stall longer
 * than the 10s socket timeout ends the stream with an error. */
static bool stream_download_segment_once(stream_job_t *job,
                                         const char *url,
                                         uint8_t *payload,
                                         int skip_frames,
                                         bool *was_h3, bool *reused,
                                         size_t *body_bytes)
{
    *was_h3 = false;
    *reused = false;
    *body_bytes = 0;
    bool is_https = false;
    if (!fetch_url_valid(url, &is_https)) return false;
    int status = 0;
    if (!conn_open(&job->conn, url, is_https, &status, reused) ||
        status != 200 || job->conn.clen > FETCH_TOTAL_MAX) {
        *was_h3 = job->conn.h3;
        conn_reset(&job->conn);
        return false;
    }
    fetch_reader_t r = {.conn = &job->conn, .hashing = false, .total = 0,
                        .cap = FETCH_TOTAL_MAX};
    uint8_t header[16];
    bool ok = fetch_read(&r, header, sizeof(header)) &&
              memcmp(header, "GNPC", 4) == 0 && header[4] == 1;
    int fps = ok ? header[5] : 0;
    int frames = ok ? header[6] | (header[7] << 8) : 0;
    int width = ok ? header[8] | (header[9] << 8) : 0;
    int height = ok ? header[10] | (header[11] << 8) : 0;
    ok = ok && fps >= 1 && fps <= 60 && frames >= 1 &&
         frames <= EXT_MAX_FRAMES && width == W && height == H;
    if (!ok) {
        *was_h3 = job->conn.h3;
        *body_bytes = r.total;
        conn_reset(&job->conn);
        return false;
    }
    s_stream_fps = job->fps_override > 0 ? job->fps_override : fps;
    for (int i = 0; ok && i < frames; i++) {
        /* Frames before skip_frames were already produced by an
         * earlier attempt that stalled mid-segment: read through
         * them without decoding, so the retry resumes where the
         * ring left off instead of replaying the segment. */
        while (i >= skip_frames &&
               atomic_load(&s_ring_head) - atomic_load(&s_ring_tail) >=
               STREAM_RING_FRAMES) {
            if (atomic_load(&s_fetch_cancel)) { ok = false; break; }
            job->par_submit_blocked = false;
            par_submit(job);          /* freed block: request next */
            par_pump_gated(job);      /* prefetch while ring is full */
            stream_stats_log(job);
            vTaskDelay(pdMS_TO_TICKS(2));
        }
        if (!ok) break;
        uint8_t fh[5];
        ok = fetch_read(&r, fh, sizeof(fh));
        uint32_t len = ok ? (uint32_t)fh[0] | ((uint32_t)fh[1] << 8) |
                            ((uint32_t)fh[2] << 16) | ((uint32_t)fh[3] << 24) : 0;
        int encoding = ok ? fh[4] : -1;
        int slot = atomic_load(&s_ring_head) % STREAM_RING_FRAMES;
        ok = ok && len >= 1 && len <= FETCH_FRAME_MAX &&
             (encoding == 0 || encoding == 1) &&
             fetch_read(&r, payload, len) &&
             (i < skip_frames ||
              decode_frame(payload, len, encoding,
                           s_ring + (size_t)slot * FB_BYTES));
        if (ok && i >= skip_frames) {
            atomic_fetch_add(&s_ring_head, 1);
            job->frames_done++;
            if (job->frames_done == 1)
                H3CK(12, -1, "ring=%d",
                     atomic_load(&s_ring_head) -
                         atomic_load(&s_ring_tail));
            stream_refill(job);
        }
    }
    bool exact = ok && conn_body_exact(&job->conn, r.total);
    if (ok && !exact) ok = false;
    *was_h3 = job->conn.h3;
    *body_bytes = r.total;
    conn_done(&job->conn, exact);
    if (ok) job->segments_done++;
    return ok;
}
static bool stream_download_segment_try(stream_job_t *job,
                                        const char *url,
                                        uint8_t *payload,
                                        int skip_frames)
{
    bool tried_fresh = false, tried_h1 = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        bool was_h3 = false, reused = false;
        size_t body_bytes = 0;
        long frames_before = job->frames_done;
        if (stream_download_segment_once(job, url, payload,
                                         skip_frames,
                                         &was_h3, &reused, &body_bytes))
            return true;
        /* Retry only when no frame from this segment was produced.
         * An invalid body over HTTP/3 (redirect / HTTP/1.1-only
         * server) retries over HTTP/1.1; no body on a reused
         * connection retries on a fresh connection first, keeping
         * HTTP/3, so a dead idle connection does not lose it. */
        if (atomic_load(&s_fetch_cancel) ||
            job->frames_done != frames_before)
            return false;
        if (was_h3 && body_bytes > 0 && !tried_h1) {
            job->conn.h3_disabled = true;
            tried_h1 = true;
        } else if (body_bytes == 0 && reused && !tried_fresh) {
            tried_fresh = true;
        } else if (was_h3 && body_bytes == 0 && !tried_h1) {
            job->conn.h3_disabled = true;
            tried_h1 = true;
        } else {
            return false;
        }
        conn_reset(&job->conn);
    }
    return false;
}
/* Stall recovery: a segment fetch that dies after playback has
 * started (10s without data on a fading RF link, observed at
 * RSSI -83..-85 dBm after about four loops) used to end the whole
 * stream with STREAM ERR. Instead, drop the connection and retry
 * the same segment on a fresh one -- HTTP/3 first again, then the
 * usual HTTP/1.1 fallback inside the try -- resuming
 * after the frames already in the ring. At most five retries
 * with 2/4/6/8/10 s backoff; a success resets the count because
 * it is local to this segment. Before anything has played the
 * failure is reported immediately, as with playlists. Cancel
 * (stop command / BOOT) is honored throughout, including the
 * backoff. conn_reset returns in-flight prefetches to
 * SLOT_NEED_SEQ and keeps READY bodies, so no slot is left
 * pointing at the dead connection and no second connection is
 * opened while the old one lives. The display stays on
 * BUFFERING meanwhile (the ring is empty or draining). */
#define STREAM_STALL_RETRIES 5
static bool stream_download_segment(stream_job_t *job, const char *url,
                                    uint8_t *payload, int skip_frames)
{
    for (int retry = 0;; retry++) {
        long frames_before = job->frames_done;
        if (stream_download_segment_try(job, url, payload,
                                        skip_frames))
            return true;
        if (atomic_load(&s_fetch_cancel)) return false;
        skip_frames += (int)(job->frames_done - frames_before);
        if (retry >= STREAM_STALL_RETRIES ||
            (job->segments_done == 0 && job->frames_done == 0))
            return false;
        ESP_LOGW(TAG, "stream retry %d/%d: reconnecting",
                 retry + 1, STREAM_STALL_RETRIES);
        conn_reset(&job->conn);
        job->conn.h3_disabled = false;  /* re-probe HTTP/3 first */
        int backoff_s = 2 * (retry + 1);
        for (int i = 0; i < backoff_s * 10 &&
             !atomic_load(&s_fetch_cancel); i++)
            vTaskDelay(pdMS_TO_TICKS(100));
        if (atomic_load(&s_fetch_cancel)) return false;
    }
}
/* Close a still-open prefetch stream before sequential refetch,
 * so the fallback does not become an extra concurrent stream. */
static void par_abort_slot(stream_job_t *job, par_slot_t *sl)
{
    (void)job;
    gnpe_h3_stream_close(sl->h3stream);
    sl->h3stream = NULL;
    sl->rst_pending = false;
}
/* Read exactly n bytes from the head slot's buffer, pumping the
 * session while waiting. 10s without new data is an error, as on
 * the sequential path. Consumed prefix is compacted so the buffer
 * stays a sliding window over the segment. */
static bool par_slot_read(stream_job_t *job, par_slot_t *sl,
                          uint8_t *buf, size_t n)
{
    int64_t deadline = esp_timer_get_time() + 10000000;
    size_t seen_total = sl->total;
    for (;;) {
        if (sl->len - sl->consumed >= n) {
            memcpy(buf, sl->buf + sl->consumed, n);
            sl->consumed += n;
            if (sl->consumed == sl->len) {
                sl->len = sl->consumed = 0;
            } else if (sl->consumed > 131072) {
                memmove(sl->buf, sl->buf + sl->consumed,
                        sl->len - sl->consumed);
                sl->len -= sl->consumed;
                sl->consumed = 0;
            }
            return true;
        }
        if (sl->eof || sl->state == SLOT_FAILED ||
            sl->state == SLOT_NEED_SEQ)
            return false;             /* ended / connection lost */
        if (atomic_load(&s_fetch_cancel)) return false;
        if (esp_timer_get_time() > deadline) return false;
        par_pump(job);
        if (sl->total != seen_total) {
            seen_total = sl->total;
            deadline = esp_timer_get_time() + 10000000;
        } else if (sl->len - sl->consumed < n && !sl->eof) {
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
}
/* Consume the head segment: decode its prefetched body into the
 * ring in order, or fetch it sequentially when it was not
 * prefetched. A stall mid-segment drops the connection and
 * refetches the segment skipping frames already in the ring,
 * with bounded reconnect retries (see stream_download_segment). */
static bool stream_consume_head(stream_job_t *job, par_slot_t *sl,
                                uint8_t *payload)
{
    if (sl->state != SLOT_DOWNLOADING && sl->state != SLOT_READY) {
        if (sl->state == SLOT_FAILED && sl->total == 0 && !sl->overflow) {
            if (++job->par_fail_streak >= 2 && !job->par_disabled) {
                job->par_disabled = true;
                ESP_LOGW(TAG, "stream prefetch repeatedly refused, "
                         "sequential from here");
            }
        }
        par_abort_slot(job, sl);
        return stream_download_segment(job, sl->url, payload, 0);
    }
    int produced = 0;
    uint8_t header[16];
    bool ok = par_slot_read(job, sl, header, sizeof(header)) &&
              memcmp(header, "GNPC", 4) == 0 && header[4] == 1;
    int fps = ok ? header[5] : 0;
    int frames = ok ? header[6] | (header[7] << 8) : 0;
    int width = ok ? header[8] | (header[9] << 8) : 0;
    int height = ok ? header[10] | (header[11] << 8) : 0;
    ok = ok && fps >= 1 && fps <= 60 && frames >= 1 &&
         frames <= EXT_MAX_FRAMES && width == W && height == H;
    if (!ok) {
        /* Prefetched body was not a segment (redirect page, refused
         * or truncated stream): sequential fetch decides, including
         * the HTTP/1.1 fallback. Nothing was produced yet. */
        ESP_LOGW(TAG, "stream prefetch seg %ld unusable (%uB), "
                 "sequential refetch", sl->seq, (unsigned)sl->total);
        if (sl->total == 0 &&
            ++job->par_fail_streak >= 2 && !job->par_disabled) {
            job->par_disabled = true;
            ESP_LOGW(TAG, "stream prefetch repeatedly refused, "
                     "sequential from here");
        }
        par_abort_slot(job, sl);
        free(sl->buf);
        sl->buf = NULL;
        sl->state = SLOT_FAILED;
        if (atomic_load(&s_fetch_cancel)) return false;
        return stream_download_segment(job, sl->url, payload, 0);
    }
    s_stream_fps = job->fps_override > 0 ? job->fps_override : fps;
    for (int i = 0; ok && i < frames; i++) {
        while (atomic_load(&s_ring_head) - atomic_load(&s_ring_tail) >=
               STREAM_RING_FRAMES) {
            if (atomic_load(&s_fetch_cancel)) { ok = false; break; }
            job->par_submit_blocked = false;
            par_submit(job);          /* freed block: request next */
            par_pump_gated(job);      /* prefetch while ring is full */
            stream_stats_log(job);
            vTaskDelay(pdMS_TO_TICKS(2));
        }
        if (!ok) break;
        uint8_t fh[5];
        ok = par_slot_read(job, sl, fh, sizeof(fh));
        uint32_t len = ok ? (uint32_t)fh[0] | ((uint32_t)fh[1] << 8) |
                            ((uint32_t)fh[2] << 16) | ((uint32_t)fh[3] << 24) : 0;
        int encoding = ok ? fh[4] : -1;
        int ring_slot = atomic_load(&s_ring_head) % STREAM_RING_FRAMES;
        ok = ok && len >= 1 && len <= FETCH_FRAME_MAX &&
             (encoding == 0 || encoding == 1) &&
             par_slot_read(job, sl, payload, len) &&
             decode_frame(payload, len, encoding,
                          s_ring + (size_t)ring_slot * FB_BYTES);
        if (ok) {
            atomic_fetch_add(&s_ring_head, 1);
            job->frames_done++;
            produced++;
            if (job->frames_done == 1)
                H3CK(12, -1, "ring=%d",
                     atomic_load(&s_ring_head) -
                         atomic_load(&s_ring_tail));
            stream_refill(job);
        }
    }
    if (ok) {
        /* Body must end exactly after the last frame: wait for
         * END_STREAM and reject trailing bytes, as sequential. */
        int64_t deadline = esp_timer_get_time() + 10000000;
        while (!sl->eof && sl->state != SLOT_FAILED &&
               sl->state != SLOT_NEED_SEQ &&
               !atomic_load(&s_fetch_cancel) &&
               esp_timer_get_time() < deadline) {
            par_pump(job);
            if (!sl->eof) vTaskDelay(pdMS_TO_TICKS(2));
        }
        ok = sl->eof && sl->len == sl->consumed &&
             sl->total <= FETCH_TOTAL_MAX;
    }
    gnpe_h3_stream_close(sl->h3stream);
    sl->h3stream = NULL;
    free(sl->buf);
    sl->buf = NULL;
    if (ok) {
        job->segments_done++;
        job->par_fail_streak = 0;
        return true;
    }
    if (atomic_load(&s_fetch_cancel)) return false;
    /* Stalled or truncated mid-segment (frames may already be in
     * the ring): drop the connection -- in-flight prefetches go
     * back to SLOT_NEED_SEQ, READY bodies survive -- and refetch
     * this segment sequentially, skipping the frames already
     * produced. The wrapper bounds the reconnect retries. */
    sl->state = SLOT_FAILED;
    conn_reset(&job->conn);
    job->conn.h3_disabled = false;
    bool rok = stream_download_segment(job, sl->url, payload,
                                       produced);
    if (rok) job->par_fail_streak = 0;
    return rok;
}
static void stream_job_cleanup(stream_job_t *job)
{
    conn_reset(&job->conn);
    for (int i = 0; i < PAR_SLOTS; i++) {
        gnpe_h3_stream_close(job->slots[i].h3stream);
        job->slots[i].h3stream = NULL;
        free(job->slots[i].url);
        free(job->slots[i].buf);
        job->slots[i].url = NULL;
        job->slots[i].buf = NULL;
        job->slots[i].state = SLOT_EMPTY;
    }
    if (s_par_owner == &job->conn) {
        s_par_slots = NULL;
        s_par_owner = NULL;
    }
}
static void stream_fail(stream_job_t *job, const char *why)
{
    char buf[80];
    snprintf(buf, sizeof(buf), "error: %s (seg %d, %ld frames)", why,
             job->segments_done, job->frames_done);
    stream_set_status(buf);
    ESP_LOGW(TAG, "gnpe.stream %s", buf);
    atomic_store(&s_stream_playing, 0);
    gnpe_face_notify(2, "STREAM ERR", 15);
    stream_job_cleanup(job);
    free(job);
    atomic_store(&s_fetch_busy, 0);
}
static void stream_task(void *arg)
{
    H3CK(1, -1, "");
    stream_job_t *job = arg;
    s_par_slots = job->slots;
    s_par_owner = &job->conn;
    uint8_t *payload = heap_caps_malloc(FETCH_FRAME_MAX, MALLOC_CAP_SPIRAM);
    if (!payload) {
        stream_fail(job, "no memory");
        vTaskDelete(NULL);
        return;
    }
    /* Segment scheduler: an ordered queue of up to PAR_SLOTS
     * segments (the prefetch slots) is kept filled from the current
     * playlist, wrapping across VOD loop boundaries using the cached
     * playlist, so the next loop's first segments are already in
     * flight while the tail of this loop decodes. Live playlists
     * reload only once the queue has drained; the 120-frame ring
     * covers the reload. The head segment is consumed strictly in
     * order; later slots only buffer. */
    long next_seq = -1;               /* next media sequence to play */
    long sched_seq = -1;              /* next media sequence to queue */
    int sched_idx = 0;                /* next playlist index to queue */
    int passes_scheduled = 1;         /* VOD passes queued so far */
    int playlist_fails = 0;
    playlist_t pl = {0};
    bool need_playlist = true;
    bool scheduled_since_reload = false;
    for (;;) {
        if (atomic_load(&s_fetch_cancel)) {
            playlist_free(&pl);
            free(payload);
            stream_fail(job, "cancelled");
            vTaskDelete(NULL);
            return;
        }
        if (need_playlist) {
            /* A VOD playlist does not change between loops: it is
             * fetched once and kept cached (need_playlist stays
             * false), instead of refetching at the loop boundary,
             * which drained the ring into BUFFERING. */
            if (!stream_fetch_playlist(job, &pl)) {
                /* Live playlists can hiccup; retry a few times once
                 * something has played, fail fast before that. */
                if (job->segments_done > 0 && ++playlist_fails <= 5 &&
                    !atomic_load(&s_fetch_cancel)) {
                    for (int i = 0; i < 20 &&
                         !atomic_load(&s_fetch_cancel); i++)
                        vTaskDelay(pdMS_TO_TICKS(100));
                    continue;
                }
                free(payload);
                stream_fail(job, atomic_load(&s_fetch_cancel)
                                     ? "cancelled" : "playlist");
                vTaskDelete(NULL);
                return;
            }
            playlist_fails = 0;
            atomic_store(&s_stream_live, pl.endlist ? 0 : 1);
            need_playlist = false;
            scheduled_since_reload = false;
            if (next_seq < 0) {
                /* Live: start near the edge, not at window start. */
                next_seq = pl.seq0;
                if (!pl.endlist && pl.count > 3)
                    next_seq = pl.seq0 + pl.count - 3;
                sched_seq = next_seq;
            }
            sched_idx = 0;
            while (sched_idx < pl.count &&
                   pl.seq0 + sched_idx < sched_seq)
                sched_idx++;
        }
        /* Fill the prefetch queue from the playlist, wrapping into
         * the next VOD pass when loops remain. */
        while (job->par_pending < PAR_SLOTS) {
            if (sched_idx < pl.count) {
                long seq = pl.seq0 + sched_idx;
                if (seq < sched_seq) { sched_idx++; continue; }
                par_slot_t *sl = &job->slots[
                    (job->par_head + job->par_pending) % PAR_SLOTS];
                memset(sl, 0, sizeof(*sl));
                sl->url = strdup(pl.segs[sched_idx]);
                if (!sl->url) {
                    playlist_free(&pl);
                    free(payload);
                    stream_fail(job, "no memory");
                    vTaskDelete(NULL);
                    return;
                }
                sl->seq = seq;
                sl->state = SLOT_NEED_SEQ;
                job->par_pending++;
                sched_idx++;
                sched_seq = seq + 1;
                scheduled_since_reload = true;
            } else if (pl.endlist && pl.count > 0 &&
                       (job->loops == 0 ||
                        passes_scheduled < job->loops)) {
                passes_scheduled++;
                sched_idx = 0;
                sched_seq = pl.seq0;
            } else {
                break;
            }
        }
        if (job->par_pending == 0) {
            if (pl.endlist) {
                playlist_free(&pl);
                break;                /* VOD finished */
            }
            /* Live: queue drained, reload the playlist. */
            playlist_free(&pl);
            need_playlist = true;
            if (!scheduled_since_reload) {
                for (int i = 0; i < 10 &&
                     !atomic_load(&s_fetch_cancel); i++)
                    vTaskDelay(pdMS_TO_TICKS(100));
            }
            continue;
        }
        par_slot_t *head = &job->slots[job->par_head];
        par_ensure_conn(job, head->url);
        par_submit(job);
        char buf[80];
        int par_n = par_active_count(job);
        int ring_avail = atomic_load(&s_ring_head) -
                         atomic_load(&s_ring_tail);
        if (par_n > 1)
            snprintf(buf, sizeof(buf),
                     "playing: seg %ld, %ld frames h3x%d buf%d",
                     head->seq, job->frames_done, par_n, ring_avail);
        else
            snprintf(buf, sizeof(buf),
                     "playing: seg %ld, %ld frames buf%d",
                     head->seq, job->frames_done, ring_avail);
        stream_set_status(buf);
        ESP_LOGI(TAG, "stream seg %ld: ring %d/%d, slots %d active, "
                 "psram free %uK", head->seq, ring_avail,
                 STREAM_RING_FRAMES, par_n,
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) /
                            1024));
        long head_seq = head->seq;
        bool seg_ok = stream_consume_head(job, head, payload);
        gnpe_h3_stream_close(head->h3stream);
        head->h3stream = NULL;
        free(head->url);
        free(head->buf);
        memset(head, 0, sizeof(*head));
        head->state = SLOT_EMPTY;
        job->par_head = (job->par_head + 1) % PAR_SLOTS;
        job->par_pending--;
        job->par_submit_blocked = false;
        if (!seg_ok) {
            playlist_free(&pl);
            free(payload);
            stream_fail(job, atomic_load(&s_fetch_cancel) ? "cancelled"
                                                          : "segment");
            vTaskDelete(NULL);
            return;
        }
        next_seq = head_seq + 1;
    }
    /* No more frames: let a short VOD (< prebuffer target) play out
     * instead of waiting forever for frames that will not come. */
    atomic_store(&s_stream_producer_done, 1);
    /* Let the ring drain so the last frames are actually shown. */
    while (atomic_load(&s_ring_tail) < atomic_load(&s_ring_head) &&
           !atomic_load(&s_fetch_cancel))
        vTaskDelay(pdMS_TO_TICKS(50));
    free(payload);
    char buf[80];
    snprintf(buf, sizeof(buf), "done: %d segments, %ld frames%s",
             job->segments_done, job->frames_done,
             job->par_peak > 1 ? " h3par" : "");
    stream_set_status(buf);
    ESP_LOGI(TAG, "gnpe.stream %s (peak %d streams)", buf,
             job->par_peak);
    atomic_store(&s_stream_playing, 0);
    stream_job_cleanup(job);
    free(job);
    atomic_store(&s_fetch_busy, 0);
    vTaskDelete(NULL);
}
/* Start an asynchronous HLS-like stream from a playlist URL.
 * loops applies to VOD only (0 = forever); live runs until stopped.
 * False if the URL is invalid or a fetch/stream is already running. */
bool gnpe_face_stream(const char *url, int loops, int fps_override)
{
    bool is_https = false;
    if (!fetch_url_valid(url, &is_https)) {
        s_stream_start_error = "invalid_url";
        return false;
    }
    if (loops < 0 || loops > 1000) {
        s_stream_start_error = "invalid_loops";
        return false;
    }
    if (fps_override < 0 || fps_override > 60) {
        s_stream_start_error = "invalid_fps";
        return false;
    }
    if (!s_ring)
        s_ring = heap_caps_malloc((size_t)STREAM_RING_FRAMES * FB_BYTES,
                                  MALLOC_CAP_SPIRAM);
    if (!s_ring) {
        s_stream_start_error = "memory";
        return false;
    }
    stream_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        s_stream_start_error = "memory";
        return false;
    }
    snprintf(job->url, sizeof(job->url), "%s", url);
    job->is_https = is_https;
    job->loops = loops;
    job->fps_override = fps_override;
    int expected = 0;
    if (!atomic_compare_exchange_strong(&s_fetch_busy, &expected, 1)) {
        s_stream_start_error = "busy";
        free(job);
        return false;
    }
    atomic_store(&s_fetch_cancel, 0);
    atomic_store(&s_clip_playing, 0);
    s_demo_until = 0;
    s_ext_until = 0;
    /* The 120-frame ring is 3.07MB of the 8MB PSRAM and the
     * compressed prefetch pool needs the rest; a leftover
     * 90-frame clip (2.3MB) is dead weight while streaming. */
    if (s_clip) {
        vTaskDelay(pdMS_TO_TICKS(50));  /* let face_task leave clip */
        free(s_clip);
        s_clip = NULL;
        s_clip_frames = 0;
    }
    atomic_store(&s_ring_head, 0);
    atomic_store(&s_ring_tail, 0);
    atomic_store(&s_stream_underruns, 0);
    memset(&s_stat, 0, sizeof(s_stat));
    s_stat.last_log_us = esp_timer_get_time();
    s_stat.ring_min = STREAM_RING_FRAMES;
    atomic_store(&s_stream_buffering, 1);
    atomic_store(&s_stream_live, 0);
    atomic_store(&s_stream_producer_done, 0);
    s_stream_fps = fps_override > 0 ? fps_override : 30;
    s_stream_buffering_since = esp_timer_get_time();
    stream_set_status("buffering");
    atomic_store(&s_stream_playing, 1);
    if (xTaskCreate(stream_task, "gnpe_stream", 16384, job, 3, NULL) != pdPASS) {
        s_stream_start_error = "memory";
        atomic_store(&s_stream_playing, 0);
        atomic_store(&s_fetch_busy, 0);
        stream_set_status("error: no task");
        free(job);
        return false;
    }
    return true;
}

static bool ext_active(void)
{
    return esp_timer_get_time() < s_ext_until && s_ext_frame;
}
static bool demo_active(void) { return esp_timer_get_time() < s_demo_until; }
static bool clip_active(void) { return atomic_load(&s_clip_playing) != 0 && s_clip; }
static bool stream_active(void) { return atomic_load(&s_stream_playing) != 0 && s_ring; }
/* Locally generated 30fps proof: bouncing ball + frame counter. */
static void draw_demo(int frame)
{
    rect(0, 0, W, H, C_BG);
    int period = 120;
    int t = frame % period;
    int x = t < 60 ? 8 + t : 68 - (t - 60);
    int y = 30 + ((frame * 3) % 80);
    if (((frame * 3) / 80) % 2) y = 110 - ((frame * 3) % 80);
    disc(x, y, 9, C_OK);
    ring(x, y, 12, C_FG);
    rect(0, 140, (frame % 80), 6, C_WARN);
    char buf[16];
    snprintf(buf, sizeof(buf), "f%05d", frame);
    text_ascii(8, 120, buf, 2, C_FG);
    flush();
}
static void draw_notify(void)
{
    const char *title = s_notify_kind == 2 ? "APPROVAL" :
                        s_notify_kind == 1 ? "ACTIVITY" : "INFO";
    uint16_t c = s_notify_kind == 2 ? C_ERR : s_notify_kind == 1 ? C_OK : C_ACC;
    /* Full-screen large text (owner feedback: scale-1 was unreadable).
     * Body at scale 2 = 12px per char, 6 chars/line, word-wrapped,
     * up to 7 lines; overflow ends with "..". Short text (<=12 chars)
     * goes scale 3, 4 chars/line. */
    rect(0, 0, W, 22, c);
    text_ascii(4, 3, title, 2, C_BG);
    size_t len = strlen(s_notify_text);
    int scale = len <= 12 ? 3 : 2;
    int cols = scale == 3 ? 4 : 6;
    int line_h = scale == 3 ? 26 : 18;
    int max_rows = scale == 3 ? 5 : 7;
    char line[8];
    const char *p = s_notify_text;
    for (int row = 0; row < max_rows && *p; row++) {
        while (*p == ' ') p++;
        if (!*p) break;
        int n = 0;
        while (p[n] && n < cols) n++;
        if (p[n] && p[n] != ' ') {           /* mid-word: back up to a space */
            int b = n;
            while (b > 0 && p[b - 1] != ' ') b--;
            if (b > 0) n = b - 1;
        }
        bool last = row == max_rows - 1 && p[n] && p[n + (p[n] == ' ')] ;
        memcpy(line, p, n); line[n] = 0;
        if (last && n > cols - 2) { line[cols - 2] = '.'; line[cols - 1] = '.'; line[cols] = 0; }
        else if (last) { line[n] = '.'; line[n + 1] = '.'; line[n + 2] = 0; }
        text_ascii(4, 26 + row * line_h, line, scale, C_FG);
        p += n;
    }
    text_ascii(4, H - 10, "tap:close", 1, C_DIM);
}

/* No SDK token yet (identity_sdk_token() == NULL: nothing stored in NVS
 * and none baked into the build). Pairing cannot finish in this state,
 * so say so plainly and point at the web token sender. ASCII only:
 * the 20x20 glyph set has no 設定して characters. */
static void draw_no_token(void)
{
    draw_face(FACE_SAD, C_ERR);
    text_ascii(4, 98, "TOKEN?", 2, C_ERR);
    text_ascii(4, 116, "set it at", 1, C_FG);
    text_ascii(4, 126, "gadgets.muse", 1, C_FG);
    text_ascii(4, 136, ".ai/install", 1, C_FG);
    text_ascii(4, 148, "then pair", 1, C_DIM);
}

static void draw_boot_frame(face_t f)
{
    rect(0, 0, W, H, C_BG);
    draw_face(f, C_ACC);
    draw_status(100, 6);
    flush();
}

static void draw_screen(led_state_t st, bool armed, bool pressed)
{
    rect(0, 0, W, H, C_BG);
    bool all_up = wifi_mgr_is_connected() && noise_ctrl_is_connected() &&
                  noise_tunnel_is_connected();
    if (all_up) s_ever_up = true;
    bool sad = s_ever_up && !all_up && !armed && !pressed;
    if (ext_active() && !armed && !pressed) {
        memcpy(s_draw, s_ext_frame, FB_BYTES);
    } else if (notify_active() && !armed && !pressed) {
        draw_notify();
    } else if (sad) {
        draw_face(FACE_SAD, C_ERR);
        draw_status(100, 6);
    } else if (pressed) {
        draw_face(FACE_HAPPY, C_OK);
        static const uint8_t l1[] = {4, 7, 8, 6};       /* 押された！ */
        text_glyphs(112, l1, 4, C_OK);
    } else if (!identity_sdk_token()) {
        draw_no_token();
    } else if (armed || st == LED_STATE_PAIRING_CONFIRM_REQUIRED) {
        draw_face(FACE_EXCITED, C_WARN);
        static const uint8_t l1[] = {0, 1, 2};          /* ボタン */
        static const uint8_t l2[] = {3, 4, 5, 6};       /* を押せ！ */
        text_glyphs(106, l1, 3, C_WARN);
        text_glyphs(130, l2, 4, C_WARN);
    } else if (st == LED_STATE_WS_CONNECTED) {
        draw_face(FACE_NORMAL, C_OK);
        disc(72, 8, 4, C_OK);
        draw_status(100, 6);
    } else if (st == LED_STATE_ERROR || st >= LED_STATE_DEVICE_RELINK_NEEDED) {
        draw_face(FACE_SAD, C_ERR);
        text_ascii(22, 112, "ERROR", 2, C_ERR);
    } else if (st == LED_STATE_BLE_ADVERTISING || st == LED_STATE_UNPAIRED ||
               st == LED_STATE_SETUP_IDLE) {
        draw_face(FACE_NORMAL, C_ACC);
        static const uint8_t l1[] = {12, 13, 11};       /* 待機中 */
        text_glyphs(98, l1, 3, C_ACC);
        draw_status(120, 4);
    } else {
        draw_face(FACE_NORMAL, C_ACC);
        draw_status(100, 6);
    }
    flush();
}

static void face_task(void *arg)
{
    (void)arg;
    led_state_t shown_state = (led_state_t)-1;
    bool shown_armed = false, shown_pressed = false, btn_down = false;
    bool shown_notify = false;
    int64_t pressed_until = 0;
    int64_t next_tick = 0;
    /* Boot animation: sleep -> wake -> stretch -> normal. Short frame
     * sequence only at startup; pairing prompt / button press cuts it. */
    static const struct { face_t f; int ms; } boot_anim[] = {
        {FACE_SLEEP, 900}, {FACE_SLEEP, 700}, {FACE_WAKE, 700},
        {FACE_STRETCH, 1000}, {FACE_HAPPY, 700},
    };
    for (size_t k = 0; k < sizeof(boot_anim) / sizeof(boot_anim[0]); k++) {
        if (link_pairing_confirmation_armed() || gpio_get_level(PIN_BOOT) == 0) break;
        draw_boot_frame(boot_anim[k].f);
        vTaskDelay(pdMS_TO_TICKS(boot_anim[k].ms));
    }
    draw_screen(LED_STATE_BOOT, false, false);
    for (;;) {
        bool down = gpio_get_level(PIN_BOOT) == 0;
        bool armed = link_pairing_confirmation_armed();
        if (down && !btn_down) {
            if ((notify_active() || ext_active() || demo_active() || clip_active() ||
                 stream_active()) && !armed) {
                notify_dismiss();   /* short press closes overlay at once */
                gnpe_face_anim_stop();
            } else {
                pressed_until = esp_timer_get_time() + 2000000;
            }
        }
        btn_down = down;
        bool pressed = esp_timer_get_time() < pressed_until;
        if (!armed && !pressed &&
            (demo_active() || clip_active() || stream_active())) {
            static int64_t next_frame = 0;
            static int frame_no = 0;
            static int64_t last_buffer_draw = 0;
            int64_t now_us = esp_timer_get_time();
            if (stream_active() && !demo_active() && !clip_active()) {
                int avail = atomic_load(&s_ring_head) -
                            atomic_load(&s_ring_tail);
                /* (Re)start playback only from a full ring: at
                 * start and after an underrun, BUFFERING shows
                 * until the ring is full again, so the full
                 * runway is available for the next stall.
                 * During playback there is no BUFFERING display;
                 * the producer refills continuously (always-full,
                 * see stream_refill). Live
                 * playlists resume at 4s instead, as the live
                 * edge may never supply a full ring. A finished
                 * producer (short VOD) plays out whatever it has. */
                int target = atomic_load(&s_stream_live)
                                 ? s_stream_fps * 4
                                 : STREAM_RING_FRAMES;
                if (target > STREAM_RING_FRAMES) target = STREAM_RING_FRAMES;
                if (target < 1) target = 1;
                if (atomic_load(&s_stream_buffering)) {
                    if (avail >= target ||
                        (atomic_load(&s_stream_producer_done) && avail > 0)) {
                        atomic_store(&s_stream_buffering, 0);
                        ESP_LOGI(TAG, "stream resume: ring %d/%d after "
                                 "%lldms buffering, underruns %d",
                                 avail, STREAM_RING_FRAMES,
                                 (long long)(s_stream_buffering_since
                                     ? (now_us -
                                        s_stream_buffering_since) / 1000
                                     : 0),
                                 atomic_load(&s_stream_underruns));
                        s_stream_buffering_since = 0;
                    }
                } else if (avail <= 0 &&
                           !atomic_load(&s_stream_producer_done)) {
                    atomic_store(&s_stream_buffering, 1);
                    s_stream_buffering_since = now_us;
                    int und = atomic_fetch_add(&s_stream_underruns, 1) + 1;
                    ESP_LOGW(TAG, "stream underrun #%d: ring empty "
                             "(head %d tail %d), refill to %d; see "
                             "stream stat lines for rx/slots/head",
                             und, atomic_load(&s_ring_head),
                             atomic_load(&s_ring_tail), target);
                }
                if (atomic_load(&s_stream_buffering) || avail <= 0) {
                    if (atomic_load(&s_stream_buffering) &&
                        now_us - last_buffer_draw >= 500000) {
                        char buf[16];
                        rect(0, 0, W, H, C_BG);
                        text_ascii(4, 60, "BUFFER", 2, C_DIM);
                        text_ascii(4, 82, "ING...", 2, C_DIM);
                        snprintf(buf, sizeof(buf), "%d/%d", avail, target);
                        text_ascii(4, 108, buf, 2, C_DIM);
                        flush();
                        last_buffer_draw = now_us;
                    }
                    next_frame = 0;
                    shown_state = (led_state_t)-1;
                    vTaskDelay(pdMS_TO_TICKS(5));
                    continue;
                }
            }
            if (now_us >= next_frame) {
                int fps = demo_active() ? s_demo_fps :
                          stream_active() ? s_stream_fps : s_clip_fps;
                if (demo_active()) {
                    draw_demo(frame_no++);
                } else if (stream_active()) {
                    int tail = atomic_load(&s_ring_tail);
                    memcpy(s_draw,
                           s_ring + (size_t)(tail % STREAM_RING_FRAMES) * FB_BYTES,
                           FB_BYTES);
                    flush();
                    atomic_store(&s_ring_tail, tail + 1);
                } else {
                    int idx = frame_no % s_clip_frames;
                    memcpy(s_draw, s_clip + (size_t)idx * FB_BYTES, FB_BYTES);
                    flush();
                    frame_no++;
                    if (idx == s_clip_frames - 1) {
                        int loops = atomic_load(&s_clip_playing);
                        if (loops > 0) atomic_store(&s_clip_playing, loops - 1);
                    }
                }
                next_frame = now_us + 1000000 / fps;
                shown_state = (led_state_t)-1;  /* force status redraw after */
            }
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        led_state_t st = (led_state_t)atomic_load(&s_state);
        int64_t now = esp_timer_get_time();
        bool notify = notify_active();
        if (st != shown_state || armed != shown_armed || pressed != shown_pressed ||
            notify != shown_notify ||
            (!armed && !pressed && now >= next_tick)) {
            draw_screen(st, armed, pressed);
            shown_state = st; shown_armed = armed; shown_pressed = pressed;
            shown_notify = notify;
            next_tick = now + 1000000;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void gnpe_face_init(void)
{
#if CONFIG_HOMEHUB_FAST_GCM
    /* TEMP measurement variant (2027-01-01): keep the 8-bit GHASH
     * tables (up to four 4 KB tables, 16 KB) in PSRAM instead of
     * internal RAM. On-device A/B showed fast_gcm is faster
     * (QUIC 0.55 vs 0.80 us/B) but its ~19 KB internal-RAM
     * residency surfaced ENOMEM (Socket send failed 12) /
     * PSA -132 during Doom QUIC streaming; mode switches do not
     * free the tables, so this must be set before the first GCM
     * operation allocates them. gnpe_face_init runs from
     * led_status init, before Wi-Fi/TLS/Noise traffic; the call
     * also drops any cached tables, so it is safe here. The
     * 2 KB staging bounce and per-key state stay internal.
     * Remove with the TEMP profile hooks if the fast path (or
     * PSRAM tables) does not pay. */
    fast_gcm_set_table_psram(true);
#endif
    gnpe_h3ck_boot_report();          /* diag: prev boot's last CK */
    gpio_config_t out = {.pin_bit_mask = (1ULL << PIN_DC) | (1ULL << PIN_RST) | (1ULL << PIN_CS),
                         .mode = GPIO_MODE_OUTPUT};
    gpio_config(&out);
    spi_bus_config_t bus = {.mosi_io_num = PIN_MOSI, .miso_io_num = -1, .sclk_io_num = PIN_SCLK,
                            .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = FB_BYTES};
    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        ESP_LOGW(TAG, "SPI bus init failed, no face");
        return;
    }
    spi_device_interface_config_t dev = {.clock_speed_hz = 20 * 1000 * 1000, .mode = 0,
                                         .spics_io_num = PIN_CS, .queue_size = 2};
    if (spi_bus_add_device(SPI2_HOST, &dev, &s_spi) != ESP_OK) return;
    gpio_set_level(PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));
    lcd_cmd(0x11);
    vTaskDelay(pdMS_TO_TICKS(120));
    lcd_cmd_data(0x3A, (uint8_t[]){0x05}, 1);
    lcd_cmd_data(0x36, (uint8_t[]){0xC8}, 1);
    lcd_cmd_data(0xB1, (uint8_t[]){0x01, 0x2C, 0x2D}, 3);
    lcd_cmd_data(0xB2, (uint8_t[]){0x01, 0x2C, 0x2D}, 3);
    lcd_cmd_data(0xB3, (uint8_t[]){0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D}, 6);
    lcd_cmd_data(0xB4, (uint8_t[]){0x07}, 1);
    lcd_cmd_data(0xC0, (uint8_t[]){0xA2, 0x02, 0x84}, 3);
    lcd_cmd_data(0xC1, (uint8_t[]){0xC5}, 1);
    lcd_cmd_data(0xC2, (uint8_t[]){0x0A, 0x00}, 2);
    lcd_cmd_data(0xC3, (uint8_t[]){0x8A, 0x2A}, 2);
    lcd_cmd_data(0xC4, (uint8_t[]){0x8A, 0xEE}, 2);
    lcd_cmd_data(0xC5, (uint8_t[]){0x0E}, 1);
    lcd_cmd(0x20);
    lcd_cmd_data(0xE0, (uint8_t[]){0x0F, 0x1A, 0x0F, 0x18, 0x2F, 0x28, 0x20, 0x22, 0x1F, 0x1B, 0x23, 0x37, 0x00, 0x07, 0x02, 0x10}, 16);
    lcd_cmd_data(0xE1, (uint8_t[]){0x0F, 0x1B, 0x0F, 0x17, 0x33, 0x2C, 0x29, 0x2E, 0x30, 0x30, 0x39, 0x3F, 0x00, 0x07, 0x03, 0x10}, 16);
    lcd_cmd(0x13);
    vTaskDelay(pdMS_TO_TICKS(10));
    /* clear whole GRAM 132x162 so edge cells are black, not power-on noise */
    lcd_cmd_data(0x2A, (uint8_t[]){0, 0, 0, 131}, 4);
    lcd_cmd_data(0x2B, (uint8_t[]){0, 0, 0, 161}, 4);
    lcd_cmd(0x2C);
    static uint8_t whites[SPI_CHUNK];
    memset(whites, 0xFF, sizeof(whites));
    gpio_set_level(PIN_DC, 1);
    for (int i = 0; i < 132 * 162 * 2; i += SPI_CHUNK)
        if (!spi_tx(whites, SPI_CHUNK)) return;
    lcd_cmd(0x29);
    s_ok = true;
    ESP_LOGI(TAG, "ST7735 face up (DMA double buffer, heap %uK)",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    xTaskCreate(face_task, "gnpe_face", 4096, NULL, 2, NULL);
}

/* ---- Serial-console Wi-Fi provisioning ------------------------------
 * Physical access only, the same trust as >sdk_token=: whoever can
 * type on the wired console can already replace the SDK token.
 * Commands (after the leading '>', see gnpe_face.h):
 *   wifi_add={"ssid":"...","password":"..."}
 *   wifi_list
 *   wifi_forget={"ssid":"..."}
 *   wifi_connect={"ssid":"..."}
 * JSON, like the stock wifi_proxy= command, so SSIDs and passwords
 * may contain spaces. Passwords are never printed or logged; the
 * console line buffer is wiped by the stock reader after dispatch,
 * and the job copy below is zeroized after use.
 *
 * Saving is the person's own change, with the same semantics as
 * the Settings entry on Muse boards (app_wifi_set_credentials(),
 * which this board's build does not compile): it ends any Wi-Fi
 * trial, a secured network re-entered without a password keeps
 * its saved password (never silently becomes open), and the kind
 * is taken from the saved record or a scan that heard the AP
 * (WPA3-only is saved as SAE), else PSK (WPA2-or-better). An
 * explicit "auth" ("psk"/"sae"/"open"/"owe") pins the kind
 * instead, for a WPA3-only hotspot added while it is off and no
 * scan has heard it.
 *
 * The saved list holds at most WIFI_KNOWN_MAX (8) networks, most
 * recently saved first; adding a ninth drops the oldest, and
 * re-adding a saved SSID updates it and moves it first. Saving
 * only: the current connection is not dropped. The new network is
 * joined from the next join on (a disconnect, a reboot, or a join
 * scan that finds it), so a tethering SSID can be remembered ahead
 * of time while the dongle stays on the home AP.
 *
 * wifi_connect names which saved network to be on: it moves that
 * SSID first in the saved list -- the list order is the join
 * priority, kept in NVS, so the choice survives a reboot -- and
 * joins it now with wifi_mgr_connect() (app_wifi_join_saved() is
 * not compiled in this board's build), dropping the current
 * connection if it is on another AP. It is a priority, not a pin:
 * if that AP is off the join fails and the dongle rejoins the AP
 * it was on (when that one is saved too). At the next boot (and on
 * reconnect) the first saved network joins whenever it is heard,
 * even if another saved network is stronger; only when it is out
 * of range or its join fails does the strongest saved network in
 * range take over, and that fallback does not replace the
 * priority. An SSID that is not saved is refused
 * (wifi_add it first). Switching APs interrupts a running stream;
 * its stall retry reconnects on the new network.
 *
 * The work runs on its own task: the console reader's stack is
 * 4 KB, and the wifi_known NVS calls want an internal-RAM stack
 * with more room than that. One command at a time. */
static atomic_bool s_wifi_console_busy;

typedef struct {
    char ssid[WIFI_KNOWN_SSID_MAX + 1];
    char password[WIFI_KNOWN_PASS_MAX + 1];
    int auth;    /* wifi_known_auth_t, or -1 = let the app decide */
    bool hidden;
    bool forget;
    bool list;
    bool connect;
    /* Stream presets (below): name + URL, or play-by-name. */
    char preset_name[17];
    char preset_url[FETCH_URL_MAX + 1];
    int loops;
    int fps;
    bool stream_save;
    bool stream_list;
    bool stream_forget;
    bool stream_play;
} wifi_console_job_t;

static void wifi_console_zero(void *p, size_t n)
{
    volatile uint8_t *v = p;
    while (n--) *v++ = 0;
}

static int wifi_console_count(void)
{
    wifi_known_list_t *list = malloc(sizeof(*list));
    if (!list) return -1;
    int n = wifi_known_load(list);
    wifi_known_wipe(list);
    free(list);
    return n;
}

/* Every console answer is one line: @<cmd> {"ok":true,...} or
 * @<cmd> {"ok":false,"error":"<reason>",...}. No command fails
 * silently. Even without memory for cJSON, the fallback line
 * keeps that shape. */
static void console_answer_fallback(const char *cmd)
{
    printf("@%s {\"ok\":false,\"error\":\"memory\"}\n", cmd);
    fflush(stdout);
}

static void wifi_console_answer(const char *cmd, bool ok,
                                const char *ssid, const char *auth,
                                const char *error)
{
    cJSON *root = cJSON_CreateObject();
    bool built = root && cJSON_AddBoolToObject(root, "ok", ok);
    if (built && ssid) built = cJSON_AddStringToObject(root, "ssid", ssid);
    if (built && auth) built = cJSON_AddStringToObject(root, "auth", auth);
    if (built && !ok && error)
        built = cJSON_AddStringToObject(root, "error", error);
    if (built) built = cJSON_AddNumberToObject(root, "saved",
                                                wifi_console_count());
    char *text = built ? cJSON_PrintUnformatted(root) : NULL;
    if (text) printf("@%s %s\n", cmd, text);
    else console_answer_fallback(cmd);
    cJSON_free(text);
    cJSON_Delete(root);
    fflush(stdout);
}

/* ---- Stream presets --------------------------------------------------
 * Playlist URLs are long (and may be signed), so the console can
 * remember them under a short name:
 *   stream_save={"name":"doom","url":"https://..."}
 *   stream=doom            (stream=<url> still works as before)
 *   stream_list            (names only, never the URLs)
 *   stream_forget={"name":"doom"}
 * At most STREAM_PRESET_MAX presets, names 1..16 of [A-Za-z0-9_-].
 * Stored as one JSON array in the "gnpe_streams" config key, each
 * URL obfuscated (config_obfuscate_secret(), bound to the name)
 * like a Wi-Fi password: a raw NVS dump does not show it. The key
 * is not one config_store keeps across an owner change, so presets
 * go with the pairing. URLs are validated on save with the same
 * fetch_url_valid() as playback, and are never printed or logged.
 * Saving a ninth distinct name is refused ("full"); re-saving a
 * name replaces its URL. */
#define STREAM_PRESET_MAX 8
#define STREAM_PRESET_NAME_MAX 16
#define STREAM_PRESET_KEY "gnpe_streams"

typedef struct {
    char name[STREAM_PRESET_NAME_MAX + 1];
    char url[FETCH_URL_MAX + 1];   /* plaintext, RAM only */
} stream_preset_t;

static bool stream_preset_name_ok(const char *s)
{
    size_t n = s ? strlen(s) : 0;
    if (n < 1 || n > STREAM_PRESET_NAME_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
              || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return false;
    }
    return true;
}

/* Loads the presets (URLs deobfuscated). Returns the count, 0 when
 * none are saved, -1 without memory. Entries that don't parse or
 * don't deobfuscate are skipped, never played. */
static int stream_preset_load(stream_preset_t *out)
{
    /* 8 entries x (obfuscated 512-byte URL + name + JSON) < 6 KB. */
    char *text = malloc(8192);
    if (!text) return -1;
    int count = 0;
    if (config_get_str(STREAM_PRESET_KEY, text, 8192)) {
        cJSON *root = cJSON_Parse(text);
        if (cJSON_IsArray(root)) {
            cJSON *item;
            cJSON_ArrayForEach(item, root) {
                if (count >= STREAM_PRESET_MAX) break;
                cJSON *n = cJSON_GetObjectItemCaseSensitive(item, "n");
                cJSON *u = cJSON_GetObjectItemCaseSensitive(item, "u");
                if (!cJSON_IsString(n) || !cJSON_IsString(u)
                    || !stream_preset_name_ok(n->valuestring))
                    continue;
                char context[STREAM_PRESET_NAME_MAX + 16];
                snprintf(context, sizeof(context), "gnpe:stream:%s",
                         n->valuestring);
                if (!config_deobfuscate_secret(context, u->valuestring,
                                               out[count].url,
                                               sizeof(out[count].url)))
                    continue;
                snprintf(out[count].name, sizeof(out[count].name),
                         "%s", n->valuestring);
                count++;
            }
        }
        cJSON_Delete(root);
    }
    wifi_console_zero(text, strlen(text));
    free(text);
    return count;
}

static bool stream_preset_store(const stream_preset_t *list, int count)
{
    if (count == 0) return config_erase_key(STREAM_PRESET_KEY);
    cJSON *root = cJSON_CreateArray();
    bool built = root != NULL;
    for (int i = 0; built && i < count; i++) {
        char context[STREAM_PRESET_NAME_MAX + 16];
        snprintf(context, sizeof(context), "gnpe:stream:%s",
                 list[i].name);
        char *stored = config_obfuscate_secret(context, list[i].url);
        cJSON *item = cJSON_CreateObject();
        built = item && stored
            && cJSON_AddStringToObject(item, "n", list[i].name)
            && cJSON_AddStringToObject(item, "u", stored)
            && cJSON_AddItemToArray(root, item);
        if (!built) cJSON_Delete(item);
        if (stored) {
            wifi_console_zero(stored, strlen(stored));
            free(stored);
        }
    }
    char *text = built ? cJSON_PrintUnformatted(root) : NULL;
    bool ok = text && config_set_str(STREAM_PRESET_KEY, text);
    if (text) {
        wifi_console_zero(text, strlen(text));
        cJSON_free(text);
    }
    cJSON_Delete(root);
    return ok;
}

static void stream_preset_answer(const char *cmd, bool ok,
                                 const char *name, const char *error,
                                 int saved)
{
    cJSON *root = cJSON_CreateObject();
    bool built = root && cJSON_AddBoolToObject(root, "ok", ok);
    if (built && name) built = cJSON_AddStringToObject(root, "name", name);
    if (built && !ok && error)
        built = cJSON_AddStringToObject(root, "error", error);
    if (built && saved >= 0)
        built = cJSON_AddNumberToObject(root, "saved", saved);
    char *text = built ? cJSON_PrintUnformatted(root) : NULL;
    if (text) printf("@%s %s\n", cmd, text);
    else console_answer_fallback(cmd);
    cJSON_free(text);
    cJSON_Delete(root);
    fflush(stdout);
}

static void wifi_console_task(void *arg)
{
    wifi_console_job_t *job = arg;
    if (job->stream_save || job->stream_list || job->stream_forget
        || job->stream_play) {
        stream_preset_t *list =
            malloc(STREAM_PRESET_MAX * sizeof(*list));
        int n = list ? stream_preset_load(list) : -1;
        if (job->stream_list) {
            cJSON *root = cJSON_CreateObject();
            bool built = root && cJSON_AddBoolToObject(root, "ok", n >= 0);
            if (built && n < 0)
                built = cJSON_AddStringToObject(root, "error", "memory");
            cJSON *names = built
                ? cJSON_AddArrayToObject(root, "presets") : NULL;
            built = names != NULL;
            for (int i = 0; built && i < n; i++)
                built = cJSON_AddItemToArray(
                    names, cJSON_CreateString(list[i].name));
            char *text = built ? cJSON_PrintUnformatted(root) : NULL;
            if (text) printf("@stream_list %s\n", text);
            else console_answer_fallback("stream_list");
            cJSON_free(text);
            cJSON_Delete(root);
            fflush(stdout);
        } else if (n < 0) {
            stream_preset_answer(job->stream_save ? "stream_save"
                                 : job->stream_forget ? "stream_forget"
                                                      : "stream",
                                 false, job->preset_name, "memory", -1);
        } else if (job->stream_play) {
            const char *url = NULL;
            for (int i = 0; i < n && !url; i++)
                if (!strcmp(list[i].name, job->preset_name))
                    url = list[i].url;
            if (!url) {
                printf("@stream {\"ok\":false,\"error\":\"not_saved\"}\n");
            } else if (gnpe_face_stream(url, job->loops, job->fps)) {
                printf("@stream {\"ok\":true}\n");
            } else {
                printf("@stream {\"ok\":false,\"error\":\"%s\"}\n",
                       gnpe_face_stream_start_error());
            }
            fflush(stdout);
        } else if (job->stream_forget) {
            int at = -1;
            for (int i = 0; i < n && at < 0; i++)
                if (!strcmp(list[i].name, job->preset_name)) at = i;
            if (at < 0) {
                stream_preset_answer("stream_forget", false,
                                     job->preset_name, "not_saved", n);
            } else {
                memmove(&list[at], &list[at + 1],
                        (n - at - 1) * sizeof(*list));
                bool ok = stream_preset_store(list, n - 1);
                ESP_LOGI(TAG, "stream_forget %s: %s", job->preset_name,
                         ok ? "forgotten" : "failed");
                stream_preset_answer("stream_forget", ok,
                                     job->preset_name,
                                     ok ? NULL : "storage",
                                     ok ? n - 1 : n);
            }
        } else {   /* stream_save */
            int at = -1;
            for (int i = 0; i < n && at < 0; i++)
                if (!strcmp(list[i].name, job->preset_name)) at = i;
            if (at < 0 && n >= STREAM_PRESET_MAX) {
                stream_preset_answer("stream_save", false,
                                     job->preset_name, "full", n);
            } else {
                if (at < 0) at = n++;
                snprintf(list[at].name, sizeof(list[at].name), "%s",
                         job->preset_name);
                snprintf(list[at].url, sizeof(list[at].url), "%s",
                         job->preset_url);
                bool ok = stream_preset_store(list, n);
                /* Name only; the URL is never logged. */
                ESP_LOGI(TAG, "stream_save %s: %s", job->preset_name,
                         ok ? "saved" : "failed");
                stream_preset_answer("stream_save", ok,
                                     job->preset_name,
                                     ok ? NULL : "storage", n);
            }
        }
        if (list) {
            wifi_console_zero(list, STREAM_PRESET_MAX * sizeof(*list));
            free(list);
        }
    } else if (job->list) {
        wifi_known_list_t *list = malloc(sizeof(*list));
        int n = list ? wifi_known_load(list) : -1;
        cJSON *root = cJSON_CreateObject();
        bool built = root && cJSON_AddBoolToObject(root, "ok", n >= 0);
        if (built && n < 0)
            built = cJSON_AddStringToObject(root, "error", "memory");
        cJSON *nets = built
            ? cJSON_AddArrayToObject(root, "networks") : NULL;
        built = nets != NULL;
        for (int i = 0; built && i < n; i++) {
            cJSON *net = cJSON_CreateObject();
            const char *auth = wifi_known_auth_name(list->nets[i].auth);
            built = net
                && cJSON_AddStringToObject(net, "ssid",
                                           list->nets[i].ssid)
                && cJSON_AddStringToObject(net, "auth",
                                           auth ? auth : "unknown")
                && cJSON_AddBoolToObject(net, "hidden",
                                         list->nets[i].hidden)
                && cJSON_AddItemToArray(nets, net);
            if (!built) cJSON_Delete(net);
        }
        char *text = built ? cJSON_PrintUnformatted(root) : NULL;
        if (text) printf("@wifi_list %s\n", text);
        else console_answer_fallback("wifi_list");
        cJSON_free(text);
        cJSON_Delete(root);
        if (list) { wifi_known_wipe(list); free(list); }
        fflush(stdout);
    } else if (job->connect) {
        /* Move the named saved network first (the join priority,
         * kept in NVS) and join it now. See the block comment. */
        wifi_known_list_t *list = wifi_known_snapshot();
        const wifi_known_net_t *found = NULL;
        for (int i = 0; list && i < list->count && !found; i++)
            if (!strcmp(list->nets[i].ssid, job->ssid))
                found = &list->nets[i];
        if (!list) {
            wifi_console_answer("wifi_connect", false, job->ssid, NULL,
                                "memory");
        } else if (!found) {
            ESP_LOGI(TAG, "wifi_connect %s: not saved", job->ssid);
            wifi_console_answer("wifi_connect", false, job->ssid, NULL,
                                "not_saved");
        } else {
            char pass[WIFI_KNOWN_PASS_MAX + 1];
            snprintf(pass, sizeof(pass), "%s", found->password);
            wifi_known_auth_t auth = found->auth;
            int visibility = found->hidden ? 1
                             : found->hidden_unknown
                                   ? WIFI_KNOWN_HIDDEN_UNKNOWN
                                   : 0;
            /* Where to go back to if the join fails: the AP it is
             * on now, when that one is saved too. */
            char back_ssid[WIFI_KNOWN_SSID_MAX + 1] = "";
            char back_pass[WIFI_KNOWN_PASS_MAX + 1] = "";
            wifi_known_auth_t back_auth = WIFI_KNOWN_AUTH_UNKNOWN;
            bool have_back = wifi_mgr_connected_ssid(
                                 back_ssid, sizeof(back_ssid))
                && strcmp(back_ssid, job->ssid) != 0;
            if (have_back) {
                have_back = false;
                for (int i = 0; i < list->count; i++) {
                    if (!strcmp(list->nets[i].ssid, back_ssid)) {
                        snprintf(back_pass, sizeof(back_pass), "%s",
                                 list->nets[i].password);
                        back_auth = list->nets[i].auth;
                        have_back = true;
                    }
                }
            }
            wifi_known_drop(list);
            list = NULL;
            /* Same record, moved first; the proxy is kept (the kind
             * and password are unchanged). Refused when the saved
             * kind and password don't go together. */
            bool ok = wifi_known_remember(job->ssid, pass, auth,
                                          visibility);
            if (ok) (void)wifi_known_trial_end();
            char current[WIFI_KNOWN_SSID_MAX + 1] = "";
            bool joined = ok
                && wifi_mgr_connected_ssid(current, sizeof(current))
                && !strcmp(current, job->ssid);
            const char *error = ok ? "join_failed" : "unsupported";
            if (ok && !joined) {
                joined = wifi_mgr_connect(job->ssid, pass, auth, 20000);
                if (!joined && have_back) {
                    /* The target is off or refused us: go back to
                     * the AP we were on rather than sit offline.
                     * The target stays first in the saved list. */
                    ESP_LOGI(TAG, "wifi_connect %s failed, rejoining %s",
                             job->ssid, back_ssid);
                    (void)wifi_mgr_connect(back_ssid, back_pass,
                                           back_auth, 20000);
                }
            }
            wifi_console_zero(pass, sizeof(pass));
            wifi_console_zero(back_pass, sizeof(back_pass));
            /* SSID only; the password is never logged. */
            ESP_LOGI(TAG, "wifi_connect %s: %s", job->ssid,
                     joined ? "joined" : error);
            wifi_console_answer("wifi_connect", joined, job->ssid,
                                NULL, error);
        }
        wifi_known_drop(list);
    } else if (job->forget) {
        bool saved_there = false;
        wifi_known_auth_t saved = WIFI_KNOWN_AUTH_UNKNOWN;
        bool readable = wifi_known_lookup(job->ssid, &saved_there,
                                          &saved);
        bool ok = readable && saved_there
            && wifi_known_forget(job->ssid);
        const char *error = !readable ? "storage"
                            : !saved_there ? "not_saved" : "storage";
        ESP_LOGI(TAG, "wifi_forget %s: %s", job->ssid,
                 ok ? "forgotten" : error);
        wifi_console_answer("wifi_forget", ok, job->ssid, NULL, error);
    } else {
        /* The person's own change, app_wifi_set_credentials()
         * semantics (see the block comment above). */
        bool saved_there = false;
        wifi_known_auth_t saved = WIFI_KNOWN_AUTH_UNKNOWN;
        bool ok = wifi_known_lookup(job->ssid, &saved_there, &saved);
        const char *error = "storage";
        const char *pass = job->password;
        char kept[WIFI_KNOWN_PASS_MAX + 1] = "";
        if (ok && !pass[0] && saved_there
            && saved == WIFI_KNOWN_AUTH_UNKNOWN && job->auth < 0)
            { ok = false; error = "unsupported"; }
            /* a kind this build can't name: left as is */
        if (ok && !pass[0] && saved_there
            && (saved == WIFI_KNOWN_AUTH_PSK
                || saved == WIFI_KNOWN_AUTH_SAE)) {
            /* Re-entered without a password: keep the saved one and
             * its kind, never save it open. Read the whole list so
             * an unreadable password never passes for none. */
            wifi_known_list_t *list = wifi_known_snapshot();
            bool listed = false;
            for (int i = 0; list && i < list->count && !listed; i++) {
                listed = !strcmp(list->nets[i].ssid, job->ssid);
                if (listed)
                    snprintf(kept, sizeof(kept), "%s",
                             list->nets[i].password);
            }
            wifi_known_drop(list);
            ok = listed && kept[0];
            if (ok) {
                pass = kept;
                if (job->auth < 0) job->auth = (int)saved;
            }
        }
        if (ok && job->auth < 0) {
            wifi_known_auth_t heard =
                wifi_mgr_heard_network_auth(job->ssid, pass[0] != '\0');
            job->auth = (int)(pass[0]
                ? (saved == WIFI_KNOWN_AUTH_SAE
                       || heard == WIFI_KNOWN_AUTH_SAE
                       ? WIFI_KNOWN_AUTH_SAE : WIFI_KNOWN_AUTH_PSK)
                : saved == WIFI_KNOWN_AUTH_OWE
                      || heard == WIFI_KNOWN_AUTH_OWE
                      ? WIFI_KNOWN_AUTH_OWE : WIFI_KNOWN_AUTH_OPEN);
        }
        if (ok) {
            int visibility = job->hidden ? 1
                             : saved_there ? -1
                                           : WIFI_KNOWN_HIDDEN_UNKNOWN;
            ok = wifi_known_remember(job->ssid, pass,
                                     (wifi_known_auth_t)job->auth,
                                     visibility);
            if (ok) (void)wifi_known_trial_end();
        }
        wifi_console_zero(kept, sizeof(kept));
        if (!ok) job->auth = -1;
        /* SSID only; the password is never logged. */
        ESP_LOGI(TAG, "wifi_add %s: %s", job->ssid,
                 ok ? "saved" : "failed");
        wifi_console_answer("wifi_add", ok, job->ssid,
                            job->auth >= 0
                                ? wifi_known_auth_name(
                                      (wifi_known_auth_t)job->auth)
                                : NULL,
                            error);
    }
    wifi_console_zero(job, sizeof(*job));
    free(job);
    atomic_store(&s_wifi_console_busy, false);
    vTaskDelete(NULL);
}

static bool wifi_console_text_ok(const char *s, size_t min, size_t max)
{
    size_t n = strlen(s);
    if (n < min || n > max) return false;
    for (size_t i = 0; i < n; i++)
        if ((uint8_t)s[i] < 0x20 || (uint8_t)s[i] == 0x7f) return false;
    return true;
}

/* Hands a job to the console task (one at a time), answering with
 * an error line when it can't. Takes ownership either way. */
static bool wifi_console_submit(wifi_console_job_t *job, const char *cmd)
{
    if (atomic_exchange(&s_wifi_console_busy, true)) {
        printf("@%s {\"ok\":false,\"error\":\"busy\"}\n", cmd);
        fflush(stdout);
        wifi_console_zero(job, sizeof(*job));
        free(job);
        return true;
    }
    if (xTaskCreate(wifi_console_task, "gnpe_wifi_con", 8192, job, 3,
                    NULL) != pdPASS) {
        atomic_store(&s_wifi_console_busy, false);
        console_answer_fallback(cmd);
        fflush(stdout);
        wifi_console_zero(job, sizeof(*job));
        free(job);
    }
    return true;
}

#if CONFIG_HOMEHUB_FAST_GCM
/* TEMP table-placement bench (2027-01-01; remove with apply
 * section 7g): >gcm_bench builds the same 16 KB table set as
 * the four 8-bit GHASH tables (4 x 256 entries x 4 words) in
 * internal RAM and in PSRAM, then times random and sequential
 * entry lookups (each reads the entry's 4 words, like a GHASH
 * step) over both. Same content and same index sequence, so
 * the checksums must match across placements; the checksum
 * also keeps the loads from being optimized away. Run while
 * no stream runs: it blocks the console for the bench and the
 * internal allocation itself is part of the measurement. */
#define GCM_BENCH_ENTRIES 1024          /* 4 tables x 256 */
#define GCM_BENCH_REFS 1000000
static uint32_t gcm_bench_run(const uint32_t *tab, bool random_idx,
                              int64_t *us_out)
{
    uint32_t acc = 0x9e3779b9u, state = 0x12345678u;
    /* Warmup (cache / PSRAM page-in), not timed. */
    for (int i = 0; i < 100000; i++) {
        state = state * 1664525u + 1013904223u;
        const uint32_t *e = tab + ((state >> 16) & (GCM_BENCH_ENTRIES - 1)) * 4;
        acc ^= e[0] + e[1] + e[2] + e[3];
    }
    state = 0x12345678u;
    int64_t t0 = esp_timer_get_time();
    if (random_idx) {
        for (int i = 0; i < GCM_BENCH_REFS; i++) {
            state = state * 1664525u + 1013904223u;
            const uint32_t *e =
                tab + ((state >> 16) & (GCM_BENCH_ENTRIES - 1)) * 4;
            acc ^= e[0] + ((acc << 1) | (acc >> 31));
            acc ^= e[1] + e[2] + e[3];
        }
    } else {
        for (int i = 0; i < GCM_BENCH_REFS; i++) {
            const uint32_t *e = tab + (i & (GCM_BENCH_ENTRIES - 1)) * 4;
            acc ^= e[0] + ((acc << 1) | (acc >> 31));
            acc ^= e[1] + e[2] + e[3];
        }
    }
    *us_out = esp_timer_get_time() - t0;
    return acc;
}
static void gcm_bench(void)
{
    const size_t bytes = GCM_BENCH_ENTRIES * 4 * sizeof(uint32_t);
    uint32_t *iram = heap_caps_malloc(bytes,
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint32_t *psram = heap_caps_malloc(bytes,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!iram || !psram) {
        printf("@gcm_bench {\"ok\":false,\"error\":\"alloc\","
               "\"iram\":%s,\"psram\":%s}\n",
               iram ? "true" : "false", psram ? "true" : "false");
        fflush(stdout);
        heap_caps_free(iram);
        heap_caps_free(psram);
        return;
    }
    uint32_t state = 0xdeadbeefu;
    for (size_t i = 0; i < bytes / sizeof(uint32_t); i++) {
        state ^= state << 13; state ^= state >> 17; state ^= state << 5;
        iram[i] = state;
    }
    memcpy(psram, iram, bytes);
    int64_t us[2][2];   /* [placement][random=0, seq=1] */
    uint32_t sum[2][2];
    const uint32_t *tab[2] = {iram, psram};
    for (int p = 0; p < 2; p++)
        for (int r = 0; r < 2; r++)
            sum[p][r] = gcm_bench_run(tab[p], r == 0, &us[p][r]);
    printf("@gcm_bench {\"ok\":true,\"refs\":%d,\"bytes\":%u,"
           "\"iram_ptr_internal\":%s,\"psram_ptr_external\":%s,"
           "\"iram_random_us\":%lld,\"iram_random_ns\":%lld,"
           "\"psram_random_us\":%lld,\"psram_random_ns\":%lld,"
           "\"iram_seq_us\":%lld,\"iram_seq_ns\":%lld,"
           "\"psram_seq_us\":%lld,\"psram_seq_ns\":%lld,"
           "\"sum_random\":\"%08lx\",\"sum_seq\":\"%08lx\","
           "\"sums_match\":%s}\n",
           GCM_BENCH_REFS, (unsigned)bytes,
           esp_ptr_internal(iram) ? "true" : "false",
           esp_ptr_external_ram(psram) ? "true" : "false",
           (long long)us[0][0],
           (long long)(us[0][0] * 1000 / GCM_BENCH_REFS),
           (long long)us[1][0],
           (long long)(us[1][0] * 1000 / GCM_BENCH_REFS),
           (long long)us[0][1],
           (long long)(us[0][1] * 1000 / GCM_BENCH_REFS),
           (long long)us[1][1],
           (long long)(us[1][1] * 1000 / GCM_BENCH_REFS),
           (unsigned long)sum[0][0], (unsigned long)sum[0][1],
           (sum[0][0] == sum[1][0] && sum[0][1] == sum[1][1])
               ? "true" : "false");
    fflush(stdout);
    heap_caps_free(iram);
    heap_caps_free(psram);
}
#endif

bool gnpe_serial_console_command(const char *line)
{
    /* Stream control without the tunnel: the same gnpe_face_stream()
     * the gnpe.stream command uses, URL validation included. The
     * URL is never echoed or logged (it may be signed); the console
     * line buffer is wiped by the stock reader after dispatch. */
#if CONFIG_HOMEHUB_FAST_GCM
    /* TEMP fast_gcm A/B (2027-01-01; remove with apply section 7g):
     * >gcm_mode=0|1|2 switches IDF / 4-bit / 8-bit GHASH tables at
     * run time (fast_gcm_set_mode; switch while no stream runs --
     * the SDK documents it as not thread-safe against operations
     * in flight), >gcm_prof_reset zeroes the profile counters
     * read back through gnpe.status. */
    if (!strncmp(line, "gcm_mode=", 9)) {
        int mode = line[9] - '0';
        if (mode < 0 || mode > 2 || line[10] != '\0') {
            printf("@gcm_mode {\"ok\":false,\"error\":\"bad_mode\"}\n");
        } else {
            fast_gcm_set_mode((fast_gcm_mode_t)mode);
            printf("@gcm_mode {\"ok\":true,\"mode\":%d}\n", mode);
        }
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "gcm_prof_reset")) {
        gnpe_fastgcm_profile_reset();
        printf("@gcm_prof_reset {\"ok\":true}\n");
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "gcm_bench")) {
        gcm_bench();
        return true;
    }
#endif
    if (!strcmp(line, "stream_stop")) {
        bool was = gnpe_face_stream_playing();
        gnpe_face_stream_stop();
        if (was) printf("@stream_stop {\"ok\":true}\n");
        else printf("@stream_stop {\"ok\":false,"
                    "\"error\":\"not_playing\"}\n");
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "stream_status")) {
        char status[128];
        gnpe_face_stream_status(status, sizeof(status));
        cJSON *root = cJSON_CreateObject();
        bool built = root && cJSON_AddBoolToObject(root, "ok", true)
            && cJSON_AddBoolToObject(root, "playing",
                                     gnpe_face_stream_playing())
            && cJSON_AddStringToObject(root, "status", status);
        char *text = built ? cJSON_PrintUnformatted(root) : NULL;
        if (text) printf("@stream_status %s\n", text);
        else console_answer_fallback("stream_status");
        cJSON_free(text);
        cJSON_Delete(root);
        fflush(stdout);
        return true;
    }
    if (!strncmp(line, "stream=", 7)) {
        const char *arg = line + 7;
        const char *url = arg;
        const char *name = NULL;
        int loops = 0;   /* forever, the serial default */
        int fps = 0;
        cJSON *root = NULL;
        const char *error = NULL;
        if (arg[0] == '{') {
            root = cJSON_Parse(arg);
            if (!cJSON_IsObject(root)) {
                error = "invalid_json";
                url = NULL;
            } else {
                cJSON *u = cJSON_GetObjectItemCaseSensitive(root, "url");
                cJSON *nm =
                    cJSON_GetObjectItemCaseSensitive(root, "name");
                cJSON *l =
                    cJSON_GetObjectItemCaseSensitive(root, "loops");
                cJSON *f = cJSON_GetObjectItemCaseSensitive(root, "fps");
                if (u && !cJSON_IsString(u)) error = "invalid_url";
                if (nm && !cJSON_IsString(nm)) error = "invalid_name";
                url = cJSON_IsString(u) ? u->valuestring : NULL;
                name = cJSON_IsString(nm) ? nm->valuestring : NULL;
                if (!url && !name && !error) error = "missing_field";
                if (l && !cJSON_IsNumber(l)) error = "invalid_loops";
                if (f && !cJSON_IsNumber(f)) error = "invalid_fps";
                if (cJSON_IsNumber(l)) loops = l->valueint;
                if (cJSON_IsNumber(f)) fps = f->valueint;
            }
        } else if (strncasecmp(arg, "http://", 7) != 0
                   && strncasecmp(arg, "https://", 8) != 0) {
            /* Not a URL: a preset name (stream_save). */
            name = arg;
            url = NULL;
        }
        if (!url && name && stream_preset_name_ok(name)) {
            /* Resolved on the console task (NVS); the @stream
             * answer comes from there. */
            wifi_console_job_t *job = calloc(1, sizeof(*job));
            if (!job) {
                console_answer_fallback("stream");
                cJSON_Delete(root);
                return true;
            }
            job->auth = -1;
            job->stream_play = true;
            job->loops = loops;
            job->fps = fps;
            snprintf(job->preset_name, sizeof(job->preset_name),
                     "%s", name);
            cJSON_Delete(root);
            return wifi_console_submit(job, "stream");
        }
        if (!error && !url)
            error = name ? "invalid_name" : "missing_field";
        if (!error && gnpe_face_stream(url, loops, fps)) {
            printf("@stream {\"ok\":true}\n");
        } else {
            printf("@stream {\"ok\":false,\"error\":\"%s\"}\n",
                   error ? error : gnpe_face_stream_start_error());
        }
        fflush(stdout);
        cJSON_Delete(root);
        return true;
    }
    const char *cmd = NULL;
    const char *json = NULL;
    bool list = false, forget = false, connect = false;
    bool preset = false;
    if (!strcmp(line, "wifi_list")) {
        cmd = "wifi_list";
        list = true;
    } else if (!strncmp(line, "wifi_add=", 9)) {
        cmd = "wifi_add";
        json = line + 9;
    } else if (!strncmp(line, "wifi_forget=", 12)) {
        cmd = "wifi_forget";
        json = line + 12;
        forget = true;
    } else if (!strncmp(line, "wifi_connect=", 13)) {
        cmd = "wifi_connect";
        json = line + 13;
        connect = true;
    } else if (!strcmp(line, "stream_list")) {
        cmd = "stream_list";
        preset = true;
    } else if (!strncmp(line, "stream_save=", 12)) {
        cmd = "stream_save";
        json = line + 12;
        preset = true;
    } else if (!strncmp(line, "stream_forget=", 14)) {
        cmd = "stream_forget";
        json = line + 14;
        preset = true;
    } else if (!strncmp(line, "wifi_", 5)
               || !strncmp(line, "stream_", 7)
               || !strcmp(line, "wifi") || !strcmp(line, "stream")) {
        /* Ours, but not a command: a typo'd or malformed form
         * (wifi_add without '=', stream_foo, ...). Answer with
         * the word typed, letters and '_' only, never the rest
         * of the line (it may carry a password or a signed URL). */
        char word[24];
        size_t i = 0;
        while (line[i] && i < sizeof(word) - 1
               && ((line[i] >= 'a' && line[i] <= 'z') || line[i] == '_'))
            word[i] = line[i], i++;
        word[i] = '\0';
        printf("@%s {\"ok\":false,\"error\":\"unknown_command\"}\n",
               word[0] ? word : "unknown");
        fflush(stdout);
        return true;
    } else {
        return false;
    }
    wifi_console_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        console_answer_fallback(cmd);
        fflush(stdout);
        return true;
    }
    job->auth = -1;
    job->list = list;
    job->forget = forget;
    job->connect = connect;
    job->stream_list = preset && !json;
    job->stream_save = preset && json && cmd[7] == 's';
    job->stream_forget = preset && json && cmd[7] == 'f';
    bool valid = list || job->stream_list;
    const char *error = "invalid_json";
    cJSON *root = json ? cJSON_Parse(json) : NULL;
    if (json && !cJSON_IsObject(root)) {
        valid = false;
    } else if (json && preset) {
        cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
        cJSON *url = cJSON_GetObjectItemCaseSensitive(root, "url");
        error = !name ? "missing_field" : "invalid_name";
        valid = cJSON_IsString(name)
            && stream_preset_name_ok(name->valuestring);
        if (valid) snprintf(job->preset_name,
                            sizeof(job->preset_name), "%s",
                            name->valuestring);
        if (valid && job->stream_save) {
            bool is_https = false;
            error = !url ? "missing_field" : "invalid_url";
            valid = cJSON_IsString(url)
                && fetch_url_valid(url->valuestring, &is_https);
            if (valid) snprintf(job->preset_url,
                                sizeof(job->preset_url), "%s",
                                url->valuestring);
        }
        /* The URL copy cJSON made is wiped before it is freed. */
        if (cJSON_IsString(url) && url->valuestring)
            wifi_console_zero(url->valuestring,
                              strlen(url->valuestring));
    } else if (json) {
        cJSON *ssid = cJSON_GetObjectItemCaseSensitive(root, "ssid");
        cJSON *pass = cJSON_GetObjectItemCaseSensitive(root, "password");
        cJSON *auth = cJSON_GetObjectItemCaseSensitive(root, "auth");
        cJSON *hidden = cJSON_GetObjectItemCaseSensitive(root, "hidden");
        error = !ssid ? "missing_field" : "invalid_ssid";
        valid = cJSON_IsString(ssid) && ssid->valuestring
            && wifi_console_text_ok(ssid->valuestring, 1,
                                    WIFI_KNOWN_SSID_MAX);
        if (valid) snprintf(job->ssid, sizeof(job->ssid), "%s",
                            ssid->valuestring);
        if (valid && !forget && !connect) {
            /* No password field at all means "" (open, or keep the
             * saved one); a passphrase is 8..63 chars, a raw PSK 64
             * hex -- both fit WIFI_KNOWN_PASS_MAX. */
            const char *p = cJSON_IsString(pass) && pass->valuestring
                                ? pass->valuestring : "";
            error = "invalid_password";
            valid = (!pass || cJSON_IsString(pass))
                && (p[0] == '\0'
                    || wifi_console_text_ok(p, 8, WIFI_KNOWN_PASS_MAX));
            if (valid) snprintf(job->password, sizeof(job->password),
                                "%s", p);
        }
        if (valid && auth) {
            error = "invalid_auth";
            wifi_known_auth_t a = cJSON_IsString(auth)
                ? wifi_known_auth_from_name(auth->valuestring)
                : WIFI_KNOWN_AUTH_UNSUPPORTED;
            valid = a != WIFI_KNOWN_AUTH_UNKNOWN
                && a != WIFI_KNOWN_AUTH_UNSUPPORTED
                && wifi_known_auth_fits(a, job->password);
            if (valid) job->auth = (int)a;
        }
        if (valid && hidden) {
            error = "invalid_hidden";
            valid = cJSON_IsBool(hidden);
            job->hidden = cJSON_IsTrue(hidden);
        }
    }
    cJSON_Delete(root);
    if (!valid) {
        printf("@%s {\"ok\":false,\"error\":\"%s\"}\n", cmd, error);
        fflush(stdout);
        wifi_console_zero(job, sizeof(*job));
        free(job);
        return true;
    }
    return wifi_console_submit(job, cmd);
}
