/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */

#include "uart_proto.h"
#include "app_log.h"
#include "jsmn.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "UART_PROTO";

#define MAX_PROTO_TOK 1024

// ── Bounds-checked string builder ──────────────────────────────────────────

typedef struct {
    char *buf;
    size_t cap;
    size_t pos;
    bool overflow;
} buf_writer_t;

static void bw_init(buf_writer_t *w, char *buf, size_t cap) {
    w->buf = buf;
    w->cap = cap;
    w->pos = 0;
    w->overflow = (buf == NULL || cap == 0);
    if (!w->overflow) w->buf[0] = '\0';
}

static void bw_putc(buf_writer_t *w, char c) {
    if (w->overflow) return;
    if (w->cap - w->pos <= 1) {
        w->overflow = true;
        return;
    }
    w->buf[w->pos++] = c;
    w->buf[w->pos] = '\0';
}

static void bw_puts(buf_writer_t *w, const char *s) {
    if (w->overflow || !s) return;
    size_t n = strlen(s);
    if (n >= w->cap - w->pos) {
        w->overflow = true;
        return;
    }
    memcpy(w->buf + w->pos, s, n);
    w->pos += n;
    w->buf[w->pos] = '\0';
}

static void bw_printf(buf_writer_t *w, const char *fmt, ...) {
    if (w->overflow) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(w->buf + w->pos, w->cap - w->pos, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= w->cap - w->pos) {
        w->overflow = true;
        return;
    }
    w->pos += (size_t)n;
}

static void bw_json_str(buf_writer_t *w, const char *s) {
    bw_putc(w, '"');
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
                case '"':
                    bw_puts(w, "\\\"");
                    break;
                case '\\':
                    bw_puts(w, "\\\\");
                    break;
                case '\b':
                    bw_puts(w, "\\b");
                    break;
                case '\f':
                    bw_puts(w, "\\f");
                    break;
                case '\n':
                    bw_puts(w, "\\n");
                    break;
                case '\r':
                    bw_puts(w, "\\r");
                    break;
                case '\t':
                    bw_puts(w, "\\t");
                    break;
                default:
                    if (*p < 0x20) {
                        bw_printf(w, "\\u%04x", (unsigned int)*p);
                    } else {
                        bw_putc(w, (char)*p);
                    }
                    break;
            }
        }
    }
    bw_putc(w, '"');
}

static int bw_finish_line(buf_writer_t *w) {
    bw_putc(w, '\n');
    if (w->overflow) return -1;
    return (int)w->pos;
}

// ── jsmn helpers ───────────────────────────────────────────────────────────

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

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Copies and unescapes a JSON string token into `out` (including \uXXXX BMP escapes).
static void tok_unescape_str(const char *json, const jsmntok_t *t, char *out, size_t out_len) {
    if (!out || out_len == 0) return;
    size_t dst = 0;
    for (int i = t->start; i < t->end && dst + 1 < out_len; i++) {
        char c = json[i];
        if (c == '\\' && i + 1 < t->end) {
            i++;
            switch (json[i]) {
                case '"':
                    out[dst++] = '"';
                    break;
                case '\\':
                    out[dst++] = '\\';
                    break;
                case '/':
                    out[dst++] = '/';
                    break;
                case 'b':
                    out[dst++] = '\b';
                    break;
                case 'f':
                    out[dst++] = '\f';
                    break;
                case 'n':
                    out[dst++] = '\n';
                    break;
                case 'r':
                    out[dst++] = '\r';
                    break;
                case 't':
                    out[dst++] = '\t';
                    break;
                case 'u':
                    if (i + 4 < t->end) {
                        int h0 = hex_val(json[i + 1]);
                        int h1 = hex_val(json[i + 2]);
                        int h2 = hex_val(json[i + 3]);
                        int h3 = hex_val(json[i + 4]);
                        if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                            unsigned int cp = (unsigned int)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                            i += 4;
                            if (cp == 0) {
                                // Skip embedded NUL to avoid truncating C strings prematurely
                            } else if (cp < 0x80) {
                                out[dst++] = (char)cp;
                            } else if (cp < 0x800) {
                                if (dst + 2 < out_len) {
                                    out[dst++] = (char)(0xC0 | (cp >> 6));
                                    out[dst++] = (char)(0x80 | (cp & 0x3F));
                                } else {
                                    i = t->end; // stop cleanly without partial UTF-8 sequence
                                }
                            } else {
                                if (dst + 3 < out_len) {
                                    out[dst++] = (char)(0xE0 | (cp >> 12));
                                    out[dst++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                                    out[dst++] = (char)(0x80 | (cp & 0x3F));
                                } else {
                                    i = t->end;
                                }
                            }
                            break;
                        }
                    }
                    out[dst++] = 'u';
                    break;
                default:
                    out[dst++] = json[i];
                    break;
            }
        } else {
            out[dst++] = c;
        }
    }
    out[dst] = '\0';
}

static bool tok_parse_i64(const char *json, const jsmntok_t *t, int64_t *out) {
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

static bool tok_parse_u32(const char *json, const jsmntok_t *t, uint32_t *out) {
    int64_t v = 0;
    if (!tok_parse_i64(json, t, &v) || v < 0 || v > (int64_t)UINT32_MAX) return false;
    *out = (uint32_t)v;
    return true;
}

static bool tok_parse_u16_hex_or_dec(const char *json, const jsmntok_t *t, uint16_t *out) {
    if (t->type != JSMN_STRING && t->type != JSMN_PRIMITIVE) return false;
    int len = t->end - t->start;
    if (len <= 0 || len >= 16) return false;
    char tmp[16];
    memcpy(tmp, json + t->start, (size_t)len);
    tmp[len] = '\0';

    // Reject signs, leading whitespace, and octal ambiguity by checking prefix explicitly.
    if (tmp[0] < '0' || tmp[0] > '9') return false;
    int base = 10;
    const char *digits = tmp;
    if (len >= 2 && tmp[0] == '0' && (tmp[1] == 'x' || tmp[1] == 'X')) {
        if (len < 3) return false;
        base = 16;
        digits = tmp + 2;
        for (const char *p = digits; *p; p++) {
            if (hex_val(*p) < 0) return false;
        }
    } else {
        for (const char *p = digits; *p; p++) {
            if (*p < '0' || *p > '9') return false;
        }
    }

    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(digits, &end, base);
    if (errno != 0 || *end != '\0' || v > 0xFFFFUL) return false;
    *out = (uint16_t)v;
    return true;
}

static bool tok_parse_bool(const char *json, const jsmntok_t *t, bool *out) {
    if (t->type != JSMN_PRIMITIVE) return false;
    if (tok_eq(json, t, "true")) {
        *out = true;
        return true;
    }
    if (tok_eq(json, t, "false")) {
        *out = false;
        return true;
    }
    return false;
}

static bool tok_is_null(const char *json, const jsmntok_t *t) {
    return t->type == JSMN_PRIMITIVE && tok_eq(json, t, "null");
}

static int trim_line_len(const char *line, int len) {
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        len--;
    }
    return len;
}

static jsmntok_t *tokenize_object(const char *json, int len, int *out_count) {
    // Reject embedded NUL bytes, which would cause jsmn to stop parsing early.
    if (memchr(json, '\0', (size_t)len) != NULL) return NULL;

    jsmn_parser p;
    jsmn_init(&p);
    int needed = jsmn_parse(&p, json, (size_t)len, NULL, 0);
    if (needed < 1 || needed > MAX_PROTO_TOK) {
        APP_LOGW(TAG, "JSON tokenize rejected (tokens=%d)", needed);
        return NULL;
    }
    jsmntok_t *toks = (jsmntok_t *)malloc((size_t)needed * sizeof(jsmntok_t));
    if (!toks) return NULL;
    jsmn_init(&p);
    int r = jsmn_parse(&p, json, (size_t)len, toks, (unsigned int)needed);
    if (r < 1 || toks[0].type != JSMN_OBJECT) {
        free(toks);
        return NULL;
    }
    // Reject trailing or concatenated tokens after the single root object.
    if (tok_skip(toks, 0, r) != r) {
        free(toks);
        return NULL;
    }
    *out_count = r;
    return toks;
}

// Validates that `json` is a single JSON object with no control bytes, then
// appends it minified (unquoted whitespace stripped) so the NDJSON line stays
// strictly single-line.
static bool bw_json_minified_object(buf_writer_t *w, const char *json, int len) {
    if (!json || len <= 0) return false;
    int r = 0;
    jsmntok_t *toks = tokenize_object(json, len, &r);
    if (!toks) return false;
    int obj_start = toks[0].start;
    int obj_end = toks[0].end;
    free(toks);

    bool in_str = false;
    bool escaped = false;
    int written = 0;
    for (int i = obj_start; i < obj_end; i++) {
        unsigned char c = (unsigned char)json[i];
        if (in_str) {
            if (c < 0x20) return false;
            bw_putc(w, (char)c);
            written++;
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_str = false;
            }
        } else {
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
            if (c < 0x20) return false;
            if (c == '"') in_str = true;
            bw_putc(w, (char)c);
            written++;
        }
        if (w->overflow) return false;
    }
    return written >= 2 && !in_str && !escaped;
}

// Validates that an object entry at `idx` has a string key with a single value child.
static bool valid_kv(const jsmntok_t *toks, int idx, int r) {
    return idx + 1 < r && toks[idx].type == JSMN_STRING && toks[idx].size == 1;
}

// ── C6-side: parse commands ────────────────────────────────────────────────

bool uart_proto_parse_cmd(const char *line, int len, uart_cmd_t *out) {
    if (!line || !out) return false;
    memset(out, 0, sizeof(*out));
    len = trim_line_len(line, len);
    if (len <= 0 || len > UART_PROTO_MAX_LINE) return false;

    int r = 0;
    jsmntok_t *toks = tokenize_object(line, len, &r);
    if (!toks) return false;

    // First pass: verify object key-value structure and resolve command "type".
    int idx = 1;
    for (int f = 0; f < toks[0].size; f++) {
        if (!valid_kv(toks, idx, r)) {
            free(toks);
            return false;
        }
        if (tok_eq(line, &toks[idx], "type") && toks[idx + 1].type == JSMN_STRING) {
            const jsmntok_t *val = &toks[idx + 1];
            if (tok_eq(line, val, "ping")) {
                out->type = UART_CMD_PING;
            } else if (tok_eq(line, val, "set_time")) {
                out->type = UART_CMD_SET_TIME;
            } else if (tok_eq(line, val, "set_config")) {
                out->type = UART_CMD_SET_CONFIG;
            } else if (tok_eq(line, val, "permit_join")) {
                out->type = UART_CMD_PERMIT_JOIN;
            } else if (tok_eq(line, val, "override")) {
                out->type = UART_CMD_OVERRIDE;
            } else if (tok_eq(line, val, "get_status")) {
                out->type = UART_CMD_GET_STATUS;
            }
        }
        idx = tok_skip(toks, idx, r);
    }

    if (out->type == UART_CMD_NONE) {
        free(toks);
        return false;
    }

    bool have_epoch = false;
    bool have_config = false;
    bool have_seconds = false;
    bool have_ieee = false;
    bool have_mode = false;
    bool have_temp = false;

    idx = 1;
    for (int f = 0; f < toks[0].size; f++) {
        const jsmntok_t *key = &toks[idx];
        const jsmntok_t *val = &toks[idx + 1];

        if (tok_eq(line, key, "id")) {
            if (!tok_parse_u32(line, val, &out->id)) {
                free(toks);
                return false;
            }
        } else {
            switch (out->type) {
                case UART_CMD_SET_TIME:
                    if (tok_eq(line, key, "epoch")) {
                        int64_t ep = 0;
                        if (tok_parse_i64(line, val, &ep) && ep > 0) {
                            out->data.set_time.epoch = ep;
                            have_epoch = true;
                        }
                    } else if (tok_eq(line, key, "tz") && val->type == JSMN_STRING) {
                        tok_unescape_str(line, val, out->data.set_time.tz, sizeof(out->data.set_time.tz));
                    }
                    break;

                case UART_CMD_SET_CONFIG:
                    if (tok_eq(line, key, "config") && val->type == JSMN_OBJECT) {
                        out->data.set_config.json = line + val->start;
                        out->data.set_config.len = val->end - val->start;
                        have_config = true;
                    }
                    break;

                case UART_CMD_PERMIT_JOIN:
                    if (tok_eq(line, key, "seconds")) {
                        int64_t sec = 0;
                        if (tok_parse_i64(line, val, &sec) && sec >= 0 && sec <= 254) {
                            out->data.permit_join.seconds = (uint8_t)sec;
                            have_seconds = true;
                        }
                    }
                    break;

                case UART_CMD_OVERRIDE:
                    if (tok_eq(line, key, "ieee") && val->type == JSMN_STRING) {
                        if (tok_eq(line, val, "all")) {
                            out->data.override_cmd.all = true;
                            have_ieee = true;
                        } else {
                            char ieee_s[32];
                            tok_unescape_str(line, val, ieee_s, sizeof(ieee_s));
                            if (config_parse_ieee(ieee_s, out->data.override_cmd.ieee)) {
                                out->data.override_cmd.all = false;
                                have_ieee = true;
                            }
                        }
                    } else if (tok_eq(line, key, "mode") && val->type == JSMN_STRING) {
                        if (tok_eq(line, val, "auto")) {
                            out->data.override_cmd.mode = UART_OVERRIDE_AUTO;
                            have_mode = true;
                        } else if (tok_eq(line, val, "high")) {
                            out->data.override_cmd.mode = UART_OVERRIDE_HIGH;
                            have_mode = true;
                        } else if (tok_eq(line, val, "low")) {
                            out->data.override_cmd.mode = UART_OVERRIDE_LOW;
                            have_mode = true;
                        } else if (tok_eq(line, val, "temp")) {
                            out->data.override_cmd.mode = UART_OVERRIDE_TEMP;
                            have_mode = true;
                        }
                    } else if (tok_eq(line, key, "temp")) {
                        int64_t t = 0;
                        if (tok_parse_i64(line, val, &t) && t >= TEMP_MIN_CENTI && t <= TEMP_MAX_CENTI) {
                            out->data.override_cmd.temp = (int16_t)t;
                            have_temp = true;
                        }
                    }
                    break;

                default:
                    break;
            }
        }

        idx = tok_skip(toks, idx, r);
    }

    free(toks);

    switch (out->type) {
        case UART_CMD_PING:
        case UART_CMD_GET_STATUS:
            return true;
        case UART_CMD_SET_TIME:
            return have_epoch;
        case UART_CMD_SET_CONFIG:
            return have_config;
        case UART_CMD_PERMIT_JOIN:
            return have_seconds;
        case UART_CMD_OVERRIDE:
            if (!have_ieee || !have_mode) return false;
            if (out->data.override_cmd.mode == UART_OVERRIDE_TEMP && !have_temp) return false;
            return true;
        default:
            return false;
    }
}

// ── C6-side: build responses/events ────────────────────────────────────────

int uart_proto_build_ack(char *buf, size_t size, uint32_t id, bool ok, const char *err) {
    buf_writer_t w;
    bw_init(&w, buf, size);
    bw_printf(&w, "{\"type\":\"ack\",\"id\":%" PRIu32 ",\"ok\":%s", id, ok ? "true" : "false");
    if (!ok && err && err[0] != '\0') {
        bw_puts(&w, ",\"err\":");
        bw_json_str(&w, err);
    }
    bw_putc(&w, '}');
    return bw_finish_line(&w);
}

int uart_proto_build_hello(char *buf, size_t size, uint16_t pan_id, uint8_t channel, bool has_config,
                           bool time_valid) {
    buf_writer_t w;
    bw_init(&w, buf, size);
    bw_printf(&w,
              "{\"type\":\"hello\",\"proto\":%d,\"pan_id\":\"0x%04x\",\"channel\":%u,"
              "\"has_config\":%s,\"time_valid\":%s}",
              UART_PROTO_VERSION, (unsigned int)pan_id, (unsigned int)channel,
              has_config ? "true" : "false", time_valid ? "true" : "false");
    return bw_finish_line(&w);
}

int uart_proto_build_device_joined(char *buf, size_t size, const uint8_t ieee[8], uint16_t short_addr,
                                   bool matched, const char *name) {
    if (!ieee) return -1;
    char ieee_str[17];
    config_format_ieee(ieee, ieee_str);

    buf_writer_t w;
    bw_init(&w, buf, size);
    bw_printf(&w,
              "{\"type\":\"event\",\"event\":\"device_joined\",\"ieee\":\"%s\","
              "\"short_addr\":\"0x%04x\",\"matched\":%s",
              ieee_str, (unsigned int)short_addr, matched ? "true" : "false");
    if (matched && name) {
        bw_puts(&w, ",\"name\":");
        bw_json_str(&w, name);
    }
    bw_putc(&w, '}');
    return bw_finish_line(&w);
}

int uart_proto_build_status(char *buf, size_t size, const uart_status_t *st) {
    if (!st) return -1;
    buf_writer_t w;
    bw_init(&w, buf, size);
    bw_printf(&w,
              "{\"type\":\"status\",\"id\":%" PRIu32 ",\"uptime\":%" PRIu32
              ",\"time_valid\":%s,\"permit_join_rem\":%u,\"pan_id\":\"0x%04x\",\"channel\":%u,\"devices\":[",
              st->id, st->uptime, st->time_valid ? "true" : "false",
              (unsigned int)st->permit_join_rem, (unsigned int)st->pan_id, (unsigned int)st->channel);

    int dev_n = st->device_count;
    if (dev_n < 0) dev_n = 0;
    if (dev_n > MAX_DEVICES) dev_n = MAX_DEVICES;
    for (int i = 0; i < dev_n; i++) {
        const uart_device_status_t *d = &st->devices[i];
        if (i > 0) bw_putc(&w, ',');
        bw_puts(&w, "{\"name\":");
        bw_json_str(&w, d->name);
        bw_puts(&w, ",\"ieee\":");
        if (d->ieee_known) {
            char ieee_str[17];
            config_format_ieee(d->ieee, ieee_str);
            bw_json_str(&w, ieee_str);
        } else {
            bw_puts(&w, "\"-1\"");
        }
        bw_printf(&w, ",\"enabled\":%s,\"connected\":%s,\"short_addr\":\"0x%04x\"",
                  d->enabled ? "true" : "false", d->connected ? "true" : "false",
                  (unsigned int)d->short_addr);
        if (d->target == UART_PROTO_TEMP_INVALID) {
            bw_puts(&w, ",\"target\":null");
        } else {
            bw_printf(&w, ",\"target\":%d", (int)d->target);
        }
        if (d->local_temp == UART_PROTO_TEMP_INVALID) {
            bw_puts(&w, ",\"local_temp\":null");
        } else {
            bw_printf(&w, ",\"local_temp\":%d", (int)d->local_temp);
        }
        bw_printf(&w, ",\"forced\":%d}", (int)d->forced);
    }

    bw_puts(&w, "],\"unknown\":[");
    int unk_n = st->unknown_count;
    if (unk_n < 0) unk_n = 0;
    if (unk_n > UART_PROTO_MAX_UNKNOWN) unk_n = UART_PROTO_MAX_UNKNOWN;
    for (int i = 0; i < unk_n; i++) {
        const uart_unknown_device_t *u = &st->unknown[i];
        char ieee_str[17];
        config_format_ieee(u->ieee, ieee_str);
        if (i > 0) bw_putc(&w, ',');
        bw_printf(&w, "{\"ieee\":\"%s\",\"short_addr\":\"0x%04x\",\"age_s\":%" PRIu32 "}",
                  ieee_str, (unsigned int)u->short_addr, u->age_s);
    }

    bw_puts(&w, "]}");
    return bw_finish_line(&w);
}

// ── C3-side: build commands ────────────────────────────────────────────────

int uart_proto_build_ping(char *buf, size_t size, uint32_t id) {
    buf_writer_t w;
    bw_init(&w, buf, size);
    bw_printf(&w, "{\"type\":\"ping\",\"id\":%" PRIu32 "}", id);
    return bw_finish_line(&w);
}

int uart_proto_build_set_time(char *buf, size_t size, uint32_t id, int64_t epoch, const char *tz) {
    if (epoch <= 0) return -1;
    buf_writer_t w;
    bw_init(&w, buf, size);
    bw_printf(&w, "{\"type\":\"set_time\",\"id\":%" PRIu32 ",\"epoch\":%" PRId64, id, epoch);
    if (tz && tz[0] != '\0') {
        bw_puts(&w, ",\"tz\":");
        bw_json_str(&w, tz);
    }
    bw_putc(&w, '}');
    return bw_finish_line(&w);
}

int uart_proto_build_set_config(char *buf, size_t size, uint32_t id, const char *config_json, int config_len) {
    if (!config_json || config_len <= 0) return -1;
    buf_writer_t w;
    bw_init(&w, buf, size);
    bw_printf(&w, "{\"type\":\"set_config\",\"id\":%" PRIu32 ",\"config\":", id);
    if (!bw_json_minified_object(&w, config_json, config_len)) return -1;
    bw_putc(&w, '}');
    return bw_finish_line(&w);
}

int uart_proto_build_permit_join(char *buf, size_t size, uint32_t id, uint8_t seconds) {
    if (seconds > 254) return -1;
    buf_writer_t w;
    bw_init(&w, buf, size);
    bw_printf(&w, "{\"type\":\"permit_join\",\"id\":%" PRIu32 ",\"seconds\":%u}", id, (unsigned int)seconds);
    return bw_finish_line(&w);
}

int uart_proto_build_override(char *buf, size_t size, uint32_t id, bool all, const uint8_t ieee[8],
                              uart_override_mode_t mode, int16_t temp) {
    const char *mode_str = NULL;
    switch (mode) {
        case UART_OVERRIDE_AUTO:
            mode_str = "auto";
            break;
        case UART_OVERRIDE_HIGH:
            mode_str = "high";
            break;
        case UART_OVERRIDE_LOW:
            mode_str = "low";
            break;
        case UART_OVERRIDE_TEMP:
            mode_str = "temp";
            if (temp < TEMP_MIN_CENTI || temp > TEMP_MAX_CENTI) return -1;
            break;
        default:
            return -1;
    }
    if (!all && !ieee) return -1;

    buf_writer_t w;
    bw_init(&w, buf, size);
    bw_printf(&w, "{\"type\":\"override\",\"id\":%" PRIu32 ",\"ieee\":", id);
    if (all) {
        bw_puts(&w, "\"all\"");
    } else {
        char ieee_str[17];
        config_format_ieee(ieee, ieee_str);
        bw_json_str(&w, ieee_str);
    }
    bw_printf(&w, ",\"mode\":\"%s\"", mode_str);
    if (mode == UART_OVERRIDE_TEMP) {
        bw_printf(&w, ",\"temp\":%d", (int)temp);
    }
    bw_putc(&w, '}');
    return bw_finish_line(&w);
}

int uart_proto_build_get_status(char *buf, size_t size, uint32_t id) {
    buf_writer_t w;
    bw_init(&w, buf, size);
    bw_printf(&w, "{\"type\":\"get_status\",\"id\":%" PRIu32 "}", id);
    return bw_finish_line(&w);
}

// ── C3-side: parse messages ────────────────────────────────────────────────

static bool parse_status_device(const char *line, const jsmntok_t *toks, int r, int obj,
                                uart_device_status_t *dev) {
    memset(dev, 0, sizeof(*dev));
    dev->target = UART_PROTO_TEMP_INVALID;
    dev->local_temp = UART_PROTO_TEMP_INVALID;

    int idx = obj + 1;
    for (int f = 0; f < toks[obj].size; f++) {
        if (!valid_kv(toks, idx, r)) return false;
        const jsmntok_t *k = &toks[idx];
        const jsmntok_t *v = &toks[idx + 1];
        if (tok_eq(line, k, "name") && v->type == JSMN_STRING) {
            tok_unescape_str(line, v, dev->name, sizeof(dev->name));
        } else if (tok_eq(line, k, "ieee") && v->type == JSMN_STRING) {
            char ieee_s[32];
            tok_unescape_str(line, v, ieee_s, sizeof(ieee_s));
            dev->ieee_known = config_parse_ieee(ieee_s, dev->ieee);
        } else if (tok_eq(line, k, "enabled")) {
            tok_parse_bool(line, v, &dev->enabled);
        } else if (tok_eq(line, k, "connected")) {
            tok_parse_bool(line, v, &dev->connected);
        } else if (tok_eq(line, k, "short_addr")) {
            tok_parse_u16_hex_or_dec(line, v, &dev->short_addr);
        } else if (tok_eq(line, k, "target")) {
            int64_t t = 0;
            if (!tok_is_null(line, v) && tok_parse_i64(line, v, &t) && t >= INT16_MIN && t <= INT16_MAX) {
                dev->target = (int16_t)t;
            }
        } else if (tok_eq(line, k, "local_temp")) {
            int64_t t = 0;
            if (!tok_is_null(line, v) && tok_parse_i64(line, v, &t) && t >= INT16_MIN && t <= INT16_MAX) {
                dev->local_temp = (int16_t)t;
            }
        } else if (tok_eq(line, k, "forced")) {
            int64_t t = 0;
            if (tok_parse_i64(line, v, &t) && t >= INT16_MIN && t <= INT16_MAX) {
                dev->forced = (int16_t)t;
            }
        }
        idx = tok_skip(toks, idx, r);
    }
    return true;
}

static bool parse_status_unknown(const char *line, const jsmntok_t *toks, int r, int obj,
                                 uart_unknown_device_t *unk) {
    memset(unk, 0, sizeof(*unk));
    int idx = obj + 1;
    for (int f = 0; f < toks[obj].size; f++) {
        if (!valid_kv(toks, idx, r)) return false;
        const jsmntok_t *k = &toks[idx];
        const jsmntok_t *v = &toks[idx + 1];
        if (tok_eq(line, k, "ieee") && v->type == JSMN_STRING) {
            char ieee_s[32];
            tok_unescape_str(line, v, ieee_s, sizeof(ieee_s));
            config_parse_ieee(ieee_s, unk->ieee);
        } else if (tok_eq(line, k, "short_addr")) {
            tok_parse_u16_hex_or_dec(line, v, &unk->short_addr);
        } else if (tok_eq(line, k, "age_s")) {
            tok_parse_u32(line, v, &unk->age_s);
        }
        idx = tok_skip(toks, idx, r);
    }
    return true;
}

bool uart_proto_parse_msg(const char *line, int len, uart_msg_t *out) {
    if (!line || !out) return false;
    memset(out, 0, sizeof(*out));
    len = trim_line_len(line, len);
    if (len <= 0 || len > UART_PROTO_MAX_LINE) return false;

    int r = 0;
    jsmntok_t *toks = tokenize_object(line, len, &r);
    if (!toks) return false;

    // First pass: validate key-value structure and find message "type".
    int idx = 1;
    for (int f = 0; f < toks[0].size; f++) {
        if (!valid_kv(toks, idx, r)) {
            free(toks);
            return false;
        }
        if (tok_eq(line, &toks[idx], "type") && toks[idx + 1].type == JSMN_STRING) {
            const jsmntok_t *v = &toks[idx + 1];
            if (tok_eq(line, v, "ack")) {
                out->type = UART_MSG_ACK;
            } else if (tok_eq(line, v, "hello")) {
                out->type = UART_MSG_HELLO;
            } else if (tok_eq(line, v, "event")) {
                out->type = UART_MSG_EVENT;
            } else if (tok_eq(line, v, "status")) {
                out->type = UART_MSG_STATUS;
            }
        }
        idx = tok_skip(toks, idx, r);
    }

    if (out->type == UART_MSG_NONE) {
        free(toks);
        return false;
    }

    bool ok_valid = false;
    bool have_ack_ok = false;
    bool have_event_ieee = false;

    idx = 1;
    for (int f = 0; f < toks[0].size; f++) {
        const jsmntok_t *k = &toks[idx];
        const jsmntok_t *v = &toks[idx + 1];

        switch (out->type) {
            case UART_MSG_ACK:
                if (tok_eq(line, k, "id")) {
                    if (!tok_parse_u32(line, v, &out->data.ack.id)) {
                        free(toks);
                        return false;
                    }
                } else if (tok_eq(line, k, "ok")) {
                    have_ack_ok = tok_parse_bool(line, v, &out->data.ack.ok);
                } else if (tok_eq(line, k, "err") && v->type == JSMN_STRING) {
                    tok_unescape_str(line, v, out->data.ack.err, sizeof(out->data.ack.err));
                }
                break;

            case UART_MSG_HELLO:
                if (tok_eq(line, k, "proto")) {
                    int64_t pr = 0;
                    if (tok_parse_i64(line, v, &pr) && pr > 0 && pr <= INT_MAX) {
                        out->data.hello.proto = (int)pr;
                    }
                } else if (tok_eq(line, k, "pan_id")) {
                    tok_parse_u16_hex_or_dec(line, v, &out->data.hello.pan_id);
                } else if (tok_eq(line, k, "channel")) {
                    int64_t ch = 0;
                    if (tok_parse_i64(line, v, &ch) && ch >= 0 && ch <= 255) {
                        out->data.hello.channel = (uint8_t)ch;
                    }
                } else if (tok_eq(line, k, "has_config")) {
                    tok_parse_bool(line, v, &out->data.hello.has_config);
                } else if (tok_eq(line, k, "time_valid")) {
                    tok_parse_bool(line, v, &out->data.hello.time_valid);
                }
                break;

            case UART_MSG_EVENT:
                if (tok_eq(line, k, "event") && v->type == JSMN_STRING) {
                    if (tok_eq(line, v, "device_joined")) {
                        out->data.event.kind = UART_EVENT_DEVICE_JOINED;
                    }
                } else if (tok_eq(line, k, "ieee") && v->type == JSMN_STRING) {
                    char ieee_s[32];
                    tok_unescape_str(line, v, ieee_s, sizeof(ieee_s));
                    have_event_ieee = config_parse_ieee(ieee_s, out->data.event.ieee);
                } else if (tok_eq(line, k, "short_addr")) {
                    tok_parse_u16_hex_or_dec(line, v, &out->data.event.short_addr);
                } else if (tok_eq(line, k, "matched")) {
                    tok_parse_bool(line, v, &out->data.event.matched);
                } else if (tok_eq(line, k, "name") && v->type == JSMN_STRING) {
                    tok_unescape_str(line, v, out->data.event.name, sizeof(out->data.event.name));
                }
                break;

            case UART_MSG_STATUS:
                if (tok_eq(line, k, "id")) {
                    if (!tok_parse_u32(line, v, &out->data.status.id)) {
                        free(toks);
                        return false;
                    }
                } else if (tok_eq(line, k, "uptime")) {
                    tok_parse_u32(line, v, &out->data.status.uptime);
                } else if (tok_eq(line, k, "time_valid")) {
                    tok_parse_bool(line, v, &out->data.status.time_valid);
                } else if (tok_eq(line, k, "permit_join_rem")) {
                    int64_t pj = 0;
                    if (tok_parse_i64(line, v, &pj) && pj >= 0 && pj <= 255) {
                        out->data.status.permit_join_rem = (uint8_t)pj;
                    }
                } else if (tok_eq(line, k, "pan_id")) {
                    tok_parse_u16_hex_or_dec(line, v, &out->data.status.pan_id);
                } else if (tok_eq(line, k, "channel")) {
                    int64_t ch = 0;
                    if (tok_parse_i64(line, v, &ch) && ch >= 0 && ch <= 255) {
                        out->data.status.channel = (uint8_t)ch;
                    }
                } else if (tok_eq(line, k, "devices") && v->type == JSMN_ARRAY) {
                    int arr = idx + 1;
                    int elem = arr + 1;
                    for (int d = 0; d < toks[arr].size && elem < r && out->data.status.device_count < MAX_DEVICES; d++) {
                        if (toks[elem].type == JSMN_OBJECT) {
                            if (!parse_status_device(line, toks, r, elem,
                                                     &out->data.status.devices[out->data.status.device_count++])) {
                                free(toks);
                                return false;
                            }
                        }
                        elem = tok_skip(toks, elem, r);
                    }
                } else if (tok_eq(line, k, "unknown") && v->type == JSMN_ARRAY) {
                    int arr = idx + 1;
                    int elem = arr + 1;
                    for (int u = 0;
                         u < toks[arr].size && elem < r && out->data.status.unknown_count < UART_PROTO_MAX_UNKNOWN;
                         u++) {
                        if (toks[elem].type == JSMN_OBJECT) {
                            if (!parse_status_unknown(line, toks, r, elem,
                                                      &out->data.status.unknown[out->data.status.unknown_count++])) {
                                free(toks);
                                return false;
                            }
                        }
                        elem = tok_skip(toks, elem, r);
                    }
                }
                break;

            default:
                break;
        }

        idx = tok_skip(toks, idx, r);
    }

    free(toks);

    switch (out->type) {
        case UART_MSG_ACK:
            ok_valid = have_ack_ok;
            break;
        case UART_MSG_HELLO:
            ok_valid = (out->data.hello.proto > 0);
            break;
        case UART_MSG_EVENT:
            ok_valid = (out->data.event.kind != UART_EVENT_NONE && have_event_ieee);
            break;
        case UART_MSG_STATUS:
            ok_valid = true;
            break;
        default:
            ok_valid = false;
            break;
    }
    return ok_valid;
}
