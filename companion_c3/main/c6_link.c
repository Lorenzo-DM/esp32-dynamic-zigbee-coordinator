/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */

#include "c6_link.h"
#include "config_store.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "C6_LINK";

#define UART_RX_DRIVER_BUF (UART_PROTO_MAX_LINE * 2)
#define UART_TX_DRIVER_BUF 2048
#define CMD_ACK_TIMEOUT_MS 5000
#define C6_ONLINE_TIMEOUT_MS 90000LL

#define SYNC_BIT_HELLO (1U << 0)
#define SYNC_BIT_TIME (1U << 1)
#define SYNC_BIT_FULL (1U << 2)

// Lock order: s_cmd_mutex -> s_link_mutex. c6_rx_task only ever acquires s_link_mutex.
static SemaphoreHandle_t s_cmd_mutex = NULL;
static SemaphoreHandle_t s_link_mutex = NULL;
static SemaphoreHandle_t s_ack_sem = NULL;
static TaskHandle_t s_sync_task = NULL;

static char s_tx_buf[UART_PROTO_MAX_LINE];
static uint32_t s_next_id = 1;

// Pending synchronous command state (protected by s_link_mutex).
static uint32_t s_pending_id = 0;
static bool s_pending_expect_status = false;
static bool s_ack_received = false;
static bool s_ack_ok = false;
static char s_ack_err[UART_PROTO_MAX_ERR_LEN];

// Cached C6 telemetry (protected by s_link_mutex).
static uart_status_t s_last_status;
static bool s_has_status = false;
static int64_t s_last_rx_ms = 0;

static uart_port_t link_uart_port(void) {
    return (uart_port_t)CONFIG_COMPANION_UART_PORT;
}

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000LL;
}

static bool local_time_valid(int64_t *out_epoch) {
    time_t now;
    struct tm ti;
    time(&now);
    localtime_r(&now, &ti);
    if (ti.tm_year < (2024 - 1900)) return false;
    if (out_epoch) *out_epoch = (int64_t)now;
    return true;
}

// ── Synchronous command execution ──────────────────────────────────────────

static bool send_frame_and_wait(uint32_t id, int frame_len, bool expect_status, char *err_buf, size_t err_len) {
    // Caller holds s_cmd_mutex and populated s_tx_buf[0..frame_len-1].
    if (frame_len <= 0) {
        if (err_buf && err_len > 0) snprintf(err_buf, err_len, "encode_error");
        return false;
    }

    // Drain any stale token before arming the waiter.
    xSemaphoreTake(s_ack_sem, 0);

    xSemaphoreTake(s_link_mutex, portMAX_DELAY);
    s_pending_id = id;
    s_pending_expect_status = expect_status;
    s_ack_received = false;
    s_ack_ok = false;
    s_ack_err[0] = '\0';
    xSemaphoreGive(s_link_mutex);

    int written = uart_write_bytes(link_uart_port(), s_tx_buf, (size_t)frame_len);
    if (written != frame_len) {
        xSemaphoreTake(s_link_mutex, portMAX_DELAY);
        s_pending_id = 0;
        xSemaphoreGive(s_link_mutex);
        if (err_buf && err_len > 0) snprintf(err_buf, err_len, "uart_write_failed");
        return false;
    }

    int64_t deadline = now_ms() + CMD_ACK_TIMEOUT_MS;
    bool got = false;
    while (1) {
        int64_t rem = deadline - now_ms();
        if (rem <= 0) break;
        if (xSemaphoreTake(s_ack_sem, pdMS_TO_TICKS((uint32_t)rem)) != pdTRUE) break;
        xSemaphoreTake(s_link_mutex, portMAX_DELAY);
        bool done = s_ack_received;
        xSemaphoreGive(s_link_mutex);
        if (done) {
            got = true;
            break;
        }
    }

    xSemaphoreTake(s_link_mutex, portMAX_DELAY);
    s_pending_id = 0;
    bool ok = got && s_ack_received && s_ack_ok;
    if (!ok && err_buf && err_len > 0) {
        if (!got) {
            snprintf(err_buf, err_len, "c6_timeout");
        } else if (s_ack_err[0] != '\0') {
            snprintf(err_buf, err_len, "%s", s_ack_err);
        } else {
            snprintf(err_buf, err_len, "c6_rejected");
        }
    }
    xSemaphoreGive(s_link_mutex);

    return ok;
}

static uint32_t alloc_req_id_locked(void) {
    uint32_t id = s_next_id++;
    if (s_next_id == 0) s_next_id = 1; // reserve 0 for unsolicited pushes
    return id;
}

bool c6_link_send_time(int64_t epoch, const char *tz, char *err_buf, size_t err_len) {
    xSemaphoreTake(s_cmd_mutex, portMAX_DELAY);
    uint32_t id = alloc_req_id_locked();
    int n = uart_proto_build_set_time(s_tx_buf, sizeof(s_tx_buf), id, epoch, tz);
    bool ok = send_frame_and_wait(id, n, false, err_buf, err_len);
    xSemaphoreGive(s_cmd_mutex);
    return ok;
}

bool c6_link_send_config(const char *json, int len, char *err_buf, size_t err_len) {
    xSemaphoreTake(s_cmd_mutex, portMAX_DELAY);
    uint32_t id = alloc_req_id_locked();
    int n = uart_proto_build_set_config(s_tx_buf, sizeof(s_tx_buf), id, json, len);
    bool ok = send_frame_and_wait(id, n, false, err_buf, err_len);
    xSemaphoreGive(s_cmd_mutex);
    return ok;
}

bool c6_link_permit_join(uint8_t seconds, char *err_buf, size_t err_len) {
    xSemaphoreTake(s_cmd_mutex, portMAX_DELAY);
    uint32_t id = alloc_req_id_locked();
    int n = uart_proto_build_permit_join(s_tx_buf, sizeof(s_tx_buf), id, seconds);
    bool ok = send_frame_and_wait(id, n, false, err_buf, err_len);
    xSemaphoreGive(s_cmd_mutex);
    return ok;
}

bool c6_link_override(bool all, const uint8_t ieee[8], uart_override_mode_t mode, int16_t temp,
                      char *err_buf, size_t err_len) {
    xSemaphoreTake(s_cmd_mutex, portMAX_DELAY);
    uint32_t id = alloc_req_id_locked();
    int n = uart_proto_build_override(s_tx_buf, sizeof(s_tx_buf), id, all, ieee, mode, temp);
    bool ok = send_frame_and_wait(id, n, false, err_buf, err_len);
    xSemaphoreGive(s_cmd_mutex);
    return ok;
}

bool c6_link_refresh_status(char *err_buf, size_t err_len) {
    xSemaphoreTake(s_cmd_mutex, portMAX_DELAY);
    uint32_t id = alloc_req_id_locked();
    int n = uart_proto_build_get_status(s_tx_buf, sizeof(s_tx_buf), id);
    bool ok = send_frame_and_wait(id, n, true, err_buf, err_len);
    xSemaphoreGive(s_cmd_mutex);
    return ok;
}

void c6_link_get_snapshot(c6_link_snapshot_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    int64_t now = now_ms();

    xSemaphoreTake(s_link_mutex, portMAX_DELAY);
    if (s_last_rx_ms > 0) {
        int64_t age_ms = now - s_last_rx_ms;
        if (age_ms < 0) age_ms = 0;
        out->last_rx_age_s = (uint32_t)(age_ms / 1000LL);
        out->c6_online = (age_ms <= C6_ONLINE_TIMEOUT_MS);
    }
    out->has_status = s_has_status;
    if (s_has_status) {
        out->status = s_last_status;
    }
    xSemaphoreGive(s_link_mutex);
}

void c6_link_notify_time_synced(void) {
    if (s_sync_task) xTaskNotify(s_sync_task, SYNC_BIT_TIME, eSetBits);
}

void c6_link_trigger_full_sync(void) {
    if (s_sync_task) xTaskNotify(s_sync_task, SYNC_BIT_FULL, eSetBits);
}

// ── Incoming message handler (runs on c6_rx_task) ──────────────────────────

static void handle_c6_message(const char *line, int len, uart_msg_t *msg) {
    if (!uart_proto_parse_msg(line, len, msg)) {
        ESP_LOGW(TAG, "Malformed message from C6 (%d bytes)", len);
        return;
    }

    int64_t rx_ms = now_ms();
    bool trigger_hello = false;

    xSemaphoreTake(s_link_mutex, portMAX_DELAY);
    s_last_rx_ms = rx_ms;

    switch (msg->type) {
        case UART_MSG_ACK:
            if (s_pending_id != 0 && !s_pending_expect_status && msg->data.ack.id == s_pending_id) {
                s_ack_received = true;
                s_ack_ok = msg->data.ack.ok;
                strncpy(s_ack_err, msg->data.ack.err, sizeof(s_ack_err) - 1);
                s_ack_err[sizeof(s_ack_err) - 1] = '\0';
                // Give binary semaphore while holding s_link_mutex (non-blocking) to avoid wakeup races.
                xSemaphoreGive(s_ack_sem);
            }
            break;

        case UART_MSG_HELLO:
            trigger_hello = true;
            break;

        case UART_MSG_EVENT:
            break;

        case UART_MSG_STATUS:
            s_last_status = msg->data.status;
            s_has_status = true;
            if (s_pending_id != 0 && s_pending_expect_status && msg->data.status.id == s_pending_id) {
                s_ack_received = true;
                s_ack_ok = true;
                s_ack_err[0] = '\0';
                xSemaphoreGive(s_ack_sem);
            }
            break;

        default:
            break;
    }
    xSemaphoreGive(s_link_mutex);

    if (msg->type == UART_MSG_HELLO) {
        ESP_LOGI(TAG, "C6 HELLO (proto=%d pan=0x%04x ch=%u has_cfg=%d time_valid=%d)",
                 msg->data.hello.proto, (unsigned int)msg->data.hello.pan_id,
                 (unsigned int)msg->data.hello.channel,
                 msg->data.hello.has_config, msg->data.hello.time_valid);
    } else if (msg->type == UART_MSG_EVENT) {
        char ieee_str[17];
        config_format_ieee(msg->data.event.ieee, ieee_str);
        ESP_LOGI(TAG, "C6 event device_joined: ieee=%s short=0x%04x matched=%d name='%s'",
                 ieee_str, (unsigned int)msg->data.event.short_addr,
                 msg->data.event.matched, msg->data.event.name);
    }

    if (trigger_hello && s_sync_task) xTaskNotify(s_sync_task, SYNC_BIT_HELLO, eSetBits);
}

// ── FreeRTOS tasks ─────────────────────────────────────────────────────────

static void c6_rx_task(void *pvParameters) {
    char *line_buf = (char *)malloc(UART_PROTO_MAX_LINE + 1);
    uart_msg_t *msg = (uart_msg_t *)calloc(1, sizeof(uart_msg_t));
    uint8_t chunk[256];
    if (!line_buf || !msg) {
        ESP_LOGE(TAG, "Failed to allocate RX buffers");
        free(line_buf);
        free(msg);
        vTaskDelete(NULL);
        return;
    }

    int line_len = 0;
    bool discarding = false;

    while (1) {
        int n = uart_read_bytes(link_uart_port(), chunk, sizeof(chunk), pdMS_TO_TICKS(100));
        if (n <= 0) continue;

        for (int i = 0; i < n; i++) {
            char c = (char)chunk[i];
            if (c == '\r') continue;
            if (c == '\n') {
                if (!discarding && line_len > 0) {
                    line_buf[line_len] = '\0';
                    handle_c6_message(line_buf, line_len, msg);
                }
                line_len = 0;
                discarding = false;
            } else if (!discarding) {
                if (line_len < UART_PROTO_MAX_LINE) {
                    line_buf[line_len++] = c;
                } else {
                    ESP_LOGW(TAG, "Incoming C6 line exceeded %d bytes; discarding", UART_PROTO_MAX_LINE);
                    discarding = true;
                }
            }
        }
    }
}

static void push_time_if_valid(void) {
    int64_t epoch = 0;
    if (!local_time_valid(&epoch)) return;
    char err[UART_PROTO_MAX_ERR_LEN] = {0};
    if (c6_link_send_time(epoch, CONFIG_COMPANION_TIMEZONE, err, sizeof(err))) {
        ESP_LOGI(TAG, "Pushed time (epoch=%lld) to C6", (long long)epoch);
    } else {
        ESP_LOGW(TAG, "Failed to push time to C6: %s", err);
    }
}

static void push_stored_config(char *cfg_buf, size_t cfg_cap) {
    int cfg_len = config_store_get(cfg_buf, cfg_cap);
    if (cfg_len <= 0) return;
    char err[UART_PROTO_MAX_ERR_LEN] = {0};
    if (c6_link_send_config(cfg_buf, cfg_len, err, sizeof(err))) {
        ESP_LOGI(TAG, "Pushed stored config (%d bytes) to C6", cfg_len);
    } else {
        ESP_LOGW(TAG, "Failed to push config to C6: %s", err);
    }
}

static void c6_sync_task(void *pvParameters) {
    char *cfg_buf = (char *)malloc(CONFIG_STORE_MAX_SIZE + 1);
    configASSERT(cfg_buf != NULL);

    const TickType_t periodic_ticks = pdMS_TO_TICKS((uint32_t)CONFIG_COMPANION_TIME_SYNC_MINUTES * 60U * 1000U);

    // Initial sync in case C6 was already running before C3 booted.
    vTaskDelay(pdMS_TO_TICKS(1500));
    push_time_if_valid();
    push_stored_config(cfg_buf, CONFIG_STORE_MAX_SIZE + 1);
    c6_link_refresh_status(NULL, 0);

    while (1) {
        uint32_t bits = 0;
        if (xTaskNotifyWait(0, UINT32_MAX, &bits, periodic_ticks) == pdTRUE) {
            if (bits & (SYNC_BIT_HELLO | SYNC_BIT_FULL)) {
                push_time_if_valid();
                push_stored_config(cfg_buf, CONFIG_STORE_MAX_SIZE + 1);
                c6_link_refresh_status(NULL, 0);
            } else if (bits & SYNC_BIT_TIME) {
                push_time_if_valid();
                c6_link_refresh_status(NULL, 0);
            }
        } else {
            // Periodic RTC drift prevention
            push_time_if_valid();
        }
    }
}

void c6_link_start(void) {
    s_cmd_mutex = xSemaphoreCreateMutex();
    s_link_mutex = xSemaphoreCreateMutex();
    s_ack_sem = xSemaphoreCreateBinary();
    configASSERT(s_cmd_mutex != NULL && s_link_mutex != NULL && s_ack_sem != NULL);

    uart_config_t cfg = {
        .baud_rate = CONFIG_COMPANION_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    uart_port_t port = link_uart_port();
    ESP_ERROR_CHECK(uart_driver_install(port, UART_RX_DRIVER_BUF, UART_TX_DRIVER_BUF, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(port, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(port, CONFIG_COMPANION_UART_TX_GPIO, CONFIG_COMPANION_UART_RX_GPIO,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    uart_flush_input(port);

    ESP_LOGI(TAG, "UART%d link ready (TX=%d RX=%d baud=%d)",
             (int)port, CONFIG_COMPANION_UART_TX_GPIO, CONFIG_COMPANION_UART_RX_GPIO, CONFIG_COMPANION_UART_BAUD);

    // Create c6_sync_task before c6_rx_task so s_sync_task is valid before any HELLO arrives.
    configASSERT(xTaskCreate(c6_sync_task, "c6_sync", 4096, NULL, 4, &s_sync_task) == pdPASS);
    configASSERT(xTaskCreate(c6_rx_task, "c6_rx", 6144, NULL, 5, NULL) == pdPASS);
}
