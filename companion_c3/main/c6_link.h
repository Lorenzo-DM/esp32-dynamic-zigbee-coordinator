/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */
#pragma once

#include "uart_proto.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    bool c6_online;
    bool has_status;
    uint32_t last_rx_age_s;
    uart_status_t status;
} c6_link_snapshot_t;

/** Initializes UART1 and starts the RX and background sync tasks. */
void c6_link_start(void);

/** Notifies the sync task that NTP wall-clock time is now synchronized. */
void c6_link_notify_time_synced(void);

/** Requests an asynchronous full sync (set_time + set_config + get_status) to the C6. */
void c6_link_trigger_full_sync(void);

/** Synchronous commands to the ESP32-C6 (return true on positive ACK). */
bool c6_link_send_time(int64_t epoch, const char *tz, char *err_buf, size_t err_len);
bool c6_link_send_config(const char *json, int len, char *err_buf, size_t err_len);
bool c6_link_permit_join(uint8_t seconds, char *err_buf, size_t err_len);
bool c6_link_override(bool all, const uint8_t ieee[8], uart_override_mode_t mode, int16_t temp,
                      char *err_buf, size_t err_len);
bool c6_link_refresh_status(char *err_buf, size_t err_len);

/** Returns the latest cached status snapshot received from the ESP32-C6. */
void c6_link_get_snapshot(c6_link_snapshot_t *out);
