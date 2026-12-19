/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */

#include "web_server.h"
#include "c6_link.h"
#include "config_parser.h"
#include "config_store.h"
#include "jsmn.h"
#include "uart_proto.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "WEB_SERVER";

extern const char _binary_index_html_start[];
extern const char _binary_index_html_end[];

// ── Small helpers ──────────────────────────────────────────────────────────

static void escape_json_string(const char *src, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0) return;
    size_t pos = 0;
    if (src) {
        for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
            const char *esc = NULL;
            char hex[7];
            switch (*p) {
                case '"':
                    esc = "\\\"";
                    break;
                case '\\':
                    esc = "\\\\";
                    break;
                case '\b':
                    esc = "\\b";
                    break;
                case '\f':
                    esc = "\\f";
                    break;
                case '\n':
                    esc = "\\n";
                    break;
                case '\r':
                    esc = "\\r";
                    break;
                case '\t':
                    esc = "\\t";
                    break;
                default:
                    if (*p < 0x20) {
                        snprintf(hex, sizeof(hex), "\\u%04x", (unsigned int)*p);
                        esc = hex;
                    }
                    break;
            }
            if (esc) {
                size_t n = strlen(esc);
                if (pos + n >= dst_cap) break;
                memcpy(dst + pos, esc, n);
                pos += n;
            } else {
                if (pos + 1 >= dst_cap) break;
                dst[pos++] = (char)*p;
            }
        }
    }
    dst[pos] = '\0';
}

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *body) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t send_json_error(httpd_req_t *req, const char *status, const char *err) {
    char esc[192];
    escape_json_string(err ? err : "error", esc, sizeof(esc));
    char buf[256];
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"err\":\"%s\"}", esc);
    return send_json(req, status, buf);
}

// Reads the full HTTP request body into a newly allocated NUL-terminated buffer.
// On failure, sends an HTTP error response and sets `*out_close = true` when the
// handler must return ESP_FAIL so esp_http_server closes the socket cleanly
// (e.g. unread body on 413, receive timeout, or socket error).
static char *read_req_body(httpd_req_t *req, size_t max_len, int *out_len, bool *out_close) {
    if (out_close) *out_close = false;
    if (req->content_len == 0) {
        send_json_error(req, "400 Bad Request", "empty_body");
        return NULL;
    }
    if (req->content_len > max_len) {
        send_json_error(req, "413 Payload Too Large", "body_too_large");
        if (out_close) *out_close = true;
        return NULL;
    }

    char *buf = (char *)malloc(req->content_len + 1);
    if (!buf) {
        send_json_error(req, "500 Internal Server Error", "oom");
        if (out_close) *out_close = true;
        return NULL;
    }

    size_t received = 0;
    int timeouts = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, buf + received, req->content_len - received);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= 2) {
                free(buf);
                send_json_error(req, "408 Request Timeout", "read_timeout");
                if (out_close) *out_close = true;
                return NULL;
            }
            continue;
        }
        if (r <= 0) {
            free(buf);
            if (out_close) *out_close = true;
            return NULL;
        }
        received += (size_t)r;
    }
    buf[received] = '\0';
    if (out_len) *out_len = (int)received;
    return buf;
}

static int tok_skip(const jsmntok_t *toks, int idx, int r) {
    int pending = 1;
    while (pending > 0 && idx < r) {
        pending += toks[idx].size;
        pending--;
        idx++;
    }
    return idx;
}

static bool tok_eq(const char *json, const jsmntok_t *t, const char *s) {
    int len = t->end - t->start;
    return (int)strlen(s) == len && strncmp(json + t->start, s, (size_t)len) == 0;
}

static bool tok_i64(const char *json, const jsmntok_t *t, int64_t *out) {
    if (t->type != JSMN_PRIMITIVE) return false;
    int len = t->end - t->start;
    if (len <= 0 || len >= 32) return false;
    char tmp[32];
    memcpy(tmp, json + t->start, (size_t)len);
    tmp[len] = '\0';
    if (tmp[0] != '-' && (tmp[0] < '0' || tmp[0] > '9')) return false;
    char *end = NULL;
    errno = 0;
    long long v = strtoll(tmp, &end, 10);
    if (errno != 0 || end != tmp + len) return false;
    *out = (int64_t)v;
    return true;
}

static void get_sta_ip_str(char *out, size_t len) {
    snprintf(out, len, "0.0.0.0");
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) return;
    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
        snprintf(out, len, IPSTR, IP2STR(&ip_info.ip));
    }
}

static int get_wifi_rssi(void) {
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        return (int)ap.rssi;
    }
    return 0;
}

// ── Route handlers ─────────────────────────────────────────────────────────

static esp_err_t handle_index(httpd_req_t *req) {
    size_t len = (size_t)(_binary_index_html_end - _binary_index_html_start);
    // EMBED_TXTFILES appends a trailing NUL byte; strip it from Content-Length.
    if (len > 0 && _binary_index_html_start[len - 1] == '\0') len--;
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, _binary_index_html_start, (ssize_t)len);
}

static esp_err_t handle_get_status(httpd_req_t *req) {
    c6_link_snapshot_t *snap = (c6_link_snapshot_t *)calloc(1, sizeof(c6_link_snapshot_t));
    char *c6_buf = (char *)malloc(UART_PROTO_MAX_LINE);
    char *resp = (char *)malloc(UART_PROTO_MAX_LINE + 512);
    if (!snap || !c6_buf || !resp) {
        free(snap);
        free(c6_buf);
        free(resp);
        return send_json_error(req, "500 Internal Server Error", "oom");
    }

    c6_link_get_snapshot(snap);

    const char *c6_json = "null";
    if (snap->has_status) {
        int n = uart_proto_build_status(c6_buf, UART_PROTO_MAX_LINE, &snap->status);
        if (n > 0) {
            if (c6_buf[n - 1] == '\n') c6_buf[n - 1] = '\0';
            c6_json = c6_buf;
        }
    }

    char ip_str[20];
    get_sta_ip_str(ip_str, sizeof(ip_str));
    int rssi = get_wifi_rssi();

    time_t now;
    struct tm ti;
    time(&now);
    localtime_r(&now, &ti);
    bool time_ok = ti.tm_year >= (2024 - 1900);
    char time_str[32] = "";
    if (time_ok) {
        strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &ti);
    }

    snprintf(resp, UART_PROTO_MAX_LINE + 512,
             "{\"c3\":{\"ip\":\"%s\",\"rssi\":%d,\"time_valid\":%s,\"time\":\"%s\","
             "\"c6_online\":%s,\"c6_age_s\":%" PRIu32 "},\"c6\":%s}",
             ip_str, rssi, time_ok ? "true" : "false", time_str,
             snap->c6_online ? "true" : "false", snap->last_rx_age_s, c6_json);

    esp_err_t err = send_json(req, "200 OK", resp);
    free(snap);
    free(c6_buf);
    free(resp);
    return err;
}

static esp_err_t handle_get_config(httpd_req_t *req) {
    char *buf = (char *)malloc(CONFIG_STORE_MAX_SIZE + 1);
    if (!buf) return send_json_error(req, "500 Internal Server Error", "oom");

    int len = config_store_get(buf, CONFIG_STORE_MAX_SIZE + 1);
    if (len < 0) {
        free(buf);
        return send_json_error(req, "500 Internal Server Error", "config_read_failed");
    }

    esp_err_t err = send_json(req, "200 OK", buf);
    free(buf);
    return err;
}

static esp_err_t handle_put_config(httpd_req_t *req) {
    int len = 0;
    bool close_sock = false;
    char *body = read_req_body(req, CONFIG_STORE_MAX_SIZE, &len, &close_sock);
    if (!body) return close_sock ? ESP_FAIL : ESP_OK;

    char err_msg[64] = {0};
    if (!config_store_set(body, len, err_msg, sizeof(err_msg))) {
        free(body);
        return send_json_error(req, "400 Bad Request", err_msg);
    }

    char c6_err[UART_PROTO_MAX_ERR_LEN] = {0};
    bool synced = c6_link_send_config(body, len, c6_err, sizeof(c6_err));
    free(body);

    if (synced) {
        // Refresh cached C6 status synchronously so the UI sees matched devices right away.
        c6_link_refresh_status(NULL, 0);
        return send_json(req, "200 OK", "{\"ok\":true,\"c6_synced\":true}");
    }

    char esc_warn[192];
    escape_json_string(c6_err[0] ? c6_err : "c6_offline", esc_warn, sizeof(esc_warn));
    char resp[256];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"c6_synced\":false,\"warning\":\"%s\"}", esc_warn);
    return send_json(req, "200 OK", resp);
}

static esp_err_t handle_post_permit_join(httpd_req_t *req) {
    int len = 0;
    bool close_sock = false;
    char *body = read_req_body(req, 256, &len, &close_sock);
    if (!body) return close_sock ? ESP_FAIL : ESP_OK;

    jsmntok_t toks[16];
    jsmn_parser p;
    jsmn_init(&p);
    int r = jsmn_parse(&p, body, (size_t)len, toks, 16);
    if (r < 1 || toks[0].type != JSMN_OBJECT) {
        free(body);
        return send_json_error(req, "400 Bad Request", "invalid_json");
    }

    bool have_sec = false;
    uint8_t seconds = 0;
    int idx = 1;
    for (int f = 0; f < toks[0].size && idx + 1 < r; f++) {
        if (toks[idx].type == JSMN_STRING && toks[idx].size == 1 && tok_eq(body, &toks[idx], "seconds")) {
            int64_t v = 0;
            if (tok_i64(body, &toks[idx + 1], &v) && v >= 0 && v <= 254) {
                seconds = (uint8_t)v;
                have_sec = true;
            }
        }
        idx = tok_skip(toks, idx, r);
    }
    free(body);

    if (!have_sec) {
        return send_json_error(req, "400 Bad Request", "invalid_seconds");
    }

    char err_msg[UART_PROTO_MAX_ERR_LEN] = {0};
    if (!c6_link_permit_join(seconds, err_msg, sizeof(err_msg))) {
        return send_json_error(req, "502 Bad Gateway", err_msg);
    }
    c6_link_refresh_status(NULL, 0);
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t handle_post_override(httpd_req_t *req) {
    int len = 0;
    bool close_sock = false;
    char *body = read_req_body(req, 256, &len, &close_sock);
    if (!body) return close_sock ? ESP_FAIL : ESP_OK;

    jsmntok_t toks[24];
    jsmn_parser p;
    jsmn_init(&p);
    int r = jsmn_parse(&p, body, (size_t)len, toks, 24);
    if (r < 1 || toks[0].type != JSMN_OBJECT) {
        free(body);
        return send_json_error(req, "400 Bad Request", "invalid_json");
    }

    bool have_ieee = false;
    bool all = false;
    uint8_t ieee[8] = {0};
    bool have_mode = false;
    uart_override_mode_t mode = UART_OVERRIDE_AUTO;
    bool have_temp = false;
    int16_t temp = 0;

    int idx = 1;
    for (int f = 0; f < toks[0].size && idx + 1 < r; f++) {
        if (toks[idx].type == JSMN_STRING && toks[idx].size == 1) {
            const jsmntok_t *k = &toks[idx];
            const jsmntok_t *v = &toks[idx + 1];
            if (tok_eq(body, k, "ieee") && v->type == JSMN_STRING) {
                if (tok_eq(body, v, "all")) {
                    all = true;
                    have_ieee = true;
                } else {
                    int n = v->end - v->start;
                    char tmp[32];
                    if (n > 0 && n < (int)sizeof(tmp)) {
                        memcpy(tmp, body + v->start, (size_t)n);
                        tmp[n] = '\0';
                        if (config_parse_ieee(tmp, ieee)) {
                            all = false;
                            have_ieee = true;
                        }
                    }
                }
            } else if (tok_eq(body, k, "mode") && v->type == JSMN_STRING) {
                if (tok_eq(body, v, "auto")) {
                    mode = UART_OVERRIDE_AUTO;
                    have_mode = true;
                } else if (tok_eq(body, v, "high")) {
                    mode = UART_OVERRIDE_HIGH;
                    have_mode = true;
                } else if (tok_eq(body, v, "low")) {
                    mode = UART_OVERRIDE_LOW;
                    have_mode = true;
                } else if (tok_eq(body, v, "temp")) {
                    mode = UART_OVERRIDE_TEMP;
                    have_mode = true;
                }
            } else if (tok_eq(body, k, "temp")) {
                int64_t t = 0;
                if (tok_i64(body, v, &t) && t >= TEMP_MIN_CENTI && t <= TEMP_MAX_CENTI) {
                    temp = (int16_t)t;
                    have_temp = true;
                }
            }
        }
        idx = tok_skip(toks, idx, r);
    }
    free(body);

    if (!have_ieee || !have_mode || (mode == UART_OVERRIDE_TEMP && !have_temp)) {
        return send_json_error(req, "400 Bad Request", "invalid_override");
    }

    char err_msg[UART_PROTO_MAX_ERR_LEN] = {0};
    if (!c6_link_override(all, all ? NULL : ieee, mode, temp, err_msg, sizeof(err_msg))) {
        return send_json_error(req, "502 Bad Gateway", err_msg);
    }
    c6_link_refresh_status(NULL, 0);
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t handle_post_sync(httpd_req_t *req) {
    c6_link_trigger_full_sync();
    return send_json(req, "200 OK", "{\"ok\":true}");
}

// ── Server startup ─────────────────────────────────────────────────────────

void web_server_start(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = CONFIG_COMPANION_HTTP_PORT;
    cfg.stack_size = 6144;
    cfg.max_uri_handlers = 8;
    cfg.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));

    static const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = handle_index},
        {.uri = "/api/status", .method = HTTP_GET, .handler = handle_get_status},
        {.uri = "/api/config", .method = HTTP_GET, .handler = handle_get_config},
        {.uri = "/api/config", .method = HTTP_PUT, .handler = handle_put_config},
        {.uri = "/api/permit_join", .method = HTTP_POST, .handler = handle_post_permit_join},
        {.uri = "/api/override", .method = HTTP_POST, .handler = handle_post_override},
        {.uri = "/api/sync", .method = HTTP_POST, .handler = handle_post_sync},
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &routes[i]));
    }

    ESP_LOGI(TAG, "HTTP server listening on port %d", CONFIG_COMPANION_HTTP_PORT);
}
