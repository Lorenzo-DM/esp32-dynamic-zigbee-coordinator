/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */

#include "uart_bridge.h"
#include "ha_valve_regulator.h"
#include "uart_proto.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "UART_BRIDGE";

#define VALVE_NVS_NAMESPACE "valve_cfg"
#define VALVE_NVS_KEY_JSON "json"
#define VALVE_NVS_MAX_CONFIG_SIZE 4096

#define UART_RX_DRIVER_BUF (UART_PROTO_MAX_LINE * 2)
#define UART_TX_DRIVER_BUF 2048
#define EVENT_QUEUE_LEN 8

typedef enum {
    BRIDGE_EV_HELLO = 1,
    BRIDGE_EV_DEVICE_JOINED,
    BRIDGE_EV_STATUS,
} bridge_event_type_t;

typedef struct {
    bridge_event_type_t type;
    union {
        struct {
            uint16_t pan_id;
            uint8_t channel;
            bool has_config;
            bool time_valid;
        } hello;
        struct {
            uint8_t ieee[8];
            uint16_t short_addr;
            bool matched;
            char name[MAX_NAME_LEN];
        } joined;
    } data;
} bridge_event_t;

// Leaf mutex: never acquire any other lock while holding s_tx_mutex.
static SemaphoreHandle_t s_tx_mutex = NULL;
static QueueHandle_t s_event_queue = NULL;
static atomic_bool s_status_pending = false;

static uart_port_t bridge_uart_port(void) {
    return (uart_port_t)CONFIG_VALVE_UART_PORT;
}

static void uart_send_raw(const char *buf, int len) {
    if (!buf || len <= 0) return;
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    int written = uart_write_bytes(bridge_uart_port(), buf, (size_t)len);
    xSemaphoreGive(s_tx_mutex);
    if (written != len) {
        ESP_LOGW(TAG, "Short UART write: %d/%d", written, len);
    }
}

static void send_ack(char *tx_buf, size_t tx_cap, uint32_t id, bool ok, const char *err) {
    int n = uart_proto_build_ack(tx_buf, tx_cap, id, ok, err);
    if (n > 0) {
        uart_send_raw(tx_buf, n);
    } else {
        ESP_LOGW(TAG, "Failed to serialize ACK frame");
    }
}

static void send_status_snapshot(char *tx_buf, size_t tx_cap, uint32_t req_id) {
    uart_status_t *st = (uart_status_t *)calloc(1, sizeof(uart_status_t));
    if (!st) return;
    valve_get_status(req_id, st);
    int n = uart_proto_build_status(tx_buf, tx_cap, st);
    free(st);
    if (n > 0) {
        uart_send_raw(tx_buf, n);
    } else {
        ESP_LOGW(TAG, "Failed to serialize status frame");
    }
}

// ── NVS config persistence ─────────────────────────────────────────────────

static bool save_config_to_nvs(const char *json, int len) {
    if (!json || len <= 0 || len > VALVE_NVS_MAX_CONFIG_SIZE) return false;
    nvs_handle_t h;
    esp_err_t err = nvs_open(VALVE_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return false;
    }

    // Avoid unnecessary flash wear when the companion re-sends the exact same config.
    size_t existing_len = 0;
    if (nvs_get_blob(h, VALVE_NVS_KEY_JSON, NULL, &existing_len) == ESP_OK &&
        existing_len == (size_t)len) {
        char *existing = (char *)malloc(existing_len);
        if (existing) {
            bool same = (nvs_get_blob(h, VALVE_NVS_KEY_JSON, existing, &existing_len) == ESP_OK &&
                         memcmp(existing, json, existing_len) == 0);
            free(existing);
            if (same) {
                nvs_close(h);
                return true;
            }
        }
    }

    err = nvs_set_blob(h, VALVE_NVS_KEY_JSON, json, (size_t)len);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to persist config to NVS: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

bool uart_bridge_load_saved_config(void) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(VALVE_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "No saved config in NVS yet (%s)", esp_err_to_name(err));
        return false;
    }

    size_t required = 0;
    err = nvs_get_blob(h, VALVE_NVS_KEY_JSON, NULL, &required);
    if (err != ESP_OK || required == 0 || required > VALVE_NVS_MAX_CONFIG_SIZE) {
        ESP_LOGW(TAG, "Ignoring NVS config blob (err=%s, len=%u)", esp_err_to_name(err), (unsigned int)required);
        nvs_close(h);
        return false;
    }

    char *buf = (char *)malloc(required + 1);
    if (!buf) {
        nvs_close(h);
        return false;
    }

    err = nvs_get_blob(h, VALVE_NVS_KEY_JSON, buf, &required);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to read NVS config blob: %s", esp_err_to_name(err));
        free(buf);
        return false;
    }
    buf[required] = '\0';

    char err_msg[UART_PROTO_MAX_ERR_LEN] = {0};
    bool ok = valve_apply_config_json(buf, (int)required, err_msg, sizeof(err_msg));
    free(buf);

    if (ok) {
        ESP_LOGI(TAG, "Loaded saved config from NVS (%u bytes)", (unsigned int)required);
    } else {
        ESP_LOGW(TAG, "Saved NVS config rejected: %s", err_msg);
    }
    return ok;
}

// ── Non-blocking coordinator hooks ─────────────────────────────────────────

static void hook_on_zb_ready(uint16_t pan_id, uint8_t channel, bool has_config, bool time_valid) {
    bridge_event_t ev = {
        .type = BRIDGE_EV_HELLO,
        .data.hello = {
            .pan_id = pan_id,
            .channel = channel,
            .has_config = has_config,
            .time_valid = time_valid,
        },
    };
    if (xQueueSend(s_event_queue, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Event queue full, dropped HELLO");
    }
}

static void hook_on_device_joined(const uint8_t ieee[8], uint16_t short_addr, bool matched, const char *name) {
    bridge_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = BRIDGE_EV_DEVICE_JOINED;
    memcpy(ev.data.joined.ieee, ieee, 8);
    ev.data.joined.short_addr = short_addr;
    ev.data.joined.matched = matched;
    if (matched && name) {
        strncpy(ev.data.joined.name, name, MAX_NAME_LEN - 1);
    }
    if (xQueueSend(s_event_queue, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Event queue full, dropped DEVICE_JOINED");
    }
}

static void hook_on_status_changed(void) {
    // Coalesce bursts of status updates into a single queued notification.
    if (!atomic_exchange(&s_status_pending, true)) {
        bridge_event_t ev = {.type = BRIDGE_EV_STATUS};
        if (xQueueSend(s_event_queue, &ev, 0) != pdTRUE) {
            atomic_store(&s_status_pending, false);
        }
    }
}

// ── Command dispatch (runs on uart_rx_task) ────────────────────────────────

static void handle_command(const char *line, int len, char *tx_buf, size_t tx_cap) {
    uart_cmd_t cmd;
    if (!uart_proto_parse_cmd(line, len, &cmd)) {
        ESP_LOGW(TAG, "Malformed UART command (%d bytes)", len);
        return;
    }

    switch (cmd.type) {
        case UART_CMD_PING:
            send_ack(tx_buf, tx_cap, cmd.id, true, NULL);
            break;

        case UART_CMD_SET_TIME: {
            bool ok = valve_set_time(cmd.data.set_time.epoch,
                                     cmd.data.set_time.tz[0] ? cmd.data.set_time.tz : NULL);
            send_ack(tx_buf, tx_cap, cmd.id, ok, ok ? NULL : "invalid_time");
            break;
        }

        case UART_CMD_SET_CONFIG: {
            if (cmd.data.set_config.len > VALVE_NVS_MAX_CONFIG_SIZE) {
                send_ack(tx_buf, tx_cap, cmd.id, false, "config_too_large");
                break;
            }
            char err_msg[UART_PROTO_MAX_ERR_LEN] = {0};
            bool ok = valve_apply_config_json(cmd.data.set_config.json, cmd.data.set_config.len,
                                              err_msg, sizeof(err_msg));
            if (ok) {
                save_config_to_nvs(cmd.data.set_config.json, cmd.data.set_config.len);
            }
            send_ack(tx_buf, tx_cap, cmd.id, ok, ok ? NULL : (err_msg[0] ? err_msg : "invalid_config"));
            break;
        }

        case UART_CMD_PERMIT_JOIN: {
            bool ok = valve_permit_join(cmd.data.permit_join.seconds);
            send_ack(tx_buf, tx_cap, cmd.id, ok, ok ? NULL : "permit_join_failed");
            break;
        }

        case UART_CMD_OVERRIDE: {
            bool ok = valve_set_override(cmd.data.override_cmd.all,
                                         cmd.data.override_cmd.all ? NULL : cmd.data.override_cmd.ieee,
                                         cmd.data.override_cmd.mode, cmd.data.override_cmd.temp);
            send_ack(tx_buf, tx_cap, cmd.id, ok, ok ? NULL : "device_not_found");
            break;
        }

        case UART_CMD_GET_STATUS:
            send_status_snapshot(tx_buf, tx_cap, cmd.id);
            break;

        default:
            send_ack(tx_buf, tx_cap, cmd.id, false, "unknown_command");
            break;
    }
}

// ── FreeRTOS tasks ─────────────────────────────────────────────────────────

static void uart_rx_task(void *pvParameters) {
    char *line_buf = (char *)malloc(UART_PROTO_MAX_LINE + 1);
    char *tx_buf = (char *)malloc(UART_PROTO_MAX_LINE);
    uint8_t chunk[256];
    if (!line_buf || !tx_buf) {
        ESP_LOGE(TAG, "Failed to allocate UART RX buffers");
        free(line_buf);
        free(tx_buf);
        vTaskDelete(NULL);
        return;
    }

    int line_len = 0;
    bool discarding = false;

    while (1) {
        int n = uart_read_bytes(bridge_uart_port(), chunk, sizeof(chunk), pdMS_TO_TICKS(100));
        if (n <= 0) continue;

        for (int i = 0; i < n; i++) {
            char c = (char)chunk[i];
            if (c == '\r') continue;
            if (c == '\n') {
                if (!discarding && line_len > 0) {
                    line_buf[line_len] = '\0';
                    handle_command(line_buf, line_len, tx_buf, UART_PROTO_MAX_LINE);
                }
                line_len = 0;
                discarding = false;
            } else if (!discarding) {
                if (line_len < UART_PROTO_MAX_LINE) {
                    line_buf[line_len++] = c;
                } else {
                    ESP_LOGW(TAG, "Incoming UART line exceeded %d bytes; discarding", UART_PROTO_MAX_LINE);
                    discarding = true;
                }
            }
        }
    }
}

static void uart_tx_task(void *pvParameters) {
    char *tx_buf = (char *)malloc(UART_PROTO_MAX_LINE);
    if (!tx_buf) {
        ESP_LOGE(TAG, "Failed to allocate UART TX buffer");
        vTaskDelete(NULL);
        return;
    }

    const TickType_t heartbeat_ticks = pdMS_TO_TICKS((uint32_t)CONFIG_VALVE_UART_STATUS_INTERVAL_SEC * 1000U);

    // Emit an initial hello at boot so an already-running C3 knows we restarted.
    uart_status_t *boot_st = (uart_status_t *)calloc(1, sizeof(uart_status_t));
    if (boot_st) {
        valve_get_status(0, boot_st);
        int n = uart_proto_build_hello(tx_buf, UART_PROTO_MAX_LINE, boot_st->pan_id, boot_st->channel,
                                       valve_has_config(), boot_st->time_valid);
        free(boot_st);
        if (n > 0) uart_send_raw(tx_buf, n);
    }

    while (1) {
        bridge_event_t ev;
        if (xQueueReceive(s_event_queue, &ev, heartbeat_ticks) == pdTRUE) {
            switch (ev.type) {
                case BRIDGE_EV_HELLO: {
                    int n = uart_proto_build_hello(tx_buf, UART_PROTO_MAX_LINE,
                                                   ev.data.hello.pan_id, ev.data.hello.channel,
                                                   ev.data.hello.has_config, ev.data.hello.time_valid);
                    if (n > 0) uart_send_raw(tx_buf, n);
                    send_status_snapshot(tx_buf, UART_PROTO_MAX_LINE, 0);
                    break;
                }
                case BRIDGE_EV_DEVICE_JOINED: {
                    int n = uart_proto_build_device_joined(tx_buf, UART_PROTO_MAX_LINE,
                                                           ev.data.joined.ieee, ev.data.joined.short_addr,
                                                           ev.data.joined.matched,
                                                           ev.data.joined.matched ? ev.data.joined.name : NULL);
                    if (n > 0) uart_send_raw(tx_buf, n);
                    break;
                }
                case BRIDGE_EV_STATUS:
                    atomic_store(&s_status_pending, false);
                    send_status_snapshot(tx_buf, UART_PROTO_MAX_LINE, 0);
                    break;
                default:
                    break;
            }
        } else {
            // Periodic heartbeat status push (do not touch s_status_pending to avoid racing a producer)
            send_status_snapshot(tx_buf, UART_PROTO_MAX_LINE, 0);
        }
    }
}

void uart_bridge_start(void) {
    s_tx_mutex = xSemaphoreCreateMutex();
    s_event_queue = xQueueCreate(EVENT_QUEUE_LEN, sizeof(bridge_event_t));
    configASSERT(s_tx_mutex != NULL && s_event_queue != NULL);

    uart_config_t cfg = {
        .baud_rate = CONFIG_VALVE_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    uart_port_t port = bridge_uart_port();
    ESP_ERROR_CHECK(uart_driver_install(port, UART_RX_DRIVER_BUF, UART_TX_DRIVER_BUF, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(port, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(port, CONFIG_VALVE_UART_TX_GPIO, CONFIG_VALVE_UART_RX_GPIO,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    uart_flush_input(port);

    const valve_event_hooks_t hooks = {
        .on_zb_ready = hook_on_zb_ready,
        .on_device_joined = hook_on_device_joined,
        .on_status_changed = hook_on_status_changed,
    };
    valve_register_hooks(&hooks);

    ESP_LOGI(TAG, "Companion UART%d ready (TX=%d RX=%d baud=%d)",
             (int)port, CONFIG_VALVE_UART_TX_GPIO, CONFIG_VALVE_UART_RX_GPIO, CONFIG_VALVE_UART_BAUD);

    configASSERT(xTaskCreate(uart_rx_task, "uart_rx", 6144, NULL, 5, NULL) == pdPASS);
    configASSERT(xTaskCreate(uart_tx_task, "uart_tx", 4096, NULL, 4, NULL) == pdPASS);
}
