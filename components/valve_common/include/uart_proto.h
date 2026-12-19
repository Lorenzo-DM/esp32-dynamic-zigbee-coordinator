/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */

/*
 * NDJSON UART protocol shared between the ESP32-C6 Zigbee coordinator and
 * the ESP32-C3 Wi-Fi/Web companion. Pure C99 with zero ESP-IDF dependencies.
 */
#pragma once

#include "config_parser.h"
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UART_PROTO_VERSION 1
#define UART_PROTO_MAX_LINE 5120
#define UART_PROTO_MAX_TZ_LEN 64
#define UART_PROTO_MAX_ERR_LEN 64
#define UART_PROTO_MAX_UNKNOWN 8
#define UART_PROTO_TEMP_INVALID INT16_MIN

// ── Commands (C3 -> C6) ────────────────────────────────────────────────────

typedef enum {
    UART_CMD_NONE = 0,
    UART_CMD_PING,
    UART_CMD_SET_TIME,
    UART_CMD_SET_CONFIG,
    UART_CMD_PERMIT_JOIN,
    UART_CMD_OVERRIDE,
    UART_CMD_GET_STATUS,
} uart_cmd_type_t;

typedef enum {
    UART_OVERRIDE_AUTO = 0,
    UART_OVERRIDE_HIGH,
    UART_OVERRIDE_LOW,
    UART_OVERRIDE_TEMP,
} uart_override_mode_t;

typedef struct {
    uart_cmd_type_t type;
    uint32_t id;
    union {
        struct {
            int64_t epoch;
            char tz[UART_PROTO_MAX_TZ_LEN];
        } set_time;
        struct {
            const char *json; // Points directly into the caller's input line buffer
            int len;
        } set_config;
        struct {
            uint8_t seconds;
        } permit_join;
        struct {
            bool all;
            uint8_t ieee[8];
            uart_override_mode_t mode;
            int16_t temp; // Only valid when mode == UART_OVERRIDE_TEMP
        } override_cmd;
    } data;
} uart_cmd_t;

// ── Messages (C6 -> C3) ────────────────────────────────────────────────────

typedef enum {
    UART_MSG_NONE = 0,
    UART_MSG_ACK,
    UART_MSG_HELLO,
    UART_MSG_EVENT,
    UART_MSG_STATUS,
} uart_msg_type_t;

typedef enum {
    UART_EVENT_NONE = 0,
    UART_EVENT_DEVICE_JOINED,
} uart_event_kind_t;

typedef struct {
    char name[MAX_NAME_LEN];
    uint8_t ieee[8];
    bool ieee_known;
    bool enabled;
    bool connected;
    uint16_t short_addr;
    int16_t target;     // 1/100 C, or UART_PROTO_TEMP_INVALID if clock invalid
    int16_t local_temp; // 1/100 C, or UART_PROTO_TEMP_INVALID if not yet read
    int16_t forced;     // 0 = following schedule, else forced setpoint in 1/100 C
} uart_device_status_t;

typedef struct {
    uint8_t ieee[8];
    uint16_t short_addr;
    uint32_t age_s;
} uart_unknown_device_t;

typedef struct {
    uint32_t id; // 0 for unsolicited pushes, else request id of get_status
    uint32_t uptime;
    bool time_valid;
    uint8_t permit_join_rem;
    uint16_t pan_id;
    uint8_t channel;
    uart_device_status_t devices[MAX_DEVICES];
    int device_count;
    uart_unknown_device_t unknown[UART_PROTO_MAX_UNKNOWN];
    int unknown_count;
} uart_status_t;

typedef struct {
    uart_msg_type_t type;
    union {
        struct {
            uint32_t id;
            bool ok;
            char err[UART_PROTO_MAX_ERR_LEN];
        } ack;
        struct {
            int proto;
            uint16_t pan_id;
            uint8_t channel;
            bool has_config;
            bool time_valid;
        } hello;
        struct {
            uart_event_kind_t kind;
            uint8_t ieee[8];
            uint16_t short_addr;
            bool matched;
            char name[MAX_NAME_LEN];
        } event;
        uart_status_t status;
    } data;
} uart_msg_t;

// ── C6-side API (parse commands, build responses/events) ───────────────────

/**
 * Parses a single NDJSON command line received from the C3 companion.
 * For UART_CMD_SET_CONFIG, out->data.set_config.json points into `line`.
 */
bool uart_proto_parse_cmd(const char *line, int len, uart_cmd_t *out);

/** All build_* functions write a '\n'-terminated NDJSON line and return bytes written, or -1 on error. */
int uart_proto_build_ack(char *buf, size_t size, uint32_t id, bool ok, const char *err);
int uart_proto_build_hello(char *buf, size_t size, uint16_t pan_id, uint8_t channel, bool has_config,
                           bool time_valid);
int uart_proto_build_device_joined(char *buf, size_t size, const uint8_t ieee[8], uint16_t short_addr,
                                   bool matched, const char *name);
int uart_proto_build_status(char *buf, size_t size, const uart_status_t *st);

// ── C3-side API (build commands, parse responses/events) ───────────────────

int uart_proto_build_ping(char *buf, size_t size, uint32_t id);
int uart_proto_build_set_time(char *buf, size_t size, uint32_t id, int64_t epoch, const char *tz);
int uart_proto_build_set_config(char *buf, size_t size, uint32_t id, const char *config_json, int config_len);
int uart_proto_build_permit_join(char *buf, size_t size, uint32_t id, uint8_t seconds);
int uart_proto_build_override(char *buf, size_t size, uint32_t id, bool all, const uint8_t ieee[8],
                              uart_override_mode_t mode, int16_t temp);
int uart_proto_build_get_status(char *buf, size_t size, uint32_t id);

/** Parses a single NDJSON message line received from the C6 coordinator. */
bool uart_proto_parse_msg(const char *line, int len, uart_msg_t *out);
