/* The K10 as the deck's network gateway.
 *
 *   time     internet time (SNTP, pool.ntp.org) once Wi-Fi is up. The K10
 *            becomes the deck's clock and shares it with linked boards.
 *            timezone +7 / timezone -5:30 sets the offset (saved).
 *   web      a read-only status page on http://<k10-ip>/ and the same data
 *            as JSON on /status.json. "web on" (saved), off by default.
 *   passwd   the deck password that telnet asks for. Stored as a salted,
 *            stretched SHA-256 hash in the K10's flash, never as text.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/sha256.h"
#include "nvs.h"

#include "deck.h"
#include "deck_link.h"
#include "deck_port.h"
#include "k10_board.h"

#define PW_ROUNDS 2000
#define SNAPSHOT_MS 1000u

static int16_t tz_min = 420; /* UTC+7 until set */
static volatile bool time_synced;
static bool sntp_started, web_on;
static httpd_handle_t httpd;
static SemaphoreHandle_t snap_lock;
static char snap_html[2304], snap_json[1024];
static uint32_t last_snap_ms;

/* ------------------------------------------------------------ settings */

static nvs_handle_t open_nvs(nvs_open_mode_t mode)
{
    nvs_handle_t h = 0;
    return nvs_open("deck", mode, &h) == ESP_OK ? h : 0;
}

/* ------------------------------------------------------------ password */

static void pw_hash(const uint8_t salt[16], const char *pw, uint8_t out[32])
{
    mbedtls_sha256_context c;
    uint8_t d[32];
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, salt, 16);
    mbedtls_sha256_update(&c, (const uint8_t *)pw, strlen(pw));
    mbedtls_sha256_finish(&c, d);
    for (int i = 1; i < PW_ROUNDS; i++) { /* slows down guessing from a copied hash */
        mbedtls_sha256_starts(&c, 0);
        mbedtls_sha256_update(&c, d, 32);
        mbedtls_sha256_update(&c, salt, 16);
        mbedtls_sha256_finish(&c, d);
    }
    mbedtls_sha256_free(&c);
    memcpy(out, d, 32);
}

/* The salt and hash are kept in RAM too, so checking a password never
 * reads flash: the web server's task has its stack in PSRAM, and such
 * tasks must not touch flash. */
static uint8_t pw_salt_ram[16], pw_hash_ram[32];
static volatile bool pw_have;

static void pw_load(void)
{
    size_t sl = sizeof pw_salt_ram, hl = sizeof pw_hash_ram;
    nvs_handle_t h = open_nvs(NVS_READONLY);
    pw_have = h != 0 && nvs_get_blob(h, "pw_salt", pw_salt_ram, &sl) == ESP_OK &&
              nvs_get_blob(h, "pw_hash", pw_hash_ram, &hl) == ESP_OK && sl == 16 && hl == 32;
    if (h != 0) {
        nvs_close(h);
    }
}

bool k10_pw_exists(void) { return pw_have; }

bool k10_pw_check(const char *pw)
{
    uint8_t got[32];
    if (!pw_have) {
        return false;
    }
    pw_hash(pw_salt_ram, pw, got);
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) {
        diff |= (uint8_t)(got[i] ^ pw_hash_ram[i]); /* same time whatever matches */
    }
    return diff == 0;
}

static bool pw_set(const char *pw)
{
    nvs_handle_t h = open_nvs(NVS_READWRITE);
    if (h == 0) {
        return false;
    }
    if (pw == NULL) {
        nvs_erase_key(h, "pw_hash");
        nvs_erase_key(h, "pw_salt");
    } else {
        uint8_t salt[16], hash[32];
        esp_fill_random(salt, sizeof salt);
        pw_hash(salt, pw, hash);
        nvs_set_blob(h, "pw_salt", salt, sizeof salt);
        nvs_set_blob(h, "pw_hash", hash, sizeof hash);
    }
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    pw_load();
    return ok;
}

static void cmd_passwd(int argc, char **argv)
{
    if (deck_link_in_remote_cmd()) {
        deck_puts("passwd: only from the K10's own console or a logged-in telnet\r\n");
        return;
    }
    if (argc == 2 && strcmp(argv[1], "off") == 0) {
        pw_set(NULL);
        k10_telnet_off();
        deck_puts("password removed, telnet off\r\n");
        return;
    }
    if (argc != 2 || strlen(argv[1]) < 6) {
        deck_printf("usage: passwd <password, 6+ characters> | passwd off\r\n (%s)\r\n",
                    k10_pw_exists() ? "a password is set" : "no password set");
        return;
    }
    deck_puts(pw_set(argv[1]) ? "password set\r\n" : "passwd: could not save\r\n");
    memset(argv[1], '*', strlen(argv[1])); /* don't leave it in the line buffer */
}

/* ---------------------------------------------------------------- time */

static void on_sync(struct timeval *tv)
{
    (void)tv;
    time_synced = true; /* picked up by the main loop */
}

static void cmd_timezone(int argc, char **argv)
{
    if (argc == 2) {
        int h = 0, m = 0;
        char sign = argv[1][0];
        const char *p = (sign == '+' || sign == '-') ? argv[1] + 1 : argv[1];
        if (sscanf(p, "%d:%d", &h, &m) < 1 || h > 14 || m >= 60) {
            deck_puts("usage: timezone +7 | -5 | +5:30\r\n");
            return;
        }
        tz_min = (int16_t)((sign == '-' ? -1 : 1) * (h * 60 + m));
        nvs_handle_t nh = open_nvs(NVS_READWRITE);
        if (nh != 0) {
            nvs_set_i16(nh, "tz_min", tz_min);
            nvs_commit(nh);
            nvs_close(nh);
        }
        uint32_t now;
        if (deck_time_get(&now, NULL)) {
            deck_time_set(now, tz_min, deck_time_authoritative());
        }
    }
    char t[40];
    deck_time_format(t, sizeof t);
    deck_printf("timezone UTC%+d:%02d, %s\r\n", tz_min / 60, (tz_min < 0 ? -tz_min : tz_min) % 60, t);
}

/* ----------------------------------------------------------------- web */

static void esc(char *out, size_t len, const char *in) /* HTML-escape text from outside */
{
    size_t o = 0;
    for (; *in != '\0' && o + 7 < len; in++) {
        const char *r = NULL;
        switch (*in) {
        case '<': r = "&lt;"; break;
        case '>': r = "&gt;"; break;
        case '&': r = "&amp;"; break;
        case '"': r = "&quot;"; break;
        case '\'': r = "&#39;"; break;
        default: break;
        }
        if (r != NULL) {
            o += (size_t)snprintf(out + o, len - o, "%s", r);
        } else if ((unsigned char)*in >= 32) {
            out[o++] = *in;
        }
    }
    out[o] = '\0';
}

static void json_str(char *out, size_t len, const char *in) /* JSON-escape */
{
    size_t o = 0;
    for (; *in != '\0' && o + 7 < len; in++) {
        unsigned char ch = (unsigned char)*in;
        if (ch == '"' || ch == '\\') {
            out[o++] = '\\';
            out[o++] = (char)ch;
        } else if (ch < 32) {
            o += (size_t)snprintf(out + o, len - o, "\\u%04x", ch);
        } else {
            out[o++] = (char)ch;
        }
    }
    out[o] = '\0';
}

/* Built in the main loop once a second, so the web server task only copies. */
static void build_snapshot(void)
{
    char t[40], ip[16] = "-", ssid_raw[33] = "", ssid[100], peer[100], peer_j[80], telem[200], telem_j[160], ssid_j[80];
    int rssi = 0;
    deck_time_format(t, sizeof t);
    k10_wifi_ip(ip, sizeof ip);
    wifi_ap_record_t ap;
    if (k10_wifi_connected() && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        snprintf(ssid_raw, sizeof ssid_raw, "%s", (const char *)ap.ssid);
        rssi = ap.rssi;
    }
    const deck_link_status_t *ls = deck_link_status();
    const deck_app_t *app = deck_app_current();
    esc(ssid, sizeof ssid, ssid_raw);
    esc(peer, sizeof peer, ls->up ? ls->peer_board : "none");
    esc(telem, sizeof telem, ls->peer_telem);
    json_str(ssid_j, sizeof ssid_j, ssid_raw);
    json_str(peer_j, sizeof peer_j, ls->up ? ls->peer_board : "");
    json_str(telem_j, sizeof telem_j, ls->peer_telem);
    k10_env_t e;
    k10_env_get(&e);
    char env_h[96] = "-", env_j[160] = "null";
    if (e.th_ok || e.light_ok || e.accel_ok) {
        snprintf(env_h, sizeof env_h, "%.1f &deg;C, %.0f%% RH, %.0f lux, %s%s", e.temp_c, e.rh, e.lux, e.pose,
                 e.moving ? ", moving" : "");
        snprintf(env_j, sizeof env_j,
                 "{\"temp_c\":%.1f,\"rh\":%.0f,\"lux\":%.0f,\"g\":[%.2f,%.2f,%.2f],\"pose\":\"%s\",\"moving\":%s}",
                 e.temp_c, e.rh, e.lux, e.gx, e.gy, e.gz, e.pose, e.moving ? "true" : "false");
    }
    unsigned long up = (unsigned long)(deck_port_millis() / 1000u);
    unsigned long heap = (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024u);
    unsigned long psram = (unsigned long)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024u);

    xSemaphoreTake(snap_lock, portMAX_DELAY);
    snprintf(snap_html, sizeof snap_html,
             "<!DOCTYPE html><html><head><meta charset=utf-8><meta http-equiv=refresh content=5>"
             "<meta name=viewport content='width=device-width'><title>DeckOS K10</title>"
             "<style>body{background:#000;color:#0f0;font:15px monospace;margin:2em}"
             "td{padding:2px 14px 2px 0}h1{font-size:18px}.d{color:#070}</style></head><body>"
             "<h1>DeckOS %s &middot; UNIHIKER K10</h1><table>"
             "<tr><td class=d>time</td><td>%s</td></tr>"
             "<tr><td class=d>uptime</td><td>%lus</td></tr>"
             "<tr><td class=d>app</td><td>%s</td></tr>"
             "<tr><td class=d>loop</td><td>%lu/s, max tick %lu us</td></tr>"
             "<tr><td class=d>memory</td><td>%lu KB internal, %lu KB PSRAM free</td></tr>"
             "<tr><td class=d>sensors</td><td>%s</td></tr>"
             "<tr><td class=d>wi-fi</td><td>%s, %s, %d dBm</td></tr>"
             "<tr><td class=d>link</td><td>%s over %s, rtt %lu ms</td></tr>"
             "<tr><td class=d>sentry</td><td>%s &middot; <a style=color:#0f0 href=/sentry>photos</a></td></tr>"
             "<tr><td class=d>peer</td><td>%s</td></tr>"
             "</table><p class=d>refreshes every 5 s &middot; <a style=color:#0a0 href=/status.json>json</a></p>"
             "</body></html>",
             DECK_VERSION, t, up, app != NULL ? app->name : "-", (unsigned long)deck_stats.loops_per_sec,
             (unsigned long)deck_stats.max_tick_us, heap, psram, env_h, ssid[0] ? ssid : "not connected", ip, rssi, peer,
             ls->attached ? ls->transport : "-", (unsigned long)ls->rtt_ms, k10_sentry_armed() ? "armed" : "off", telem[0] ? telem : "-");
    snprintf(snap_json, sizeof snap_json,
             "{\"board\":\"UNIHIKER K10\",\"deckos\":\"%s\",\"time\":\"%s\",\"uptime_s\":%lu,\"app\":\"%s\","
             "\"loops_per_s\":%lu,\"heap_kb\":%lu,\"psram_kb\":%lu,\"env\":%s,\"wifi\":{\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d},"
             "\"link\":{\"up\":%s,\"transport\":\"%s\",\"peer\":\"%s\",\"rtt_ms\":%lu,\"peer_telemetry\":\"%s\"},"
             "\"sentry\":{\"armed\":%s}}",
             DECK_VERSION, t, up, app != NULL ? app->name : "", (unsigned long)deck_stats.loops_per_sec, heap, psram,
             env_j, ssid_j, ip, rssi, ls->up ? "true" : "false", ls->attached ? ls->transport : "", peer_j,
             (unsigned long)ls->rtt_ms, telem_j, k10_sentry_armed() ? "true" : "false");
    xSemaphoreGive(snap_lock);
}

static esp_err_t send_snapshot(httpd_req_t *req, const char *type, const char *body)
{
    static char copy[2304];
    xSemaphoreTake(snap_lock, portMAX_DELAY);
    snprintf(copy, sizeof copy, "%s", body);
    xSemaphoreGive(snap_lock);
    httpd_resp_set_type(req, type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, copy);
}

static esp_err_t get_root(httpd_req_t *req) { return send_snapshot(req, "text/html", snap_html); }
static esp_err_t get_json(httpd_req_t *req) { return send_snapshot(req, "application/json", snap_json); }

static uint32_t web_retry_ms; /* after a failed start, wait before trying again */

static void web_start(void)
{
    if (httpd != NULL || (web_retry_ms != 0 && (int32_t)(deck_port_millis() - web_retry_ms) < 0)) {
        return;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_open_sockets = 3;
    cfg.core_id = 0;
    cfg.stack_size = 8192; /* the live photo encodes a JPEG on this task */
    cfg.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT; /* internal RAM is scarce */
    cfg.lru_purge_enable = true;
    esp_err_t err = httpd_start(&httpd, &cfg);
    if (err != ESP_OK) {
        httpd = NULL;
        web_retry_ms = deck_port_millis() + 30000u;
        deck_printf("web: could not start (%s), retrying in 30 s\r\n", esp_err_to_name(err));
        return;
    }
    web_retry_ms = 0;
    static const httpd_uri_t root = {.uri = "/", .method = HTTP_GET, .handler = get_root};
    static const httpd_uri_t json = {.uri = "/status.json", .method = HTTP_GET, .handler = get_json};
    httpd_register_uri_handler(httpd, &root);
    httpd_register_uri_handler(httpd, &json);
    k10_sentry_web(httpd);
}

static void web_stop(void)
{
    if (httpd != NULL) {
        httpd_stop(httpd);
        httpd = NULL;
    }
}

static void cmd_web(int argc, char **argv)
{
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        web_on = argv[1][1] == 'n';
        nvs_handle_t h = open_nvs(NVS_READWRITE);
        if (h != 0) {
            nvs_set_u8(h, "web", web_on);
            nvs_commit(h);
            nvs_close(h);
        }
        if (!web_on) {
            web_stop();
        }
    }
    char ip[16];
    if (web_on && k10_wifi_ip(ip, sizeof ip)) {
        deck_printf("web on: http://%s/\r\n", ip);
    } else {
        deck_printf("web %s\r\n", web_on ? "on, waiting for Wi-Fi" : "off");
    }
}

/* ---------------------------------------------------------- main loop */

void k10_gateway_poll(void)
{
    if (time_synced) {
        time_synced = false;
        bool first = !deck_time_authoritative();
        deck_time_set((uint32_t)time(NULL), tz_min, true);
        if (first) {
            char t[40];
            deck_time_format(t, sizeof t);
            deck_printf("time: %s\r\n", t);
        }
    }
    bool net = k10_wifi_connected();
    if (net && !sntp_started) {
        esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        cfg.sync_cb = on_sync;
        sntp_started = esp_netif_sntp_init(&cfg) == ESP_OK;
    }
    if (web_on && net) {
        web_start();
        uint32_t now = deck_port_millis();
        if (now - last_snap_ms >= SNAPSHOT_MS) {
            last_snap_ms = now;
            build_snapshot();
        }
    } else if (httpd != NULL && !net) {
        web_stop();
    }
}

static const deck_cmd_t gw_cmds[] = {
    {"passwd", "deck password for telnet: passwd <pw> | off", cmd_passwd},
    {"timezone", "timezone +7 | -5:30 (internet time offset)", cmd_timezone},
    {"web", "status page: web [on|off]", cmd_web},
};

void k10_gateway_init(void)
{
    snap_lock = xSemaphoreCreateMutex();
    pw_load();
    nvs_handle_t h = open_nvs(NVS_READONLY);
    if (h != 0) {
        uint8_t w = 0;
        nvs_get_i16(h, "tz_min", &tz_min);
        nvs_get_u8(h, "web", &w);
        web_on = w != 0;
        nvs_close(h);
    }
    snprintf(snap_html, sizeof snap_html, "starting");
    snprintf(snap_json, sizeof snap_json, "{}");
    deck_shell_register(gw_cmds, sizeof gw_cmds / sizeof gw_cmds[0]);
}
