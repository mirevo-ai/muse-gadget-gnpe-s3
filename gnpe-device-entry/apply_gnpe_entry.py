#!/usr/bin/env python3
"""Apply the GNPE Pocket-Dongle-S3 device entry to a muse-gadget-sdk tree.

Run from the repository root. Idempotent. The changes are the mergeable
shape: a devices/ overlay + partition table, one new status backend in
the existing choice, and two Kconfig strings (Wi-Fi country, region text)
whose defaults keep current behavior for every other board.
"""
import pathlib, sys

root = pathlib.Path.cwd()
def edit(path, old, new, required=True):
    p = root / path
    s = p.read_text()
    if new in s:
        print(f"already: {path}")
        return
    if old not in s:
        if required:
            sys.exit(f"anchor not found in {path}: {old[:80]!r}")
        print(f"skip (no anchor): {path}")
        return
    p.write_text(s.replace(old, new, 1))
    print(f"patched: {path}")

# 1. Kconfig: new backend in the existing choice
edit("esp32/main/Kconfig.projbuild",
"""        config HOMEHUB_LED_BACKEND_NONE
            bool "No status LED"
""",
"""        config HOMEHUB_LED_BACKEND_GNPE_ST7735
            bool "GNPE Pocket-Dongle-S3 ST7735 display (status face)"
            depends on IDF_TARGET_ESP32S3 && SPIRAM

        config HOMEHUB_LED_BACKEND_NONE
            bool "No status LED"
""")

# 2. Kconfig: Wi-Fi country + region text (defaults = current behavior)
edit("esp32/main/Kconfig.projbuild",
"""    config HOMEHUB_WIFI_SSID
""",
"""    config HOMEHUB_WIFI_COUNTRY
        string "Wi-Fi regulatory country code"
        default "US"
        help
            Two-letter country code handed to esp_wifi_set_country with
            channels 1-13. Set it in the board overlay for boards sold
            and used under another country's rules (for example "JP").

    config HOMEHUB_REGION_TEXT
        string "Region text for boards without product metadata"
        default "USA"
        help
            Shown in the boot banner when the board has no product
            metadata partition support (for example "JPN").

    config HOMEHUB_WIFI_SSID
""")

# 3. wifi_mgr: use the Kconfig country
edit("esp32/main/wifi_mgr.c",
"""        .cc = "US", .schan = 1, .nchan = 13,""",
"""        .cc = CONFIG_HOMEHUB_WIFI_COUNTRY, .schan = 1, .nchan = 13,""")

# 4. product_info stub: use the Kconfig region text
edit("esp32/components/product_info/customer_product_info.c",
"""                        "USA");""",
"""                        CONFIG_HOMEHUB_REGION_TEXT);""")
edit("esp32/components/product_info/customer_product_info.c",
"""#include "customer_product_info.h"
""",
"""#include "customer_product_info.h"
#include "sdkconfig.h"
""")

# 5. led_status: guarded hooks for the GNPE face backend
edit("esp32/main/led_status.c",
"""#include "led_status.h"
""",
"""#include "led_status.h"
#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
#include "gnpe_face.h"
#endif
""")
edit("esp32/main/led_status.c",
"""#if !(CONFIG_HOMEHUB_LED_BACKEND_NONE || CONFIG_HOMEHUB_LED_BACKEND_MUSE)""",
"""#if !(CONFIG_HOMEHUB_LED_BACKEND_NONE || CONFIG_HOMEHUB_LED_BACKEND_MUSE || CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735)""")
edit("esp32/main/led_status.c",
"""#if CONFIG_HOMEHUB_LED_BACKEND_NONE || CONFIG_HOMEHUB_LED_BACKEND_MUSE
    return true;
#endif""",
"""#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
    gnpe_face_init();
    return true;
#endif
#if CONFIG_HOMEHUB_LED_BACKEND_NONE || CONFIG_HOMEHUB_LED_BACKEND_MUSE
    return true;
#endif""")
edit("esp32/main/led_status.c",
"""void led_status_set_state(led_state_t state) {
""",
"""void led_status_set_state(led_state_t state) {
#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
    gnpe_face_set_state(state);
#endif
""")

# 6. CMake: compile the face backend only for this board
edit("esp32/main/CMakeLists.txt",
"""elseif(CONFIG_HOMEHUB_LED_BACKEND_XVF3800)""",
"""elseif(CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735)
    list(APPEND GADGET_SRCS "led_status.c" "gnpe_face.c")
elseif(CONFIG_HOMEHUB_LED_BACKEND_XVF3800)""")


# 7. gnpe.notify command: Muse pushes a short status line to the display.
# Display only; it never executes an approval. Guarded to this backend.
edit("esp32/main/app.c",
"""#include "led_status.h"
""",
"""#include "led_status.h"
#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
#include "gnpe_face.h"
#endif
""")
edit("esp32/main/app.c",
"""    char msg[128];
    snprintf(msg, sizeof(msg), "unsupported command: %s", command);""",
"""#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
    if (strcmp(command, "gnpe.notify") == 0) {
        cJSON *text = params ? cJSON_GetObjectItem(params, "text") : NULL;
        if (!cJSON_IsString(text) || !text->valuestring) {
            return command_error("missing_param", "text is required");
        }
        cJSON *kind = params ? cJSON_GetObjectItem(params, "kind") : NULL;
        int k = 0;
        if (cJSON_IsString(kind) && kind->valuestring) {
            if (strcmp(kind->valuestring, "activity") == 0) k = 1;
            else if (strcmp(kind->valuestring, "approval") == 0) k = 2;
        }
        cJSON *hold = params ? cJSON_GetObjectItem(params, "hold_s") : NULL;
        int hold_s = cJSON_IsNumber(hold) ? hold->valueint : 60;
        if (hold_s < 5) hold_s = 5;
        if (hold_s > 3600) hold_s = 3600;
        gnpe_face_notify(k, text->valuestring, hold_s);
        cJSON *result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "ok", true);
        return result;
    }
#endif
    char msg[128];
    snprintf(msg, sizeof(msg), "unsupported command: %s", command);""")
edit("esp32/main/noise_control.cpp",
"""#if CONFIG_HOMEHUB_TUNNEL && !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // Offered only where app.c handles it: a BLE-only gadget has no network to scan.""",
"""#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
    {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddItemToObject(req, "text", string_param(nullptr));
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "kind", string_param(nullptr));
        cJSON *hold_param = cJSON_CreateObject();
        cJSON_AddStringToObject(hold_param, "type", "integer");
        cJSON_AddItemToObject(opt, "hold_s", hold_param);
        add_command(commands, "gnpe.notify",
                    "Show a short ASCII status line on the GNPE display for "
                    "hold_s seconds (default 60). kind: info, activity or "
                    "approval. Display only; never approves anything.",
                    req, opt);
    }
#endif
#if CONFIG_HOMEHUB_TUNNEL && !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // Offered only where app.c handles it: a BLE-only gadget has no network to scan.""")

# 8. Stored-secret obfuscation (NOT encryption): the SDK token and Wi-Fi
# passwords are XORed with a keystream derived from the device MAC and a
# context label, then base64url-encoded with an "obf1:" prefix, so a raw
# NVS dump does not show them in plaintext. The MAC is public and the
# source is open, so anyone with the dump and this code can reverse it;
# this only raises the bar above plain sight. Legacy plaintext values are
# accepted on read and rewritten in obfuscated form (config_get_str for
# the sdk_token/password keys; wifi_others on its next save).
edit("esp32/main/config_store.h",
"""bool config_get_str(const char *key, char *out, size_t buf_size);
bool config_set_str(const char *key, const char *value);
""",
"""bool config_get_str(const char *key, char *out, size_t buf_size);
bool config_set_str(const char *key, const char *value);

// Obfuscation (not encryption) for secrets kept inside larger records
// (wifi_known's JSON password field). config_obfuscate_secret() returns a
// malloc'd "obf1:..." string ("" for an empty secret), NULL on failure.
// config_deobfuscate_secret() returns true only for a well-formed obf1
// value; a legacy plaintext value returns false and is left to the caller.
char *config_obfuscate_secret(const char *context, const char *plain);
bool config_deobfuscate_secret(const char *context, const char *stored,
                               char *out, size_t cap);
""")

edit("esp32/main/config_store.c",
"""#include "esp_log.h"
""",
"""#include "esp_log.h"
#include "esp_mac.h"
#include "psa/crypto.h"
""")

edit("esp32/main/config_store.c",
"""static void wipe(void *p, size_t n) {
    volatile unsigned char *b = p;
    while (n--) *b++ = 0;
}
""",
"""static void wipe(void *p, size_t n) {
    volatile unsigned char *b = p;
    while (n--) *b++ = 0;
}

// --- Stored-secret obfuscation (not encryption) ---------------------------
// The SDK token and Wi-Fi passwords would otherwise sit in NVS as
// plaintext, readable in any flash dump. They are XORed with a keystream
// derived from this device's MAC and a context label (SHA-256 blocks),
// with a 2-byte checksum appended before the XOR, and stored base64url
// behind an "obf1:" prefix. The MAC is public (BLE advertises it) and
// this source is open, so this is obfuscation only: it keeps secrets out
// of plain sight in a dump, nothing more. Real protection would be NVS
// encryption with an eFuse HMAC key (not compiled in here).
#define OBF_PREFIX "obf1:"
#define OBF_PREFIX_LEN 5

static bool obf_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    size_t got = 0;
    return psa_crypto_init() == PSA_SUCCESS
        && psa_hash_compute(PSA_ALG_SHA_256, data, len, out, 32, &got) == PSA_SUCCESS
        && got == 32;
}

// XORs buf in place with the MAC+context keystream.
static bool obf_xor(const char *context, uint8_t *buf, size_t len) {
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) return false;
    size_t ctx_len = strlen(context);
    if (ctx_len > 96) ctx_len = 96;
    uint8_t seed[6 + 96 + 2];
    memcpy(seed, mac, 6);
    memcpy(seed + 6, context, ctx_len);
    size_t done = 0;
    uint16_t block = 0;
    while (done < len) {
        seed[6 + ctx_len] = (uint8_t)(block >> 8);
        seed[6 + ctx_len + 1] = (uint8_t)block;
        uint8_t stream[32];
        if (!obf_sha256(seed, 6 + ctx_len + 2, stream)) return false;
        size_t take = len - done < 32 ? len - done : 32;
        for (size_t i = 0; i < take; i++) buf[done + i] ^= stream[i];
        wipe(stream, sizeof(stream));
        done += take;
        block++;
    }
    return true;
}

static const char OBF_B64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

char *config_obfuscate_secret(const char *context, const char *plain) {
    size_t n = strlen(plain);
    if (n == 0) {
        char *empty = malloc(1);
        if (empty) empty[0] = '\\0';
        return empty;
    }
    uint8_t *payload = malloc(n + 2);
    if (!payload) return NULL;
    memcpy(payload, plain, n);
    uint8_t digest[32];
    bool ok = obf_sha256((const uint8_t *)plain, n, digest);
    if (ok) {
        payload[n] = digest[0];
        payload[n + 1] = digest[1];
        ok = obf_xor(context, payload, n + 2);
    }
    wipe(digest, sizeof(digest));
    if (!ok) {
        wipe(payload, n + 2);
        free(payload);
        return NULL;
    }
    size_t enc_len = ((n + 2) * 4 + 2) / 3;
    char *out = malloc(OBF_PREFIX_LEN + enc_len + 1);
    if (!out) {
        wipe(payload, n + 2);
        free(payload);
        return NULL;
    }
    memcpy(out, OBF_PREFIX, OBF_PREFIX_LEN);
    size_t o = OBF_PREFIX_LEN;
    for (size_t i = 0; i < n + 2; i += 3) {
        size_t left = n + 2 - i;
        uint32_t v = (uint32_t)payload[i] << 16;
        if (left > 1) v |= (uint32_t)payload[i + 1] << 8;
        if (left > 2) v |= payload[i + 2];
        out[o++] = OBF_B64[(v >> 18) & 63];
        out[o++] = OBF_B64[(v >> 12) & 63];
        if (left > 1) out[o++] = OBF_B64[(v >> 6) & 63];
        if (left > 2) out[o++] = OBF_B64[v & 63];
    }
    out[o] = '\\0';
    wipe(payload, n + 2);
    free(payload);
    return out;
}

static int obf_b64_val(char c) {
    const char *hit = strchr(OBF_B64, c);
    return hit ? (int)(hit - OBF_B64) : -1;
}

bool config_deobfuscate_secret(const char *context, const char *stored,
                               char *out, size_t cap) {
    if (strncmp(stored, OBF_PREFIX, OBF_PREFIX_LEN) != 0) return false;
    const char *enc = stored + OBF_PREFIX_LEN;
    size_t enc_len = strlen(enc);
    if (enc_len < 4) return false;
    size_t cap_payload = enc_len * 3 / 4 + 3;
    uint8_t *payload = malloc(cap_payload);
    if (!payload) return false;
    size_t n = 0;
    bool ok = true;
    for (size_t i = 0; ok && i < enc_len; i += 4) {
        size_t left = enc_len - i;
        int v[4] = {0, 0, 0, 0};
        for (size_t j = 0; j < left && j < 4; j++) {
            v[j] = obf_b64_val(enc[i + j]);
            if (v[j] < 0) ok = false;
        }
        if (!ok) break;
        uint32_t bits = ((uint32_t)v[0] << 18) | ((uint32_t)v[1] << 12)
                      | ((uint32_t)v[2] << 6) | (uint32_t)v[3];
        payload[n++] = (uint8_t)(bits >> 16);
        if (left > 2) payload[n++] = (uint8_t)(bits >> 8);
        if (left > 3) payload[n++] = (uint8_t)bits;
    }
    if (ok && n >= 3 && obf_xor(context, payload, n)) {
        size_t plain_len = n - 2;
        uint8_t digest[32];
        ok = obf_sha256(payload, plain_len, digest)
             && digest[0] == payload[plain_len]
             && digest[1] == payload[plain_len + 1]
             && memchr(payload, '\\0', plain_len) == NULL
             && plain_len < cap;
        wipe(digest, sizeof(digest));
        if (ok) {
            memcpy(out, payload, plain_len);
            out[plain_len] = '\\0';
        }
    } else {
        ok = false;
    }
    wipe(payload, cap_payload);
    free(payload);
    return ok;
}

// Keys whose whole value is a secret: obfuscated transparently by
// config_get_str/config_set_str. Journal-copied keys (access_token etc.)
// are deliberately not here: copy_key() moves raw values between keys,
// which would double-obfuscate them.
static bool obf_is_secret_key(const char *key) {
    return strcmp(key, "sdk_token") == 0 || strcmp(key, "password") == 0;
}
""")

edit("esp32/main/config_store.c",
"""bool config_get_str(const char *key, char *out, size_t buf_size) {
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = buf_size;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    nvs_close(h);
    return err == ESP_OK;
}
""",
"""bool config_get_str(const char *key, char *out, size_t buf_size) {
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = 0;
    esp_err_t err = nvs_get_str(h, key, NULL, &len);
    char *raw = NULL;
    if (err == ESP_OK) {
        raw = malloc(len ? len : 1);
        if (!raw) {
            nvs_close(h);
            return false;
        }
        err = nvs_get_str(h, key, raw, &len);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        if (raw) free(raw);
        return false;
    }
    bool ok;
    if (obf_is_secret_key(key) && raw[0]
        && config_deobfuscate_secret(key, raw, out, buf_size)) {
        ok = true;
    } else {
        // Legacy plaintext (or a plain key): hand it back as stored, and
        // migrate a secret key to obfuscated form right away so the
        // plaintext entry is superseded. The old bytes remain in their
        // NVS page until the page is erased by garbage collection; NVS
        // has no per-entry scrub.
        ok = strlen(raw) < buf_size;
        if (ok) strcpy(out, raw);
        if (obf_is_secret_key(key) && raw[0]) {
            if (config_set_str(key, raw)) {
                ESP_LOGI(TAG, "migrated %s to obfuscated storage", key);
            }
        }
    }
    wipe(raw, len ? len : 1);
    free(raw);
    return ok;
}
""")

edit("esp32/main/config_store.c",
"""    atomic_fetch_add(&s_config_writers, 1);
    bool ok = !atomic_load(&s_owner_reset_blocked)
        && !atomic_load(&s_owner_reset_reboot_required) && write_str(key, value) == ESP_OK;
    atomic_fetch_sub(&s_config_writers, 1);
""",
"""    char *stored = NULL;
    const char *to_write = value;
    if (obf_is_secret_key(key) && value[0]) {
        stored = config_obfuscate_secret(key, value);
        if (!stored) return false;   // never fall back to plaintext
        to_write = stored;
    }
    atomic_fetch_add(&s_config_writers, 1);
    bool ok = !atomic_load(&s_owner_reset_blocked)
        && !atomic_load(&s_owner_reset_reboot_required) && write_str(key, to_write) == ESP_OK;
    atomic_fetch_sub(&s_config_writers, 1);
    if (stored) {
        wipe(stored, strlen(stored));
        free(stored);
    }
""")

# wifi_known: obfuscate the password field inside the JSON records
# (wifi_others and the trial copies share net_json/add_net_json).
edit("esp32/main/wifi_known.c",
"""static cJSON *net_json(const wifi_known_net_t *net) {
    cJSON *item = cJSON_CreateObject();
    const char *auth = wifi_known_auth_name(net->auth);
    bool built = item && cJSON_AddStringToObject(item, "s", net->ssid)
                 && (!auth || (cJSON_AddStringToObject(item, "p", net->password)
                               && cJSON_AddStringToObject(item, "a", auth)))
""",
"""static cJSON *net_json(const wifi_known_net_t *net) {
    cJSON *item = cJSON_CreateObject();
    const char *auth = wifi_known_auth_name(net->auth);
    // The password field is obfuscated (not encrypted; config_store.h),
    // bound to the SSID so equal passwords on different networks differ.
    char context[WIFI_KNOWN_SSID_MAX + 8];
    snprintf(context, sizeof(context), "wifi:p:%s", net->ssid);
    char *stored_pass = auth ? config_obfuscate_secret(context, net->password) : NULL;
    bool built = item && cJSON_AddStringToObject(item, "s", net->ssid)
                 && (!auth || (stored_pass
                               && cJSON_AddStringToObject(item, "p", stored_pass)
                               && cJSON_AddStringToObject(item, "a", auth)))
""")
edit("esp32/main/wifi_known.c",
"""    if (!built) {
        delete_json(item);
        return NULL;
    }
    return item;
}
""",
"""    if (stored_pass) {
        wipe(stored_pass, strlen(stored_pass));
        free(stored_pass);
    }
    if (!built) {
        delete_json(item);
        return NULL;
    }
    return item;
}
""")
edit("esp32/main/wifi_known.c",
"""    if (!cJSON_IsString(s)) return;
    const char *password = cJSON_IsString(p) ? p->valuestring : NULL;
""",
"""    if (!cJSON_IsString(s)) return;
    // A password field saved by this firmware is obfuscated; a legacy
    // plaintext one is taken as-is and obfuscated on the next save.
    char decoded[WIFI_KNOWN_PASS_MAX + 1];
    char context[WIFI_KNOWN_SSID_MAX + 8];
    snprintf(context, sizeof(context), "wifi:p:%s", s->valuestring);
    const char *password = cJSON_IsString(p) ? p->valuestring : NULL;
    if (password && config_deobfuscate_secret(context, password,
                                              decoded, sizeof(decoded))) {
        password = decoded;
    }
""")

print("done")
