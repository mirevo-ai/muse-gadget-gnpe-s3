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
    list(APPEND GADGET_SRCS "led_status.c" "gnpe_face.c" "gnpe_h3.cc")
elseif(CONFIG_HOMEHUB_LED_BACKEND_XVF3800)""")



# 6b. HTTP/3 for gnpe.fetch / gnpe.stream: 78/esp-http3 1.6.5
# (Apache-2.0, QUIC/HTTP/3 client, C++17; gnpe_h3.cc is the thin
# C wrapper). Audited 2026-12-27: no telemetry or other-destination
# traffic, fail-closed certificate verification against one DER
# anchor (gnpe_h3_roots.h), IPv4 only. Fetched from the ESP
# Component Registry at build time, exact version pinned here and
# hash pinned in dependencies.lock. Only the GNPE backend pulls
# it in; other boards are unaffected.
edit("esp32/main/idf_component.yml",
"""  idf:
    version: ">=5.1"
""",
"""  78/esp-http3:
    version: "==1.6.5"
    rules:
      - if: "$CONFIG{HOMEHUB_LED_BACKEND_GNPE_ST7735} == True"
  idf:
    version: ">=5.1"
""")

# 7. gnpe.notify command: Muse pushes a short status line to the display.
# Display only; it never executes an approval. Guarded to this backend.
edit("esp32/main/app.c",
"""#include "led_status.h"
""",
"""#include "led_status.h"
#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
#include "gnpe_face.h"
#include "mbedtls/base64.h"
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
#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
    if (strcmp(command, "gnpe.image") == 0 || strcmp(command, "gnpe.anim") == 0) {
        bool anim = strcmp(command, "gnpe.anim") == 0;
        cJSON *action = params ? cJSON_GetObjectItem(params, "action") : NULL;
        const char *act = cJSON_IsString(action) && action->valuestring
                              ? action->valuestring : (anim ? "" : "show");
        cJSON *fps_j = params ? cJSON_GetObjectItem(params, "fps") : NULL;
        int fps = cJSON_IsNumber(fps_j) ? fps_j->valueint : 15;
        bool ok = false;
        if (anim && strcmp(act, "stop") == 0) {
            gnpe_face_anim_stop(); ok = true;
        } else if (anim && strcmp(act, "demo") == 0) {
            cJSON *sec = params ? cJSON_GetObjectItem(params, "seconds") : NULL;
            ok = gnpe_face_anim_demo(fps, cJSON_IsNumber(sec) ? sec->valueint : 10);
        } else if (anim && strcmp(act, "begin") == 0) {
            cJSON *fr = params ? cJSON_GetObjectItem(params, "frames") : NULL;
            ok = cJSON_IsNumber(fr) && gnpe_face_anim_begin(fps, fr->valueint);
        } else if (anim && strcmp(act, "play") == 0) {
            cJSON *lp = params ? cJSON_GetObjectItem(params, "loops") : NULL;
            ok = gnpe_face_anim_play(cJSON_IsNumber(lp) ? lp->valueint : 1);
        } else if (!anim || strcmp(act, "chunk") == 0) {
            cJSON *data = params ? cJSON_GetObjectItem(params, "data_b64") : NULL;
            cJSON *enc = params ? cJSON_GetObjectItem(params, "encoding") : NULL;
            int encoding = cJSON_IsString(enc) && enc->valuestring &&
                           strcmp(enc->valuestring, "rle565") == 0 ? 1 : 0;
            if (!cJSON_IsString(data) || !data->valuestring)
                return command_error("missing_param", "data_b64 is required");
            size_t b64_len = strlen(data->valuestring);
            size_t cap = b64_len * 3 / 4 + 3;
            uint8_t *buf = malloc(cap);
            size_t got = 0;
            if (buf && mbedtls_base64_decode(buf, cap, &got,
                        (const uint8_t *)data->valuestring, b64_len) == 0) {
                if (anim) {
                    ok = gnpe_face_anim_chunk(buf, got, encoding);
                } else {
                    cJSON *hold = params ? cJSON_GetObjectItem(params, "hold_s") : NULL;
                    int hold_s = cJSON_IsNumber(hold) ? hold->valueint : 60;
                    if (hold_s < 1) hold_s = 1;
                    if (hold_s > 3600) hold_s = 3600;
                    ok = gnpe_face_image(buf, got, encoding, hold_s);
                }
            }
            free(buf);
        }
        if (!ok)
            return command_error("bad_param",
                "gnpe.image/anim: check action, encoding and frame size "
                "(80x160 raw565=25600B or rle565)");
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
    {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddItemToObject(req, "data_b64", string_param(nullptr));
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "encoding", string_param(nullptr));
        cJSON *hold_param = cJSON_CreateObject();
        cJSON_AddStringToObject(hold_param, "type", "integer");
        cJSON_AddItemToObject(opt, "hold_s", hold_param);
        add_command(commands, "gnpe.image",
                    "Show an 80x160 image on the GNPE display for hold_s "
                    "seconds (default 60). data_b64 is base64 of raw RGB565 "
                    "big-endian (25600 bytes, encoding raw565) or RLE "
                    "(encoding rle565: repeated count u8 + colour u16 BE). "
                    "Display only.",
                    req, opt);
    }
    {
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "action", string_param(nullptr));
        cJSON_AddItemToObject(opt, "data_b64", string_param(nullptr));
        cJSON_AddItemToObject(opt, "encoding", string_param(nullptr));
        const char *ints[] = {"fps", "frames", "loops", "seconds"};
        for (int i = 0; i < 4; i++) {
            cJSON *ip = cJSON_CreateObject();
            cJSON_AddStringToObject(ip, "type", "integer");
            cJSON_AddItemToObject(opt, ints[i], ip);
        }
        add_command(commands, "gnpe.anim",
                    "Animation on the GNPE display. action demo: locally "
                    "generated test animation at fps for seconds. "
                    "action begin (fps, frames<=90), then one chunk per "
                    "frame (data_b64, encoding raw565|rle565, 80x160), "
                    "then play (loops, 0=forever). action stop ends it. "
                    "Playback is local, so fps does not depend on the "
                    "tunnel. Display only.",
                    nullptr, opt);
    }
#endif
#if CONFIG_HOMEHUB_TUNNEL && !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // Offered only where app.c handles it: a BLE-only gadget has no network to scan.""")

# 7b. gnpe.fetch command: the tunnel carries only a URL (and optional
# SHA-256); the dongle downloads the GNPC clip over Wi-Fi itself.
# Display only; URL/size/hash validation lives in gnpe_face.c.
edit("esp32/main/app.c",
"""    char msg[128];
    snprintf(msg, sizeof(msg), "unsupported command: %s", command);""",
"""#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
    if (strcmp(command, "gnpe.fetch") == 0) {
        cJSON *action = params ? cJSON_GetObjectItem(params, "action") : NULL;
        if (cJSON_IsString(action) && action->valuestring &&
            strcmp(action->valuestring, "status") == 0) {
            char status[64];
            gnpe_face_fetch_status(status, sizeof(status));
            cJSON *result = cJSON_CreateObject();
            cJSON_AddBoolToObject(result, "ok", true);
            /* payload, not a bare field: wrap_result_json forwards
             * only ok/payload/error and drops everything else. */
            cJSON *payload = cJSON_AddObjectToObject(result, "payload");
            cJSON_AddStringToObject(payload, "status", status);
            return result;
        }
        cJSON *url = params ? cJSON_GetObjectItem(params, "url") : NULL;
        if (!cJSON_IsString(url) || !url->valuestring) {
            return command_error("missing_param", "url is required");
        }
        cJSON *sha = params ? cJSON_GetObjectItem(params, "sha256") : NULL;
        cJSON *lp = params ? cJSON_GetObjectItem(params, "loops") : NULL;
        cJSON *fps_j = params ? cJSON_GetObjectItem(params, "fps") : NULL;
        if (!gnpe_face_fetch(url->valuestring,
                             cJSON_IsString(sha) ? sha->valuestring : NULL,
                             cJSON_IsNumber(lp) ? lp->valueint : 3,
                             cJSON_IsNumber(fps_j) ? fps_j->valueint : 0)) {
            return command_error("bad_param",
                "gnpe.fetch: check url (http/https, <=512 chars, no "
                "userinfo), sha256 (64 hex), loops, fps; or a fetch "
                "is already running");
        }
        cJSON *result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "ok", true);
        cJSON *payload = cJSON_AddObjectToObject(result, "payload");
        cJSON_AddStringToObject(payload, "status", "fetching");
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
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "url", string_param(nullptr));
        cJSON_AddItemToObject(opt, "sha256", string_param(nullptr));
        cJSON_AddItemToObject(opt, "action", string_param(nullptr));
        const char *ints[] = {"loops", "fps"};
        for (int i = 0; i < 2; i++) {
            cJSON *ip = cJSON_CreateObject();
            cJSON_AddStringToObject(ip, "type", "integer");
            cJSON_AddItemToObject(opt, ints[i], ip);
        }
        add_command(commands, "gnpe.fetch",
                    "Download a GNPC animation clip (80x160, <=90 frames) "
                    "from an http/https URL over Wi-Fi and play it on the "
                    "GNPE display. Params: url, optional sha256 (64 hex; "
                    "playback only on match), loops (default 3, 0=forever), "
                    "fps (0=clip header). action=status reports progress. "
                    "Display only.",
                    nullptr, opt);
    }
#endif
#if CONFIG_HOMEHUB_TUNNEL && !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // Offered only where app.c handles it: a BLE-only gadget has no network to scan.""")


# 7c. gnpe.stream command: HLS-like segmented streaming. The tunnel
# carries only a playlist URL; the dongle pulls GNPC segments over
# Wi-Fi into a ring buffer and plays while prefetching. Display only;
# playlist/segment validation lives in gnpe_face.c.
edit("esp32/main/app.c",
"""    char msg[128];
    snprintf(msg, sizeof(msg), "unsupported command: %s", command);""",
"""#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
    if (strcmp(command, "gnpe.stream") == 0) {
        cJSON *action = params ? cJSON_GetObjectItem(params, "action") : NULL;
        const char *act = cJSON_IsString(action) && action->valuestring
                              ? action->valuestring : "";
        if (strcmp(act, "status") == 0) {
            char diag[2048];
            gnpe_face_diag_json(diag, sizeof(diag));
            cJSON *result = cJSON_CreateObject();
            cJSON_AddBoolToObject(result, "ok", true);
            /* payload_json is parsed into payload by
             * wrap_result_json; a bare "status" field is dropped. */
            cJSON_AddStringToObject(result, "payload_json", diag);
            return result;
        }
        if (strcmp(act, "stop") == 0) {
            gnpe_face_stream_stop();
            cJSON *result = cJSON_CreateObject();
            cJSON_AddBoolToObject(result, "ok", true);
            return result;
        }
        cJSON *url = params ? cJSON_GetObjectItem(params, "url") : NULL;
        if (!cJSON_IsString(url) || !url->valuestring) {
            return command_error("missing_param", "url is required");
        }
        cJSON *lp = params ? cJSON_GetObjectItem(params, "loops") : NULL;
        cJSON *fps_j = params ? cJSON_GetObjectItem(params, "fps") : NULL;
        if (!gnpe_face_stream(url->valuestring,
                              cJSON_IsNumber(lp) ? lp->valueint : 1,
                              cJSON_IsNumber(fps_j) ? fps_j->valueint : 0)) {
            return command_error("bad_param",
                "gnpe.stream: check url (http/https playlist, <=512 "
                "chars, no userinfo), loops, fps; or a fetch/stream "
                "is already running");
        }
        cJSON *result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "ok", true);
        cJSON *payload = cJSON_AddObjectToObject(result, "payload");
        cJSON_AddStringToObject(payload, "status", "buffering");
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
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "url", string_param(nullptr));
        cJSON_AddItemToObject(opt, "action", string_param(nullptr));
        const char *ints[] = {"loops", "fps"};
        for (int i = 0; i < 2; i++) {
            cJSON *ip = cJSON_CreateObject();
            cJSON_AddStringToObject(ip, "type", "integer");
            cJSON_AddItemToObject(opt, ints[i], ip);
        }
        add_command(commands, "gnpe.stream",
                    "Stream 80x160 video to the GNPE display HLS-style: "
                    "url is an m3u8 playlist of GNPC segments (<=90 "
                    "frames each) on plain http/https hosting; the "
                    "dongle pulls segments into a ring buffer and "
                    "plays while prefetching. Playlist with "
                    "#EXT-X-ENDLIST is VOD (loops default 1, "
                    "0=forever); without it, live: new segments keep "
                    "playing until action=stop. fps 0=segment header. "
                    "action=status reports diagnostics (status, SSID, "
                    "channel, RSSI, rx KB/s, ring, underruns, heap). "
                    "Display only.",
                    nullptr, opt);
    }
#endif
#if CONFIG_HOMEHUB_TUNNEL && !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // Offered only where app.c handles it: a BLE-only gadget has no network to scan.""")

# 7e. gnpe.status command: read-only stream/Wi-Fi diagnostics over
# the tunnel (same payload as gnpe.stream action=status, usable
# while idle too). The result envelope forwards only
# ok/payload/error, so the diagnostics JSON rides in payload_json.
edit("esp32/main/app.c",
"""    char msg[128];
    snprintf(msg, sizeof(msg), "unsupported command: %s", command);""",
"""#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
    if (strcmp(command, "gnpe.status") == 0) {
        char diag[2048];
        gnpe_face_diag_json(diag, sizeof(diag));
        cJSON *result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "ok", true);
        cJSON_AddStringToObject(result, "payload_json", diag);
        return result;
    }
#endif
    char msg[128];
    snprintf(msg, sizeof(msg), "unsupported command: %s", command);""")
edit("esp32/main/noise_control.cpp",
"""#if CONFIG_HOMEHUB_TUNNEL && !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // Offered only where app.c handles it: a BLE-only gadget has no network to scan.""",
"""#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
    add_command(commands, "gnpe.status",
                "Read-only GNPE diagnostics: stream status, connected "
                "SSID, channel, RSSI dBm, recent rx KB/s, ring buffer "
                "fill/minimum, underruns, prefetch slots, heap/PSRAM, "
                "uptime. Same payload as gnpe.stream action=status. "
                "Display only; changes nothing.",
                nullptr, nullptr);
#endif
#if CONFIG_HOMEHUB_TUNNEL && !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // Offered only where app.c handles it: a BLE-only gadget has no network to scan.""")

# 7f. Join priority: the first saved network (the one wifi_connect
# named, kept first in NVS) is joined whenever a scan hears it,
# even when another saved network is stronger; only when it is out
# of range or its join fails does the strongest saved network in
# range take over, and that fallback join does not replace the
# priority (the list order is the person's choice, not a record of
# the last join). Measured 2026-12-31: wifi_connect back to the
# home AP, reboot, and a nearby phone tethering AP won on RSSI.
edit("esp32/main/app.c",
"""// Joins saved network k. The one joined goes first in the list, so it's tried
// first next time and its channel is the one saved. hidden: 1 or 0 when the""",
"""// Joins saved network k. The list order is the join priority (the first
// network is the one chosen, e.g. by wifi_connect), so a fallback join of
// another network does not move it first; only what the join learned (its
// kind, whether it is hidden) is saved, and the priority is restored after
// that save. hidden: 1 or 0 when the""")
edit("esp32/main/app.c",
"""    if ((k > 0 || now_hidden != net->hidden || learned || now_auth != net->auth)
        && !wifi_known_remember(net->ssid, net->password, now_auth, hidden < 0 ? -1 : now_hidden)) {
        ESP_LOGW(TAG, "failed to move %s first among the saved networks",
                 net->ssid);
    }""",
"""    if ((now_hidden != net->hidden || learned || now_auth != net->auth)
        && wifi_known_remember(net->ssid, net->password, now_auth, hidden < 0 ? -1 : now_hidden)) {
        // Saving moved it first; put the priority network back first.
        const wifi_known_net_t *first = &list->nets[0];
        if (k > 0 && !wifi_known_remember(first->ssid, first->password,
                                          first->auth, -1)) {
            ESP_LOGW(TAG, "failed to restore %s first among the saved networks",
                     first->ssid);
        }
    }""")
edit("esp32/main/app.c",
"""// Joins whichever saved network is in range: the first on its saved channel
// if it's there, else the ones a scan shows, strongest first, then any hidden""",
"""// Joins whichever saved network is in range: the first (the join priority)
// whenever it is heard, however weak another saved network's signal is
// beside it, else the ones a scan shows, strongest first, then any hidden""")
edit("esp32/main/app.c",
"""        if (n > 0 && seen[0].rssi >= WIFI_QUICK_MIN_RSSI) {""",
"""        if (n > 0) {
            // Heard on its saved channel: the priority network joins
            // without a full scan, at any RSSI. A failed join falls
            // through to the scan and its strongest fallback below.""")
edit("esp32/main/app.c",
"""            // The strongest saved network in the scan not yet tried.
            int best = -1;
            int left = 0;
            for (int i = 0; i < n; i++) {
                int k = find_saved_network(list, seen[i].ssid);
                if (k < 0 || tried[k]) continue;
                left++;
                if (best < 0 || seen[i].rssi > seen[best].rssi) best = i;
            }""",
"""            // The priority network (first saved) if the scan heard it
            // and it is not yet tried, at any RSSI; else the strongest
            // saved network in the scan not yet tried.
            int best = -1;
            int left = 0;
            for (int i = 0; i < n; i++) {
                int k = find_saved_network(list, seen[i].ssid);
                if (k < 0 || tried[k]) continue;
                left++;
                if (best < 0) { best = i; continue; }
                int bk = find_saved_network(list, seen[best].ssid);
                if (k == 0 && bk != 0) best = i;
                else if ((k == 0) == (bk == 0)
                         && seen[i].rssi > seen[best].rssi) best = i;
            }""")

# 7g. TEMPORARY fast_gcm profile counters (2027-01-01 measurement).
# CONFIG_HOMEHUB_FAST_GCM is enabled in the GNPE overlay (upstream
# defaults it on only for ESP32-C5 + PSRAM; the S3 has hardware AES
# and no GCM engine, so it qualifies). This section only adds
# counting to the SDK's main/fast_gcm.c wrap points: per route
# (0 = fast path, 1 = IDF fallback, which is also everything while
# the mode is OFF for the A/B) and per inferred caller class,
# calls / payload bytes / microseconds. gnpe_face.c reads the
# counters into the gnpe.status "gcm" object and takes the serial
# >gcm_mode= / >gcm_prof_reset commands. Remove this whole section
# plus those gnpe_face.c hooks after measuring; keep or drop the
# overlay line based on the result. 32-bit counters wrap at about
# 4 GB of payload / 71 minutes of accumulated GCM time; reset
# before a measurement run.
edit("esp32/main/fast_gcm.c",
"""#include "esp_heap_caps.h"
#include "esp_log.h\"""",
"""#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"  // GNPE TEMP profile (apply section 7g)""")
edit("esp32/main/fast_gcm.c",
"""static atomic_uint s_fast, s_fallback;
""",
"""static atomic_uint s_fast, s_fallback;

/* GNPE TEMP profile (2027-01-01; remove with apply section 7g and
 * the gnpe_face.c diag/serial hooks). Class is inferred at this
 * layer, the only place both routes are visible:
 *   0: 256-bit key            (Noise transport; a TLS AES-256
 *                              suite would land here too)
 *   1: 128-bit key, AAD 13    (TLS 1.2 record additional data)
 *   2: 128-bit key, other AAD (QUIC packet header as AAD)
 *   3: anything else
 * Bytes are payload length (AAD not counted). Time wraps the route
 * call only; the self-test's direct calls are not counted, and a
 * fast-path NOT_STARTED attempt that falls back counts only as
 * fallback. [route][class][calls, bytes, us]. */
static atomic_uint s_gnpe_gcm[2][4][3];
static int gnpe_gcm_class(const esp_gcm_context *ctx, size_t aad_len) {
    if (!ctx) return 3;
    if (ctx->aes_ctx.key_bytes == 32) return 0;
    if (ctx->aes_ctx.key_bytes == 16) return aad_len == 13 ? 1 : 2;
    return 3;
}
static void gnpe_gcm_record(int route, int cls, size_t length, int64_t t0) {
    int64_t dt = esp_timer_get_time() - t0;
    atomic_fetch_add(&s_gnpe_gcm[route][cls][0], 1);
    atomic_fetch_add(&s_gnpe_gcm[route][cls][1], (unsigned)length);
    if (dt > 0) atomic_fetch_add(&s_gnpe_gcm[route][cls][2], (unsigned)dt);
}
void gnpe_fastgcm_profile(unsigned out[2][4][3]) {
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 4; c++)
            for (int k = 0; k < 3; k++)
                out[r][c][k] = atomic_load(&s_gnpe_gcm[r][c][k]);
}
void gnpe_fastgcm_profile_reset(void) {
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 4; c++)
            for (int k = 0; k < 3; k++)
                atomic_store(&s_gnpe_gcm[r][c][k], 0);
}
""")
edit("esp32/main/fast_gcm.c",
"""    if (ctx && iv && tag && tag_len >= 4 && tag_len <= 16 && use_fast(iv_len)
        && (aad_len == 0 || aad) && (length == 0 || (input && output))) {
        uint8_t full[16];
        int rc = fast_gcm(ctx, mode, length, iv, aad, aad_len, input, output, full);
        if (rc == 0) {
            memcpy(tag, full, tag_len);
            atomic_fetch_add(&s_fast, 1);
            return 0;
        }
        if (rc != FAST_GCM_NOT_STARTED) return rc;   // output written: see fast_gcm()
    }
    atomic_fetch_add(&s_fallback, 1);
    return __real_esp_aes_gcm_crypt_and_tag(ctx, mode, length, iv, iv_len, aad, aad_len,
                                            input, output, tag_len, tag);""",
"""    int cls = gnpe_gcm_class(ctx, aad_len);   // GNPE TEMP profile (7g)
    if (ctx && iv && tag && tag_len >= 4 && tag_len <= 16 && use_fast(iv_len)
        && (aad_len == 0 || aad) && (length == 0 || (input && output))) {
        uint8_t full[16];
        int64_t t0 = esp_timer_get_time();
        int rc = fast_gcm(ctx, mode, length, iv, aad, aad_len, input, output, full);
        if (rc == 0) {
            gnpe_gcm_record(0, cls, length, t0);
            memcpy(tag, full, tag_len);
            atomic_fetch_add(&s_fast, 1);
            return 0;
        }
        if (rc != FAST_GCM_NOT_STARTED) {   // output written: see fast_gcm()
            gnpe_gcm_record(0, cls, length, t0);
            return rc;
        }
    }
    atomic_fetch_add(&s_fallback, 1);
    int64_t t0 = esp_timer_get_time();
    int rc = __real_esp_aes_gcm_crypt_and_tag(ctx, mode, length, iv, iv_len, aad, aad_len,
                                              input, output, tag_len, tag);
    gnpe_gcm_record(1, cls, length, t0);
    return rc;""")
edit("esp32/main/fast_gcm.c",
"""    if (ctx && iv && tag && tag_len >= 4 && tag_len <= 16 && use_fast(iv_len)
        && (aad_len == 0 || aad) && (length == 0 || (input && output))) {
        uint8_t check[16];
        int rc = fast_gcm(ctx, ESP_AES_DECRYPT, length, iv, aad, aad_len, input, output, check);
        if (rc == 0) {
            atomic_fetch_add(&s_fast, 1);""",
"""    int cls = gnpe_gcm_class(ctx, aad_len);   // GNPE TEMP profile (7g)
    if (ctx && iv && tag && tag_len >= 4 && tag_len <= 16 && use_fast(iv_len)
        && (aad_len == 0 || aad) && (length == 0 || (input && output))) {
        uint8_t check[16];
        int64_t t0 = esp_timer_get_time();
        int rc = fast_gcm(ctx, ESP_AES_DECRYPT, length, iv, aad, aad_len, input, output, check);
        if (rc == 0) {
            gnpe_gcm_record(0, cls, length, t0);
            atomic_fetch_add(&s_fast, 1);""")
edit("esp32/main/fast_gcm.c",
"""void fast_gcm_set_table_psram(bool psram) {
    s_g8_caps = MALLOC_CAP_8BIT | (psram ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL);
    for (int i = 0; i < CACHE_ENTRIES; i++) {
        heap_caps_free(s_cache[i].g8);
        s_cache[i].g8 = NULL;
    }
    s_g8_count = 0;
}
""",
"""void fast_gcm_set_table_psram(bool psram) {
    s_g8_caps = MALLOC_CAP_8BIT | (psram ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL);
    for (int i = 0; i < CACHE_ENTRIES; i++) {
        heap_caps_free(s_cache[i].g8);
        s_cache[i].g8 = NULL;
    }
    s_g8_count = 0;
}

/* GNPE TEMP diag (2027-01-01; remove with apply section 7g):
 * allocated 8-bit table count and their placement, for the
 * gnpe.status g8_tables / g8_psram fields. */
void gnpe_fastgcm_table_info(int *count, int *psram) {
    if (count) *count = s_g8_count;
    if (psram) *psram = (s_g8_caps & MALLOC_CAP_SPIRAM) != 0;
}
""")
edit("esp32/main/fast_gcm.c",
"""        if (rc != FAST_GCM_NOT_STARTED) return rc;   // output written: see fast_gcm()
    }
    atomic_fetch_add(&s_fallback, 1);
    return __real_esp_aes_gcm_auth_decrypt(ctx, length, iv, iv_len, aad, aad_len, tag, tag_len,
                                           input, output);""",
"""        if (rc != FAST_GCM_NOT_STARTED) {   // output written: see fast_gcm()
            gnpe_gcm_record(0, cls, length, t0);
            return rc;
        }
    }
    atomic_fetch_add(&s_fallback, 1);
    int64_t t0 = esp_timer_get_time();
    int rc = __real_esp_aes_gcm_auth_decrypt(ctx, length, iv, iv_len, aad, aad_len, tag, tag_len,
                                             input, output);
    gnpe_gcm_record(1, cls, length, t0);
    return rc;""")

# 7d. Serial-console Wi-Fi provisioning and stream control:
# >wifi_add={...} / >wifi_list / >wifi_forget={...} and
# >stream=<url> / >stream_stop / >stream_status on the wired
# console, the same physical-access trust as >sdk_token=. The
# parsing/saving lives in gnpe_face.c
# (gnpe_serial_console_command); this only hooks the stock console
# dispatch, guarded to this backend.
edit("esp32/main/sdk_token_console.c",
"""#include "sdk_token_console.h"
""",
"""#include "sdk_token_console.h"
#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
#include "gnpe_face.h"
#endif
""")
edit("esp32/main/sdk_token_console.c",
"""    if (proxy_command(line)) return true;
""",
"""    if (proxy_command(line)) return true;
#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
    if (gnpe_serial_console_command(line)) return true;
#endif
""")
# No silent failures on this console: a '>' line nothing claimed
# (a typo'd command) and a line too long for the reader both get
# an answer in the same @<cmd> {"ok":false,"error":...} shape as
# the GNPE commands. The line itself is never echoed back (it may
# carry a token, a password or a signed URL).
edit("esp32/main/sdk_token_console.c",
"""    if (strncmp(line, COMMAND, strlen(COMMAND)) != 0) return false;
""",
"""    if (strncmp(line, COMMAND, strlen(COMMAND)) != 0) {
#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735 && !CONFIG_MUSE_WASM_APPS && !CONFIG_MUSE_AVATAR_SYNC
        printf("@unknown {\\"ok\\":false,\\"error\\":\\"unknown_command\\"}\\n");
        fflush(stdout);
        return true;
#else
        return false;
#endif
    }
""")
edit("esp32/main/sdk_token_console.c",
"""    if (!r->overflow && r->buf[0] == '>' && !muse_local_press_console(r->buf + 1)) sdk_token_console_command(r->buf + 1);
""",
"""    if (r->overflow && r->buf[0] == '>') {
#if CONFIG_HOMEHUB_LED_BACKEND_GNPE_ST7735
        printf("@unknown {\\"ok\\":false,\\"error\\":\\"line_too_long\\"}\\n");
        fflush(stdout);
#endif
    } else if (!r->overflow && r->buf[0] == '>' && !muse_local_press_console(r->buf + 1)) sdk_token_console_command(r->buf + 1);
""")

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
