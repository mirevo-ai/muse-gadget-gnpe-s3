/* GNPE Pocket-Dongle-S3 ST7735 (80x160) status face for Muse Gadgets SDK.
 * Pins/init from the 4GLTECELL gnpe_ui driver (hardware-verified there):
 * SCLK10 MOSI11 CS12 DC13 RST14, col offset 24, MADCTL 0xC8, SPI2 20MHz.
 * Display only: pairing press counting is untouched (BACKEND_NONE semantics).
 * Shows a Muse face, pairing prompt, button-pressed feedback, link state. */
#include "gnpe_face.h"
#include "identity.h"
#include "link_pairing.h"
#include "noise_control.h"
#include "noise_tunnel.h"
#include "pixel_font.h"
#include "tunnel_netif.h"
#include "wifi_mgr.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "gnpe.face";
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

/* White background, black text (owner feedback: cyan/yellow text unreadable
 * on this panel). Accents are dark green / red only, never cyan/yellow. */
#define C_BG 0xFFFF
#define C_FG 0x0000
#define C_DIM 0x4208
#define C_ACC 0x0000
#define C_OK 0x04A0
#define C_WARN 0xF800
#define C_ERR 0xF800
#define C_CHEEK 0xFBEF

#include "gnpe_glyphs.h"

static spi_device_handle_t s_spi;
static EXT_RAM_BSS_ATTR uint16_t s_fb[W * H];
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
static void flush(void)
{
    if (!s_ok) return;
    uint8_t caset[4] = {0, COL_OFFSET, 0, COL_OFFSET + W - 1};
    uint8_t raset[4] = {0, 0, 0, H - 1};
    lcd_cmd_data(0x2A, caset, 4);
    lcd_cmd_data(0x2B, raset, 4);
    lcd_cmd(0x2C);
    static uint8_t buf[SPI_CHUNK];
    gpio_set_level(PIN_DC, 1);
    for (int i = 0; i < W * H; i += SPI_CHUNK / 2) {
        for (int j = 0; j < SPI_CHUNK / 2; j++) {
            uint16_t v = s_fb[i + j];
            buf[2 * j] = v >> 8; buf[2 * j + 1] = v & 0xFF;
        }
        if (!spi_tx(buf, sizeof(buf))) return;
    }
}
static void px(int x, int y, uint16_t c)
{
    if (x >= 0 && x < W && y >= 0 && y < H) s_fb[y * W + x] = c;
}
static void rect(int x, int y, int w, int h, uint16_t c)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++) px(i, j, c);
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
    for (int i = 0; i < W * H; i++) s_fb[i] = C_BG;
    draw_face(f, C_ACC);
    draw_status(100, 6);
    flush();
}

static void draw_screen(led_state_t st, bool armed, bool pressed)
{
    for (int i = 0; i < W * H; i++) s_fb[i] = C_BG;
    bool all_up = wifi_mgr_is_connected() && noise_ctrl_is_connected() &&
                  noise_tunnel_is_connected();
    if (all_up) s_ever_up = true;
    bool sad = s_ever_up && !all_up && !armed && !pressed;
    if (notify_active() && !armed && !pressed) {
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
            if (notify_active() && !armed) {
                notify_dismiss();   /* short press closes notify at once */
            } else {
                pressed_until = esp_timer_get_time() + 2000000;
            }
        }
        btn_down = down;
        bool pressed = esp_timer_get_time() < pressed_until;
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
    gpio_config_t out = {.pin_bit_mask = (1ULL << PIN_DC) | (1ULL << PIN_RST) | (1ULL << PIN_CS),
                         .mode = GPIO_MODE_OUTPUT};
    gpio_config(&out);
    spi_bus_config_t bus = {.mosi_io_num = PIN_MOSI, .miso_io_num = -1, .sclk_io_num = PIN_SCLK,
                            .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = SPI_CHUNK};
    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_DISABLED) != ESP_OK) {
        ESP_LOGW(TAG, "SPI bus init failed, no face");
        return;
    }
    spi_device_interface_config_t dev = {.clock_speed_hz = 20 * 1000 * 1000, .mode = 0,
                                         .spics_io_num = PIN_CS, .queue_size = 1};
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
    ESP_LOGI(TAG, "ST7735 face up");
    xTaskCreate(face_task, "gnpe_face", 4096, NULL, 2, NULL);
}
