/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "ha/esp_zigbee_ha_standard.h"
#include "ha_valve_regulator.h"
#include "esp_zigbee_core.h"
#include "zcl/esp_zigbee_zcl_common.h"
#include "driver/gpio.h"
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#if CONFIG_VALVE_MODE_STANDALONE
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_sntp.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "app_config.h"
#include "config_loader.h"

static const char *TAG = "ZIGBEE_COORD";
static app_config_t s_app_cfg;

// WiFi EventGroup Bits
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_DISCONNECTED_BIT BIT1
#define WIFI_STARTED_BIT BIT2
static EventGroupHandle_t s_wifi_event_group;
static esp_event_handler_instance_t s_wifi_evt_instance = NULL;
static esp_event_handler_instance_t s_ip_evt_instance = NULL;
static volatile bool s_wifi_auto_reconnect = false;
#else
#include "uart_bridge.h"

static const char *TAG = "VALVE_C6";
#endif
#define BOARD_LED_GPIO CONFIG_VALVE_LED_GPIO

// Minimum accepted UTC epoch: 2024-01-01T00:00:00Z
#define MIN_VALID_EPOCH 1704067200LL

// Lock order rule: NEVER acquire esp_zb_lock while holding s_state_mutex, and
// never invoke s_hooks callbacks while holding s_state_mutex.
static SemaphoreHandle_t s_state_mutex = NULL;

typedef struct {
    uint8_t ieee[8];
    uint16_t short_addr;
    uint32_t last_seen_s;
} unknown_device_entry_t;

typedef struct {
    uint16_t short_addr;
    int16_t setpoint;
    char name[MAX_NAME_LEN];
    bool write_setpoint;
    bool read_local_temp;
} pending_valve_op_t;

// Setpoint forced manually (BOOT button or UART override), per device (0 = follow schedule).
// Cleared at that device's next slot transition or explicit AUTO override.
static int16_t s_forced_temp[MAX_DEVICES];

// Last measured room temperature per device (1/100 C, UART_PROTO_TEMP_INVALID if unknown).
static int16_t s_local_temp[MAX_DEVICES];

// Recently announced Zigbee devices whose IEEE is not present in the active config.
static unknown_device_entry_t s_unknown_devices[UART_PROTO_MAX_UNKNOWN];
static int s_unknown_count = 0;

// Coordinator runtime state (all protected by s_state_mutex).
static bool s_zb_ready = false;
static bool s_has_config = false;
static bool s_force_resync = false;
static bool s_degraded = false;
static uint16_t s_pan_id = 0;
static uint8_t s_channel = 0;
static int64_t s_permit_join_end_ms = 0;
static valve_event_hooks_t s_hooks = {0};

static uint32_t uptime_seconds(void) {
    return (uint32_t)(esp_timer_get_time() / 1000000ULL);
}

static int64_t uptime_ms(void) {
    return esp_timer_get_time() / 1000LL;
}

static bool time_is_valid(const struct tm *ti) {
    return ti->tm_year >= (2024 - 1900);
}

static bool current_time_valid(struct tm *out_ti) {
    time_t now;
    time(&now);
    localtime_r(&now, out_ti);
    return time_is_valid(out_ti);
}

// Temperature a device should have right now: the forced one, if any, else the scheduled one.
// Caller must hold s_state_mutex.
static int16_t device_target_locked(int i, const struct tm *ti) {
    if (s_forced_temp[i]) return s_forced_temp[i];
    return config_get_current_temp(&g_devices[i], ti->tm_hour, ti->tm_min);
}

static void init_local_temps_locked(void) {
    for (int i = 0; i < MAX_DEVICES; i++) {
        s_local_temp[i] = UART_PROTO_TEMP_INVALID;
    }
}

static void record_unknown_device_locked(const uint8_t ieee[8], uint16_t short_addr, uint32_t now_s) {
    for (int i = 0; i < s_unknown_count; i++) {
        if (memcmp(s_unknown_devices[i].ieee, ieee, 8) == 0) {
            s_unknown_devices[i].short_addr = short_addr;
            s_unknown_devices[i].last_seen_s = now_s;
            return;
        }
    }
    int slot = s_unknown_count;
    if (s_unknown_count < UART_PROTO_MAX_UNKNOWN) {
        s_unknown_count++;
    } else {
        // Evict the oldest seen entry
        slot = 0;
        for (int i = 1; i < s_unknown_count; i++) {
            if (s_unknown_devices[i].last_seen_s < s_unknown_devices[slot].last_seen_s) {
                slot = i;
            }
        }
    }
    memcpy(s_unknown_devices[slot].ieee, ieee, 8);
    s_unknown_devices[slot].short_addr = short_addr;
    s_unknown_devices[slot].last_seen_s = now_s;
}

static bool pop_unknown_device_locked(const uint8_t ieee[8], uint16_t *short_addr_out) {
    for (int i = 0; i < s_unknown_count; i++) {
        if (memcmp(s_unknown_devices[i].ieee, ieee, 8) == 0) {
            if (short_addr_out) *short_addr_out = s_unknown_devices[i].short_addr;
            for (int j = i; j + 1 < s_unknown_count; j++) {
                s_unknown_devices[j] = s_unknown_devices[j + 1];
            }
            s_unknown_count--;
            return true;
        }
    }
    return false;
}

static void notify_status_changed(void) {
    void (*cb)(void) = NULL;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    cb = s_hooks.on_status_changed;
    xSemaphoreGive(s_state_mutex);
    if (cb) cb();
}

void valve_register_hooks(const valve_event_hooks_t *hooks) {
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (hooks) {
        s_hooks = *hooks;
    } else {
        memset(&s_hooks, 0, sizeof(s_hooks));
    }
    xSemaphoreGive(s_state_mutex);
}

// 0. HELPER: BLINK LED
static void blink_led(int times, int ms_on, int ms_off) {
    for (int i = 0; i < times; i++) {
        gpio_set_level(BOARD_LED_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(ms_on));
        gpio_set_level(BOARD_LED_GPIO, 0);
        if (i < times - 1 && ms_off > 0) {
            vTaskDelay(pdMS_TO_TICKS(ms_off));
        }
    }
}

// 0c. HELPER: GET CURRENT TIMESTAMP STRING
static void get_timestamp(char *buf, size_t len) {
    struct tm timeinfo;
    if (!current_time_valid(&timeinfo)) {
        snprintf(buf, len, "[--- NOT SYNCED ---]");
    } else {
        strftime(buf, len, "[%d/%m/%Y %H:%M:%S]", &timeinfo);
    }
}

// 1. FUNCTIONS TO TALK TO A VALVE
//
// `zb_send_*_locked()` helpers assume the caller ALREADY holds esp_zb_lock (e.g. inside
// Zigbee stack callbacks) and do NOT block with vTaskDelay.
// `set_temperature()` and `request_local_temperature()` are for external tasks (chrono,
// button, UART bridge): they acquire esp_zb_lock and pace outgoing ZCL frames.
static void zb_send_setpoint_locked(uint16_t zb_short_addr, int16_t setpoint, const char *name) {
    esp_zb_zcl_write_attr_cmd_t write_req = {0};
    write_req.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
    write_req.zcl_basic_cmd.src_endpoint = HA_VALVE_REGULATOR_ENDPOINT;
    write_req.zcl_basic_cmd.dst_endpoint = 1; // Sonoff TRV = endpoint 1
    write_req.zcl_basic_cmd.dst_addr_u.addr_short = zb_short_addr;
    write_req.clusterID = ESP_ZB_ZCL_CLUSTER_ID_THERMOSTAT; // 0x0201

    // esp_zb_zcl_write_attr_cmd_req() serializes the attribute value into the
    // outgoing ZCL frame synchronously, so a stack-local value is safe.
    int16_t setpoint_val = setpoint;

    esp_zb_zcl_attribute_t attr_field = {0};
    attr_field.id = ESP_ZB_ZCL_ATTR_THERMOSTAT_OCCUPIED_HEATING_SETPOINT_ID; // 0x0012
    attr_field.data.type = ESP_ZB_ZCL_ATTR_TYPE_S16;
    attr_field.data.value = &setpoint_val;
    attr_field.data.size = sizeof(int16_t);

    write_req.attr_number = 1;
    write_req.attr_field = &attr_field;

    esp_zb_zcl_write_attr_cmd_req(&write_req);

    char tbuf[64];
    get_timestamp(tbuf, sizeof(tbuf));
    ESP_LOGI(TAG, "%s => [%s] 0x%04x setpoint=%d (%.1f C)",
             tbuf, name, (unsigned int)zb_short_addr, setpoint, setpoint / 100.0);
}

static void zb_send_read_local_temp_locked(uint16_t zb_short_addr) {
    esp_zb_zcl_read_attr_cmd_t read_req;
    memset(&read_req, 0, sizeof(read_req));
    read_req.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
    read_req.zcl_basic_cmd.src_endpoint = HA_VALVE_REGULATOR_ENDPOINT;
    read_req.zcl_basic_cmd.dst_endpoint = 1;
    read_req.zcl_basic_cmd.dst_addr_u.addr_short = zb_short_addr;
    read_req.clusterID = ESP_ZB_ZCL_CLUSTER_ID_THERMOSTAT; // 0x0201

    uint16_t attr_id = ESP_ZB_ZCL_ATTR_THERMOSTAT_LOCAL_TEMPERATURE_ID; // 0x0000
    read_req.attr_number = 1;
    read_req.attr_field = &attr_id;

    esp_zb_zcl_read_attr_cmd_req(&read_req);
}

static void set_temperature(uint16_t zb_short_addr, int16_t setpoint, const char *name) {
    esp_zb_lock_acquire(portMAX_DELAY);
    zb_send_setpoint_locked(zb_short_addr, setpoint, name);
    esp_zb_lock_release();

    // A small delay to avoid saturating the Zigbee stack when sending to multiple valves
    vTaskDelay(pdMS_TO_TICKS(100));
}

static void request_local_temperature(uint16_t zb_short_addr) {
    esp_zb_lock_acquire(portMAX_DELAY);
    zb_send_read_local_temp_locked(zb_short_addr);
    esp_zb_lock_release();

    vTaskDelay(pdMS_TO_TICKS(50));
}

static void execute_pending_ops(const pending_valve_op_t *ops, int count) {
    for (int i = 0; i < count; i++) {
        if (ops[i].write_setpoint) {
            set_temperature(ops[i].short_addr, ops[i].setpoint, ops[i].name);
        }
        if (ops[i].read_local_temp) {
            request_local_temperature(ops[i].short_addr);
        }
    }
}

// 0b. HELPER: RESTORE CACHED CONNECTIONS (called from Zigbee task where esp_zb_lock is held)
static void zb_restore_connections(void) {
    ESP_LOGI(TAG, "=> Checking for already paired devices in stack cache...");

    uint8_t ieees[MAX_DEVICES][8];
    bool known[MAX_DEVICES];
    int count = 0;

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    count = g_device_count;
    for (int i = 0; i < count; i++) {
        known[i] = g_devices[i].ieee_known;
        memcpy(ieees[i], g_devices[i].ieee_addr, 8);
    }
    xSemaphoreGive(s_state_mutex);

    uint16_t found_shorts[MAX_DEVICES];
    for (int i = 0; i < count; i++) {
        found_shorts[i] = known[i] ? esp_zb_address_short_by_ieee(ieees[i]) : 0xFFFF;
    }

    int restored = 0;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    for (int i = 0; i < count; i++) {
        // 0xFFFE is unknown/missing, 0xFFFF is broadcast/error
        if (found_shorts[i] < 0xFFFE) {
            device_config_t *d = config_find_and_connect(ieees[i], found_shorts[i]);
            if (d != NULL) {
                ESP_LOGI(TAG, "   => Found cached device '%s' at 0x%04x. Restoring connection...",
                         d->name, found_shorts[i]);
                restored++;
            }
        }
    }
    xSemaphoreGive(s_state_mutex);

    if (restored > 0) {
        blink_led(restored, 200, 200); // Visual feedback for restored devices
    }
}

// ── Public Coordinator Control API ─────────────────────────────────────────

bool valve_apply_config_json(const char *json, int len, char *err_buf, size_t err_len) {
    // Heap-allocate the staging table to avoid ~1.5 KB stack usage on 4 KB FreeRTOS tasks.
    device_config_t *next = (device_config_t *)calloc(MAX_DEVICES, sizeof(device_config_t));
    if (!next) {
        if (err_buf && err_len > 0) snprintf(err_buf, err_len, "oom");
        return false;
    }

    int next_count = 0;
    if (!config_parse_json_into(json, len, next, MAX_DEVICES, &next_count)) {
        free(next);
        if (err_buf && err_len > 0) snprintf(err_buf, err_len, "invalid_config");
        return false;
    }

    // Query Zigbee stack cache before taking s_state_mutex to preserve lock ordering.
    uint16_t zb_cached[MAX_DEVICES];
    for (int i = 0; i < next_count; i++) {
        zb_cached[i] = 0xFFFF;
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    bool zb_ready = s_zb_ready;
    xSemaphoreGive(s_state_mutex);

    if (zb_ready) {
        esp_zb_lock_acquire(portMAX_DELAY);
        for (int i = 0; i < next_count; i++) {
            if (next[i].ieee_known) {
                zb_cached[i] = esp_zb_address_short_by_ieee(next[i].ieee_addr);
            }
        }
        esp_zb_lock_release();
    }

    struct tm ti;
    bool time_ok = current_time_valid(&ti);
    pending_valve_op_t ops[MAX_DEVICES];
    int op_count = 0;

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    int16_t next_forced[MAX_DEVICES] = {0};
    int16_t next_local[MAX_DEVICES];
    for (int i = 0; i < MAX_DEVICES; i++) {
        next_local[i] = UART_PROTO_TEMP_INVALID;
    }

    for (int i = 0; i < next_count; i++) {
        if (!next[i].ieee_known) continue;

        // Preserve live connection, local temperature, and manual override from previous config
        for (int old_i = 0; old_i < g_device_count; old_i++) {
            if (g_devices[old_i].ieee_known &&
                memcmp(g_devices[old_i].ieee_addr, next[i].ieee_addr, 8) == 0) {
                if (g_devices[old_i].connected) {
                    next[i].connected = true;
                    next[i].zb_short_addr = g_devices[old_i].zb_short_addr;
                }
                next_local[i] = s_local_temp[old_i];
                next_forced[i] = s_forced_temp[old_i];
                break;
            }
        }

        // Check recently discovered unknown devices (and remove matched ones)
        uint16_t unk_short = 0xFFFF;
        if (pop_unknown_device_locked(next[i].ieee_addr, &unk_short) && !next[i].connected && unk_short < 0xFFFE) {
            next[i].connected = true;
            next[i].zb_short_addr = unk_short;
        }

        // Fallback to Zigbee stack address cache
        if (!next[i].connected && zb_cached[i] < 0xFFFE) {
            next[i].connected = true;
            next[i].zb_short_addr = zb_cached[i];
        }
    }

    memcpy(g_devices, next, sizeof(g_devices));
    g_device_count = next_count;
    memcpy(s_forced_temp, next_forced, sizeof(s_forced_temp));
    memcpy(s_local_temp, next_local, sizeof(s_local_temp));
    s_has_config = true;
    if (time_ok) s_degraded = false;

    if (s_zb_ready) {
        for (int i = 0; i < g_device_count; i++) {
            if (!g_devices[i].connected) continue;
            bool do_write = g_devices[i].enabled && time_ok;
            bool do_read = (s_local_temp[i] == UART_PROTO_TEMP_INVALID);
            if (!do_write && !do_read) continue;

            pending_valve_op_t *op = &ops[op_count++];
            memset(op, 0, sizeof(*op));
            op->short_addr = g_devices[i].zb_short_addr;
            strncpy(op->name, g_devices[i].name, MAX_NAME_LEN);
            op->name[MAX_NAME_LEN - 1] = '\0';
            op->write_setpoint = do_write;
            if (do_write) op->setpoint = device_target_locked(i, &ti);
            op->read_local_temp = do_read;
        }
    }
    xSemaphoreGive(s_state_mutex);

    free(next);
    execute_pending_ops(ops, op_count);
    notify_status_changed();
    return true;
}

bool valve_set_time(int64_t epoch, const char *tz) {
    // Validate epoch BEFORE touching system clock so an invalid timestamp cannot clobber it.
    if (epoch < MIN_VALID_EPOCH) return false;

    struct timeval tv = {
        .tv_sec = (time_t)epoch,
        .tv_usec = 0,
    };
    if (settimeofday(&tv, NULL) != 0) return false;

    if (tz && tz[0] != '\0') {
        setenv("TZ", tz, 1);
        tzset();
    }

    struct tm ti;
    bool valid = current_time_valid(&ti);

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (valid) {
        if (s_has_config) s_degraded = false;
        s_force_resync = true;
    }
    xSemaphoreGive(s_state_mutex);

    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%d/%m/%Y %H:%M:%S", &ti);
    ESP_LOGI(TAG, "=> System time updated: %s (valid=%s)", tbuf, valid ? "YES" : "NO");

    notify_status_changed();
    return valid;
}

bool valve_permit_join(uint8_t seconds) {
    if (seconds > 254) return false;

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    bool zb_ready = s_zb_ready;
    xSemaphoreGive(s_state_mutex);

    if (!zb_ready) return false;

    esp_zb_lock_acquire(portMAX_DELAY);
    esp_err_t err = (seconds > 0) ? esp_zb_bdb_open_network(seconds) : esp_zb_bdb_close_network();
    esp_zb_lock_release();

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "=> permit_join(%u) failed: %s", (unsigned int)seconds, esp_err_to_name(err));
        return false;
    }

    // ZBOSS will emit ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS which also notifies hooks,
    // but updating s_permit_join_end_ms immediately ensures an instant get_status reflects it.
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_permit_join_end_ms = seconds > 0 ? uptime_ms() + (int64_t)seconds * 1000LL : 0;
    xSemaphoreGive(s_state_mutex);

    return true;
}

bool valve_set_override(bool all, const uint8_t ieee[8], uart_override_mode_t mode, int16_t temp) {
    if (!all && !ieee) return false;
    switch (mode) {
        case UART_OVERRIDE_AUTO:
        case UART_OVERRIDE_HIGH:
        case UART_OVERRIDE_LOW:
            break;
        case UART_OVERRIDE_TEMP:
            if (temp < TEMP_MIN_CENTI || temp > TEMP_MAX_CENTI) return false;
            break;
        default:
            return false;
    }

    struct tm ti;
    bool time_ok = current_time_valid(&ti);
    pending_valve_op_t ops[MAX_DEVICES];
    int op_count = 0;
    bool matched_any = false;

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    for (int i = 0; i < g_device_count; i++) {
        device_config_t *d = &g_devices[i];
        if (!all) {
            if (!d->ieee_known || memcmp(d->ieee_addr, ieee, 8) != 0) continue;
        }
        matched_any = true;

        switch (mode) {
            case UART_OVERRIDE_AUTO:
                s_forced_temp[i] = 0;
                break;
            case UART_OVERRIDE_HIGH:
                s_forced_temp[i] = d->temp_high;
                break;
            case UART_OVERRIDE_LOW:
                s_forced_temp[i] = d->temp_low;
                break;
            case UART_OVERRIDE_TEMP:
                s_forced_temp[i] = temp;
                break;
            default:
                break;
        }

        if (s_zb_ready && d->enabled && d->connected) {
            if (s_forced_temp[i] != 0 || time_ok) {
                pending_valve_op_t *op = &ops[op_count++];
                memset(op, 0, sizeof(*op));
                op->short_addr = d->zb_short_addr;
                op->setpoint = s_forced_temp[i] ? s_forced_temp[i] : device_target_locked(i, &ti);
                strncpy(op->name, d->name, MAX_NAME_LEN);
                op->name[MAX_NAME_LEN - 1] = '\0';
                op->write_setpoint = true;
            }
        }
    }
    xSemaphoreGive(s_state_mutex);

    if (!all && !matched_any) return false;

    execute_pending_ops(ops, op_count);
    notify_status_changed();
    return true;
}

void valve_get_status(uint32_t req_id, uart_status_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    struct tm ti;
    bool time_ok = current_time_valid(&ti);
    uint32_t now_s = uptime_seconds();
    int64_t now_ms = uptime_ms();

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    out->id = req_id;
    out->uptime = now_s;
    out->time_valid = time_ok;
    out->pan_id = s_pan_id;
    out->channel = s_channel;

    if (s_permit_join_end_ms > now_ms) {
        int64_t rem_s = (s_permit_join_end_ms - now_ms + 999LL) / 1000LL;
        out->permit_join_rem = rem_s > 254 ? 254 : (uint8_t)rem_s;
    } else {
        out->permit_join_rem = 0;
    }

    out->device_count = g_device_count;
    for (int i = 0; i < g_device_count; i++) {
        uart_device_status_t *ds = &out->devices[i];
        strncpy(ds->name, g_devices[i].name, MAX_NAME_LEN);
        ds->name[MAX_NAME_LEN - 1] = '\0';
        memcpy(ds->ieee, g_devices[i].ieee_addr, 8);
        ds->ieee_known = g_devices[i].ieee_known;
        ds->enabled = g_devices[i].enabled;
        ds->connected = g_devices[i].connected;
        ds->short_addr = g_devices[i].zb_short_addr;
        if (s_forced_temp[i] != 0) {
            ds->target = s_forced_temp[i];
        } else if (time_ok) {
            ds->target = device_target_locked(i, &ti);
        } else {
            ds->target = UART_PROTO_TEMP_INVALID;
        }
        ds->local_temp = s_local_temp[i];
        ds->forced = s_forced_temp[i];
    }

    out->unknown_count = s_unknown_count;
    for (int i = 0; i < s_unknown_count; i++) {
        memcpy(out->unknown[i].ieee, s_unknown_devices[i].ieee, 8);
        out->unknown[i].short_addr = s_unknown_devices[i].short_addr;
        out->unknown[i].age_s = now_s >= s_unknown_devices[i].last_seen_s
                                    ? (now_s - s_unknown_devices[i].last_seen_s)
                                    : 0;
    }
    xSemaphoreGive(s_state_mutex);
}

bool valve_has_config(void) {
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    bool has = s_has_config;
    xSemaphoreGive(s_state_mutex);
    return has;
}

// 2. CHRONOTHERMOSTAT TASK (checks schedules for all devices)
void chronothermostat_task(void *pvParameters) {
    struct tm timeinfo;
    int last_minute = -1;
    int last_hour = -1;
    int last_temp_poll_min = -1;
    TickType_t last_resync = 0;
    bool warned_no_time = false;
    pending_valve_op_t ops[MAX_DEVICES];

    // Wait for Zigbee to be ready and valves to connect
    vTaskDelay(20000 / portTICK_PERIOD_MS);

    while (1) {
        bool time_ok = current_time_valid(&timeinfo);

        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        bool degraded = s_degraded;
        bool zb_ready = s_zb_ready;
        xSemaphoreGive(s_state_mutex);

#if CONFIG_VALVE_MODE_STANDALONE && CONFIG_VALVE_DEGRADED_RESTART_MINUTES > 0
        // WiFi is off after boot, so a missing config or clock can only be fixed by a restart
        if (degraded &&
            xTaskGetTickCount() >= pdMS_TO_TICKS(CONFIG_VALVE_DEGRADED_RESTART_MINUTES * 60 * 1000)) {
            ESP_LOGW(TAG, "[CHRONO] Config or time missing since boot: restarting to retry...");
            esp_restart();
        }
#else
        (void)degraded;
#endif

        // Without a valid clock the schedule is meaningless: leave the valves untouched
        if (!time_ok) {
            if (!warned_no_time) {
                ESP_LOGW(TAG, "[CHRONO] Time not synchronized: schedule suspended");
                warned_no_time = true;
            }
            vTaskDelay(10000 / portTICK_PERIOD_MS);
            continue;
        }
        warned_no_time = false;

        // Wait until Zigbee finishes formation/restore before running initial resync or polls
        if (!zb_ready) {
            vTaskDelay(2000 / portTICK_PERIOD_MS);
            continue;
        }

        // Periodic log and room-temperature poll every 5 minutes
        bool do_temp_poll = (timeinfo.tm_min % 5 == 0 && timeinfo.tm_min != last_temp_poll_min);
        if (do_temp_poll) {
            last_temp_poll_min = timeinfo.tm_min;
            char tbuf[64];
            get_timestamp(tbuf, sizeof(tbuf));

            int poll_count = 0;

            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            ESP_LOGI(TAG, "%s [CHRONO] Status | Devices: %d", tbuf, g_device_count);
            for (int i = 0; i < g_device_count; i++) {
                device_config_t *d = &g_devices[i];
                if (d->connected) {
                    pending_valve_op_t *op = &ops[poll_count++];
                    memset(op, 0, sizeof(*op));
                    op->short_addr = d->zb_short_addr;
                    op->read_local_temp = true;
                }
                if (!d->enabled) continue;
                int16_t target = device_target_locked(i, &timeinfo);
                if (s_local_temp[i] != UART_PROTO_TEMP_INVALID) {
                    ESP_LOGI(TAG, "  [%s] connected=%s addr=0x%04x target=%.1f C local=%.1f C%s",
                             d->name, d->connected ? "YES" : "NO",
                             (unsigned int)d->zb_short_addr, target / 100.0, s_local_temp[i] / 100.0,
                             s_forced_temp[i] ? " (forced)" : "");
                } else {
                    ESP_LOGI(TAG, "  [%s] connected=%s addr=0x%04x target=%.1f C%s",
                             d->name, d->connected ? "YES" : "NO",
                             (unsigned int)d->zb_short_addr, target / 100.0,
                             s_forced_temp[i] ? " (forced)" : "");
                }
            }
            xSemaphoreGive(s_state_mutex);

            execute_pending_ops(ops, poll_count);
        }

        // Check if a time-sync forced an immediate resync
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        bool force_resync = s_force_resync;
        if (s_force_resync) s_force_resync = false;
        xSemaphoreGive(s_state_mutex);

        // Every new minute (or forced resync), check if action is needed
        bool new_minute = (timeinfo.tm_min != last_minute || timeinfo.tm_hour != last_hour);
        if (new_minute || force_resync) {
            // Re-send the current target on the first run (devices restored from the
            // stack cache after a reboot have not received it) and periodically, so a
            // lost write does not leave a valve wrong until the next slot transition.
            bool resync = force_resync || last_minute == -1 ||
                          (CONFIG_VALVE_RESYNC_MINUTES > 0 &&
                           xTaskGetTickCount() - last_resync >= pdMS_TO_TICKS(CONFIG_VALVE_RESYNC_MINUTES * 60 * 1000));
            if (resync) last_resync = xTaskGetTickCount();

            int op_count = 0;
            bool slot_changed = false;

            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            for (int i = 0; i < g_device_count; i++) {
                device_config_t *d = &g_devices[i];
                if (!d->enabled || !d->connected) continue;

                bool transition = false;
                if (last_minute != -1 && new_minute) {
                    int16_t target_hour = config_get_current_temp(d, timeinfo.tm_hour, timeinfo.tm_min);
                    int16_t target_prev = config_get_current_temp(d, last_hour, last_minute);
                    transition = target_hour != target_prev;
                    if (transition) {
                        char tbuf[64];
                        get_timestamp(tbuf, sizeof(tbuf));
                        ESP_LOGI(TAG, "%s [CHRONO] Slot change! '%s' goes from %.1f C to %.1f C",
                                 tbuf, d->name, target_prev / 100.0, target_hour / 100.0);
                        s_forced_temp[i] = 0; // a slot transition ends the manual override
                        slot_changed = true;
                        pending_valve_op_t *op = &ops[op_count++];
                        memset(op, 0, sizeof(*op));
                        op->short_addr = d->zb_short_addr;
                        op->setpoint = target_hour;
                        strncpy(op->name, d->name, MAX_NAME_LEN);
                        op->name[MAX_NAME_LEN - 1] = '\0';
                        op->write_setpoint = true;
                    }
                }
                if (resync && !transition) {
                    ESP_LOGI(TAG, "[CHRONO] Re-sync '%s'", d->name);
                    pending_valve_op_t *op = &ops[op_count++];
                    memset(op, 0, sizeof(*op));
                    op->short_addr = d->zb_short_addr;
                    op->setpoint = device_target_locked(i, &timeinfo);
                    strncpy(op->name, d->name, MAX_NAME_LEN);
                    op->name[MAX_NAME_LEN - 1] = '\0';
                    op->write_setpoint = true;
                    if (last_minute == -1) op->read_local_temp = true;
                }
            }
            xSemaphoreGive(s_state_mutex);

            execute_pending_ops(ops, op_count);
            if (slot_changed) notify_status_changed();

            last_minute = timeinfo.tm_min;
            last_hour = timeinfo.tm_hour;
        }

        vTaskDelay(10000 / portTICK_PERIOD_MS);
    }
}

// 3. ZIGBEE ZCL ACTION HANDLER (local_temperature reads & reports)

static void update_device_local_temp(uint16_t short_addr, int16_t temp) {
    if (temp == UART_PROTO_TEMP_INVALID) return; // ZCL 0x8000 = invalid/unavailable

    bool changed = false;
    char dev_name[MAX_NAME_LEN] = {0};

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    for (int i = 0; i < g_device_count; i++) {
        if (g_devices[i].connected && g_devices[i].zb_short_addr == short_addr) {
            if (s_local_temp[i] != temp) {
                s_local_temp[i] = temp;
                changed = true;
            }
            strncpy(dev_name, g_devices[i].name, MAX_NAME_LEN);
            dev_name[MAX_NAME_LEN - 1] = '\0';
            break;
        }
    }
    xSemaphoreGive(s_state_mutex);

    if (dev_name[0] != '\0') {
        ESP_LOGI(TAG, "=> [%s] 0x%04x local_temp=%.2f C", dev_name, (unsigned int)short_addr, temp / 100.0);
        if (changed) notify_status_changed();
    }
}

static esp_err_t zb_action_handler(esp_zb_core_action_callback_id_t callback_id, const void *message) {
    if (!message) return ESP_ERR_INVALID_ARG;

    switch (callback_id) {
        case ESP_ZB_CORE_CMD_READ_ATTR_RESP_CB_ID: {
            const esp_zb_zcl_cmd_read_attr_resp_message_t *resp =
                (const esp_zb_zcl_cmd_read_attr_resp_message_t *)message;
            if (resp->info.status == ESP_ZB_ZCL_STATUS_SUCCESS &&
                resp->info.src_address.addr_type == ESP_ZB_ZCL_ADDR_TYPE_SHORT &&
                resp->info.cluster == ESP_ZB_ZCL_CLUSTER_ID_THERMOSTAT) {
                for (const esp_zb_zcl_read_attr_resp_variable_t *var = resp->variables; var; var = var->next) {
                    if (var->status == ESP_ZB_ZCL_STATUS_SUCCESS &&
                        var->attribute.id == ESP_ZB_ZCL_ATTR_THERMOSTAT_LOCAL_TEMPERATURE_ID &&
                        var->attribute.data.type == ESP_ZB_ZCL_ATTR_TYPE_S16 &&
                        var->attribute.data.value != NULL &&
                        var->attribute.data.size >= sizeof(int16_t)) {
                        int16_t temp = 0;
                        memcpy(&temp, var->attribute.data.value, sizeof(temp));
                        update_device_local_temp(resp->info.src_address.u.short_addr, temp);
                    }
                }
            }
            break;
        }

        case ESP_ZB_CORE_REPORT_ATTR_CB_ID: {
            const esp_zb_zcl_report_attr_message_t *rep = (const esp_zb_zcl_report_attr_message_t *)message;
            if (rep->status == ESP_ZB_ZCL_STATUS_SUCCESS &&
                rep->src_address.addr_type == ESP_ZB_ZCL_ADDR_TYPE_SHORT &&
                rep->cluster == ESP_ZB_ZCL_CLUSTER_ID_THERMOSTAT &&
                rep->attribute.id == ESP_ZB_ZCL_ATTR_THERMOSTAT_LOCAL_TEMPERATURE_ID &&
                rep->attribute.data.type == ESP_ZB_ZCL_ATTR_TYPE_S16 &&
                rep->attribute.data.value != NULL &&
                rep->attribute.data.size >= sizeof(int16_t)) {
                int16_t temp = 0;
                memcpy(&temp, rep->attribute.data.value, sizeof(temp));
                update_device_local_temp(rep->src_address.u.short_addr, temp);
            }
            break;
        }

        case ESP_ZB_CORE_CMD_WRITE_ATTR_RESP_CB_ID: {
            const esp_zb_zcl_cmd_write_attr_resp_message_t *resp =
                (const esp_zb_zcl_cmd_write_attr_resp_message_t *)message;
            uint16_t src_addr = (resp->info.src_address.addr_type == ESP_ZB_ZCL_ADDR_TYPE_SHORT)
                                    ? resp->info.src_address.u.short_addr
                                    : 0xFFFF;
            if (resp->info.status != ESP_ZB_ZCL_STATUS_SUCCESS) {
                ESP_LOGW(TAG, "=> Write attr response from 0x%04x cluster=0x%04x failed: status=0x%02x",
                         (unsigned int)src_addr,
                         (unsigned int)resp->info.cluster,
                         (unsigned int)resp->info.status);
                break;
            }
            bool all_ok = true;
            for (const esp_zb_zcl_write_attr_resp_variable_t *v = resp->variables; v != NULL; v = v->next) {
                if (v->status != ESP_ZB_ZCL_STATUS_SUCCESS) {
                    all_ok = false;
                    ESP_LOGW(TAG, "=> Write attr 0x%04x rejected by 0x%04x: status=0x%02x",
                             (unsigned int)v->attribute_id,
                             (unsigned int)src_addr,
                             (unsigned int)v->status);
                }
            }
            if (all_ok) {
                ESP_LOGI(TAG, "=> Write attr ACK from 0x%04x (cluster=0x%04x)",
                         (unsigned int)src_addr,
                         (unsigned int)resp->info.cluster);
            }
            break;
        }

        case ESP_ZB_CORE_CMD_DEFAULT_RESP_CB_ID: {
            const esp_zb_zcl_cmd_default_resp_message_t *resp =
                (const esp_zb_zcl_cmd_default_resp_message_t *)message;
            uint16_t src_addr = (resp->info.src_address.addr_type == ESP_ZB_ZCL_ADDR_TYPE_SHORT)
                                    ? resp->info.src_address.u.short_addr
                                    : 0xFFFF;
            if (resp->status_code != ESP_ZB_ZCL_STATUS_SUCCESS) {
                ESP_LOGW(TAG, "=> Default resp error from 0x%04x cluster=0x%04x cmd=0x%02x status=0x%02x",
                         (unsigned int)src_addr,
                         (unsigned int)resp->info.cluster,
                         (unsigned int)resp->resp_to_cmd,
                         (unsigned int)resp->status_code);
            }
            break;
        }

        default:
            ESP_LOGD(TAG, "Unhandled Zigbee action callback: 0x%x", callback_id);
            break;
    }
    return ESP_OK;
}

// 3b. ZIGBEE EVENT MANAGEMENT

static void bdb_start_top_level_commissioning_cb(uint8_t mode_mask) {
    ESP_ERROR_CHECK(esp_zb_bdb_start_top_level_commissioning(mode_mask));
}

static void mark_zb_ready_and_notify(void) {
    uint16_t pan_id = esp_zb_get_pan_id();
    uint8_t channel = esp_zb_get_current_channel();
    struct tm ti;
    bool time_ok = current_time_valid(&ti);

    void (*ready_cb)(uint16_t, uint8_t, bool, bool) = NULL;
    bool has_cfg = false;

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_zb_ready = true;
    s_pan_id = pan_id;
    s_channel = channel;
    has_cfg = s_has_config;
    ready_cb = s_hooks.on_zb_ready;
    xSemaphoreGive(s_state_mutex);

    if (ready_cb) {
        ready_cb(pan_id, channel, has_cfg, time_ok);
    }
}

void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal_struct) {
    uint32_t *p_sg_p = signal_struct->p_app_signal;
    esp_err_t err_status = signal_struct->esp_err_status;
    esp_zb_app_signal_type_t sig_type = *p_sg_p;

    switch (sig_type) {
        case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
            ESP_LOGI(TAG, "=> Zigbee: Initializing stack...");
            esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_INITIALIZATION);
            break;

        case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
        case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
            if (err_status == ESP_OK) {
                bool is_new = esp_zb_bdb_is_factory_new();
                ESP_LOGI(TAG, "=> Zigbee started (%s)",
                         is_new ? "NEW NETWORK" : "EXISTING NETWORK");

                if (is_new) {
                    ESP_LOGI(TAG, "=> Starting network formation...");
                    esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_FORMATION);
                } else {
                    ESP_LOGI(TAG, "=> Existing network found! Restoring cached states...");
                    zb_restore_connections();
                    mark_zb_ready_and_notify();
                    ESP_LOGI(TAG, "=> Opening pairing (%ds) for any new devices", CONFIG_VALVE_PERMIT_JOIN_SECONDS);
                    esp_zb_bdb_open_network(CONFIG_VALVE_PERMIT_JOIN_SECONDS);
                }
            } else {
                ESP_LOGE(TAG, "=> Zigbee start ERROR: %s", esp_err_to_name(err_status));
            }
            break;

        case ESP_ZB_BDB_SIGNAL_FORMATION:
            if (err_status == ESP_OK) {
                ESP_LOGI(TAG, "=> Network FORMED! PAN: 0x%04x, Channel: %d",
                         esp_zb_get_pan_id(), esp_zb_get_current_channel());
                esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
            } else {
                ESP_LOGW(TAG, "=> Formation failed: %s. Retrying in 1s...", esp_err_to_name(err_status));
                esp_zb_scheduler_alarm((esp_zb_callback_t)bdb_start_top_level_commissioning_cb,
                                       ESP_ZB_BDB_MODE_NETWORK_FORMATION, 1000);
            }
            break;

        case ESP_ZB_BDB_SIGNAL_STEERING:
            if (err_status == ESP_OK) {
                ESP_LOGI(TAG, "=> Coordinator READY! Network open for pairing.");
                mark_zb_ready_and_notify();
            }
            break;

        case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE: {
            esp_zb_zdo_signal_device_annce_params_t *annce =
                (esp_zb_zdo_signal_device_annce_params_t *)esp_zb_app_signal_get_params(p_sg_p);

            uint16_t short_addr = annce->device_short_addr;
            esp_zb_ieee_addr_t ieee;
            esp_zb_ieee_address_by_short(short_addr, ieee);

            char ieee_str[17];
            config_format_ieee(ieee, ieee_str);
            char tbuf[64];
            get_timestamp(tbuf, sizeof(tbuf));
            ESP_LOGI(TAG, "%s ================================================", tbuf);
            ESP_LOGI(TAG, "=> Device announced: 0x%04x (IEEE: %s)", (unsigned int)short_addr, ieee_str);

            bool matched = false;
            bool enabled = false;
            bool should_write = false;
            int16_t target = 0;
            char matched_name[MAX_NAME_LEN] = {0};
            void (*joined_cb)(const uint8_t[8], uint16_t, bool, const char *) = NULL;

            struct tm ti;
            bool time_ok = current_time_valid(&ti);

            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            joined_cb = s_hooks.on_device_joined;
            device_config_t *found = config_find_and_connect(ieee, short_addr);
            if (found) {
                matched = true;
                enabled = found->enabled;
                strncpy(matched_name, found->name, MAX_NAME_LEN);
                matched_name[MAX_NAME_LEN - 1] = '\0';
                pop_unknown_device_locked(ieee, NULL);
                if (enabled && time_ok) {
                    target = device_target_locked((int)(found - g_devices), &ti);
                    should_write = true;
                }
            } else {
                record_unknown_device_locked(ieee, short_addr, uptime_seconds());
            }
            xSemaphoreGive(s_state_mutex);

            if (matched) {
                ESP_LOGI(TAG, "=> MATCHING: '%s' -> 0x%04x", matched_name, (unsigned int)short_addr);
                blink_led(2, 80, 80); // Fast double blink on successful connection
                if (!enabled) {
                    ESP_LOGI(TAG, "=> '%s' is disabled in config: setpoint left untouched", matched_name);
                } else if (!time_ok) {
                    ESP_LOGW(TAG, "=> Time not synchronized: setpoint left untouched");
                } else if (should_write) {
                    ESP_LOGI(TAG, "=> Setting immediately %.1f C", target / 100.0);
                    // Already running inside the Zigbee task (esp_zb_lock held): send without re-locking or delaying.
                    zb_send_setpoint_locked(short_addr, target, matched_name);
                }
                zb_send_read_local_temp_locked(short_addr);
            } else {
                ESP_LOGW(TAG, "=> Device 0x%04x NOT found in JSON config!", (unsigned int)short_addr);
                ESP_LOGW(TAG, "   Update 'ieee' in config with: \"%s\"", ieee_str);
            }
            ESP_LOGI(TAG, "================================================");

            if (joined_cb) {
                joined_cb(ieee, short_addr, matched, matched ? matched_name : NULL);
            }
            notify_status_changed();
            break;
        }

        case ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS:
            if (err_status == ESP_OK) {
                uint8_t *duration = (uint8_t *)esp_zb_app_signal_get_params(p_sg_p);
                xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                s_permit_join_end_ms = *duration ? uptime_ms() + (int64_t)(*duration) * 1000LL : 0;
                xSemaphoreGive(s_state_mutex);

                if (*duration) {
                    ESP_LOGI(TAG, "=> Network OPEN for %d seconds (put the valve in pairing!)", *duration);
                } else {
                    ESP_LOGW(TAG, "=> Network CLOSED. Pairing not allowed.");
                }
                notify_status_changed();
            }
            break;

        default:
            ESP_LOGD(TAG, "Zigbee signal: 0x%x, status: %s", sig_type, esp_err_to_name(err_status));
            break;
    }
}

// 3c. BOOT BUTTON - cycles between temp_high and temp_low for all connected devices
static void zb_buttons_handler(switch_func_pair_t *button_func_pair) {
    static bool toggle_high = false;
    if (button_func_pair->func != SWITCH_ONOFF_TOGGLE_CONTROL) return;

    toggle_high = !toggle_high;
    ESP_LOGI(TAG, "*** BOOT pressed: forcing %s on all connected devices ***",
             toggle_high ? "HIGH" : "LOW");
    valve_set_override(true, NULL, toggle_high ? UART_OVERRIDE_HIGH : UART_OVERRIDE_LOW, 0);
}

#if CONFIG_VALVE_MODE_STANDALONE
// 4. WIFI (Standalone mode only)
static void wifi_apply_country_code(void) {
    esp_err_t err = esp_wifi_set_country_code(CONFIG_VALVE_WIFI_COUNTRY_CODE, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "=> Failed to set WiFi country code '%s': %s",
                 CONFIG_VALVE_WIFI_COUNTRY_CODE, esp_err_to_name(err));
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        xEventGroupSetBits(s_wifi_event_group, WIFI_STARTED_BIT);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = (wifi_event_sta_disconnected_t *)event_data;
        ESP_LOGW(TAG, "=> WiFi disconnected (reason: %d)", event->reason);
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        xEventGroupSetBits(s_wifi_event_group, WIFI_DISCONNECTED_BIT);
        if (s_wifi_auto_reconnect) {
            esp_wifi_connect();
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        wifi_ap_record_t ap_info;
        int8_t tx_power = 0;
        esp_wifi_get_max_tx_power(&tx_power);
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            ESP_LOGI(TAG, "=> WiFi Connected! IP: " IPSTR " (ch=%u, rssi=%d dBm, max_tx=%.2f dBm)",
                     IP2STR(&event->ip_info.ip), (unsigned int)ap_info.primary,
                     (int)ap_info.rssi, tx_power / 4.0);
        } else {
            ESP_LOGI(TAG, "=> WiFi Connected! IP: " IPSTR, IP2STR(&event->ip_info.ip));
        }
        xEventGroupClearBits(s_wifi_event_group, WIFI_DISCONNECTED_BIT);
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_log_diagnostic_scan(const char *target_ssid) {
    wifi_scan_config_t scan_cfg = {
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "=> Diagnostic scan failed: %s", esp_err_to_name(err));
        return;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num == 0) {
        ESP_LOGW(TAG, "=> Diagnostic scan found 0 APs (check antenna/power/RF)");
        return;
    }

    uint16_t fetch = ap_num > 12 ? 12 : ap_num;
    wifi_ap_record_t *recs = (wifi_ap_record_t *)calloc(fetch, sizeof(wifi_ap_record_t));
    if (!recs) return;

    if (esp_wifi_scan_get_ap_records(&fetch, recs) == ESP_OK) {
        bool target_seen = false;
        ESP_LOGI(TAG, "=> Diagnostic scan found %u AP(s) (showing %u):",
                 (unsigned int)ap_num, (unsigned int)fetch);
        for (uint16_t i = 0; i < fetch; i++) {
            bool match = (strncmp((const char *)recs[i].ssid, target_ssid, 32) == 0);
            if (match) target_seen = true;
            ESP_LOGI(TAG, "   [%s] ch=%u rssi=%d auth=%d%s",
                     (const char *)recs[i].ssid,
                     (unsigned int)recs[i].primary,
                     (int)recs[i].rssi,
                     (int)recs[i].authmode,
                     match ? " <-- TARGET" : "");
        }
        if (!target_seen) {
            ESP_LOGW(TAG, "=> Target SSID '%s' not seen in scan", target_ssid);
        }
    }
    free(recs);
}

static bool wifi_start_and_wait(void) {
    xEventGroupClearBits(s_wifi_event_group, WIFI_STARTED_BIT | WIFI_CONNECTED_BIT | WIFI_DISCONNECTED_BIT);
    ESP_ERROR_CHECK(esp_wifi_start());
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group, WIFI_STARTED_BIT,
                                           pdFALSE, pdTRUE, pdMS_TO_TICKS(5000));
    if (!(bits & WIFI_STARTED_BIT)) {
        ESP_LOGW(TAG, "=> Timed out waiting for WIFI_EVENT_STA_START");
        return false;
    }
    wifi_apply_country_code();
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    return true;
}

static bool wifi_init_and_connect_sta(const app_config_t *app_cfg) {
    s_wifi_event_group = xEventGroupCreate();
    configASSERT(s_wifi_event_group != NULL);
    s_wifi_auto_reconnect = false;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &s_wifi_evt_instance));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, &s_ip_evt_instance));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // Force WiFi config in RAM, ignoring corrupted flash (NVS) one
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    wifi_config_t wifi_config = {
        .sta = {
            .threshold.rssi = -127,
            .scan_method = WIFI_ALL_CHANNEL_SCAN,
            .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
            .threshold.authmode = WIFI_AUTH_OPEN,
            .pmf_cfg = {
                .capable = true,
                .required = false,
            },
        },
    };
    memcpy(wifi_config.sta.ssid, app_cfg->wifi_ssid,
           strnlen(app_cfg->wifi_ssid, sizeof(wifi_config.sta.ssid)));
    memcpy(wifi_config.sta.password, app_cfg->wifi_pass,
           strnlen(app_cfg->wifi_pass, sizeof(wifi_config.sta.password)));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_apply_country_code();
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    if (!wifi_start_and_wait()) return false;

    // Step across TX power levels (0.25 dBm units) so SuperMini ceramic-antenna boards
    // recover from RF self-interference/LDO droop at high TX power while distant boards
    // still get a higher-power fallback.
    const int8_t tx_steps[] = {
        CONFIG_VALVE_WIFI_MAX_TX_POWER,
        40,
        34,
        40,
        68,
        34,
    };
    const int num_attempts = (int)(sizeof(tx_steps) / sizeof(tx_steps[0]));

    for (int attempt = 0; attempt < num_attempts; attempt++) {
        if (attempt == 3) {
            ESP_LOGW(TAG, "=> Resetting Wi-Fi radio stack after %d failed attempts...", attempt);
            esp_wifi_stop();
            vTaskDelay(pdMS_TO_TICKS(500));
            if (!wifi_start_and_wait()) return false;
            esp_wifi_set_max_tx_power(tx_steps[attempt]);
            wifi_log_diagnostic_scan(app_cfg->wifi_ssid);
        }

        esp_wifi_set_max_tx_power(tx_steps[attempt]);
        xEventGroupClearBits(s_wifi_event_group, WIFI_DISCONNECTED_BIT);

        ESP_LOGI(TAG, "=> WiFi connect attempt %d/%d (max_tx=%.2f dBm)...",
                 attempt + 1, num_attempts, tx_steps[attempt] / 4.0);
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "=> esp_wifi_connect failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                               WIFI_CONNECTED_BIT | WIFI_DISCONNECTED_BIT,
                                               pdFALSE, pdFALSE,
                                               pdMS_TO_TICKS(10000));
        if (bits & WIFI_CONNECTED_BIT) {
            s_wifi_auto_reconnect = true;
            return true;
        }

        if (!(bits & WIFI_DISCONNECTED_BIT)) {
            ESP_LOGW(TAG, "=> WiFi connect attempt %d timed out", attempt + 1);
            esp_wifi_disconnect();
        }
        if (attempt + 1 < num_attempts) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    return false;
}

static void wifi_shutdown_sta(void) {
    s_wifi_auto_reconnect = false;
    esp_wifi_disconnect();
    esp_wifi_stop();
    if (s_wifi_evt_instance) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s_wifi_evt_instance);
        s_wifi_evt_instance = NULL;
    }
    if (s_ip_evt_instance) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, s_ip_evt_instance);
        s_ip_evt_instance = NULL;
    }
    esp_wifi_deinit();
}
#endif // CONFIG_VALVE_MODE_STANDALONE

// 5. ZIGBEE TASK (dedicated mandatory task)
static void esp_zb_task(void *pvParameters) {
    esp_zb_cfg_t zb_nwk_cfg = ESP_ZB_ZC_CONFIG();
    esp_zb_init(&zb_nwk_cfg);

    esp_zb_cluster_list_t *cluster_list = esp_zb_zcl_cluster_list_create();

    // Server clusters (Basic)
    esp_zb_attribute_list_t *basic_attr = esp_zb_basic_cluster_create(NULL);
    esp_zb_cluster_list_add_basic_cluster(cluster_list, basic_attr, ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);

    // Client clusters (Thermostat)
    // Most TRVs require the coordinator to have the Thermostat cluster (Client role)
    // to accept writes on their Thermostat Server attributes.
    esp_zb_attribute_list_t *thermo_attr = esp_zb_thermostat_cluster_create(NULL);
    esp_zb_cluster_list_add_thermostat_cluster(cluster_list, thermo_attr, ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE);

    esp_zb_ep_list_t *ep_list = esp_zb_ep_list_create();
    esp_zb_endpoint_config_t ep_cfg = {
        .endpoint = HA_VALVE_REGULATOR_ENDPOINT,
        .app_profile_id = ESP_ZB_AF_HA_PROFILE_ID,
        .app_device_id = ESP_ZB_HA_HOME_GATEWAY_DEVICE_ID,
    };
    esp_zb_ep_list_add_ep(ep_list, cluster_list, ep_cfg);
    esp_zb_device_register(ep_list);
    esp_zb_core_action_handler_register(zb_action_handler);

#if CONFIG_VALVE_ZB_SCAN_ALL_CHANNELS
    esp_zb_set_primary_network_channel_set(ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK);
#else
    esp_zb_set_primary_network_channel_set(1l << CONFIG_VALVE_ZB_PRIMARY_CHANNEL);
#endif

    ESP_ERROR_CHECK(esp_zb_start(false));
    ESP_LOGI(TAG, "=> Zigbee stack started. Entering main loop...");
    esp_zb_stack_main_loop();
}

// 6. MAIN
void app_main(void) {
    s_state_mutex = xSemaphoreCreateMutex();
    configASSERT(s_state_mutex != NULL);
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    init_local_temps_locked();
    xSemaphoreGive(s_state_mutex);

    // Initialize LED early
    gpio_reset_pin(BOARD_LED_GPIO);
    gpio_set_direction(BOARD_LED_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(BOARD_LED_GPIO, 0);

    // PHASE 1: NVS & Runtime Config
#if CONFIG_VALVE_MODE_STANDALONE
    ESP_LOGI(TAG, "[1/6] Initializing NVS...");
#else
    ESP_LOGI(TAG, "Initializing NVS...");
#endif
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

#if CONFIG_VALVE_MODE_STANDALONE
    app_config_init(&s_app_cfg);
    TAG = s_app_cfg.device_name;
    app_config_start_console_task();

    ESP_LOGI(TAG, "=============================================");
    ESP_LOGI(TAG, " ZIGBEE CHRONOTHERMOSTAT - ESP32-C6");
    ESP_LOGI(TAG, "=============================================");

    bool cfg_ok = false;
    bool time_ok = false;

    if (!s_app_cfg.has_wifi) {
        ESP_LOGW(TAG, "[2/6] WiFi not configured in NVS or secrets.h.");
        ESP_LOGW(TAG, "=> Configure WiFi & BASE_URL via the Web Flasher (NVS) or serial console ('CFG SET ...') and reboot.");
    } else {
        // PHASE 2: WiFi
        ESP_LOGI(TAG, "[2/6] Starting WiFi...");
        bool wifi_ok = wifi_init_and_connect_sta(&s_app_cfg);

        if (wifi_ok) {
            ESP_LOGI(TAG, "   IP obtained. Waiting 1s for DNS...");
            vTaskDelay(pdMS_TO_TICKS(1000)); // allow DNS to stabilize

            // PHASE 3: SNTP (sync time first so TLS certificate validity checks work)
            ESP_LOGI(TAG, "[3/6] SNTP Synchronization...");
            esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
            esp_sntp_setservername(0, CONFIG_VALVE_NTP_SERVER);
            esp_sntp_init();

            struct tm timeinfo;
            int retry = 0;
            while (retry++ < 30) {
                if (current_time_valid(&timeinfo)) break;
                ESP_LOGI(TAG, "   Waiting for SNTP... (%d/30)", retry);
                vTaskDelay(1000 / portTICK_PERIOD_MS);
            }
            setenv("TZ", CONFIG_VALVE_TIMEZONE, 1);
            tzset();
            time_ok = current_time_valid(&timeinfo);
            char tbuf[32];
            strftime(tbuf, sizeof(tbuf), "%d/%m/%Y %H:%M:%S", &timeinfo);
            if (time_ok) {
                ESP_LOGI(TAG, "=> TIME SYNCHRONIZED: %s", tbuf);
                blink_led(1, 1000, 0); // 1s blink for time sync
            } else {
                ESP_LOGW(TAG, "=> SNTP failed. Time: %s", tbuf);
            }

            // PHASE 4: Download JSON config (HTTPS validated against the CA bundle)
            int loaded_devices = 0;
            if (!s_app_cfg.has_base_url) {
                ESP_LOGW(TAG, "[4/6] BASE_URL not configured! Skipping JSON download.");
            } else {
                char config_url[APP_CFG_URL_MAX + 32];
                snprintf(config_url, sizeof(config_url), "%s/raw/branch/main/config.json",
                         s_app_cfg.base_url);
                ESP_LOGI(TAG, "[4/6] Downloading JSON config from: %s", config_url);
                cfg_ok = config_load_from_url(config_url);
                if (cfg_ok) {
                    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                    s_has_config = true;
                    loaded_devices = g_device_count;
                    xSemaphoreGive(s_state_mutex);
                    ESP_LOGI(TAG, "=> Loaded %d devices from JSON (%s)", loaded_devices, config_url);
                } else {
                    ESP_LOGW(TAG, "=> JSON download failed (%s)! Continuing without config.", config_url);
                }
            }

            // Visual feedback: blink X times (X = devices found in config)
            if (cfg_ok) {
                ESP_LOGI(TAG, "=> WiFi & Config OK: Blinking %d times...", loaded_devices);
                blink_led(loaded_devices, 150, 150);
            }

            esp_sntp_stop();
        } else {
            ESP_LOGW(TAG, "   WiFi failed after all attempts! Skipping SNTP & config download.");
        }

        // PHASE 5: Turn off WiFi completely (free radio for Zigbee)
        ESP_LOGI(TAG, "[5/6] Turning off WiFi (free radio for Zigbee)...");
        wifi_shutdown_sta();
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_degraded = !cfg_ok || !time_ok;
    bool degraded = s_degraded;
    xSemaphoreGive(s_state_mutex);

    if (degraded && CONFIG_VALVE_DEGRADED_RESTART_MINUTES > 0) {
        ESP_LOGW(TAG, "=> Degraded start: will restart in %d min to retry config/time",
                 CONFIG_VALVE_DEGRADED_RESTART_MINUTES);
    }

    // PHASE 6: Start Zigbee
    ESP_LOGI(TAG, "[6/6] Starting Zigbee Coordinator...");
#else
    ESP_LOGI(TAG, "=============================================");
    ESP_LOGI(TAG, " ZIGBEE CHRONOTHERMOSTAT - ESP32-C6");
    ESP_LOGI(TAG, "=============================================");

    // Companion mode: Wi-Fi is never initialized; time and config arrive over UART from ESP32-C3.
    setenv("TZ", CONFIG_VALVE_TIMEZONE, 1);
    tzset();

    ESP_LOGI(TAG, "[1/3] Loading fallback config from NVS (if any)...");
    if (uart_bridge_load_saved_config()) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        int loaded = g_device_count;
        xSemaphoreGive(s_state_mutex);
        if (loaded > 0) blink_led(loaded, 150, 150);
    }

    ESP_LOGI(TAG, "[2/3] Starting Companion UART bridge...");
    uart_bridge_start();

    ESP_LOGI(TAG, "[3/3] Starting Zigbee Coordinator (dedicated 2.4 GHz radio)...");
#endif
    esp_zb_platform_config_t config = {
        .radio_config = ESP_ZB_DEFAULT_RADIO_CONFIG(),
        .host_config = ESP_ZB_DEFAULT_HOST_CONFIG(),
    };
    ESP_ERROR_CHECK(esp_zb_platform_config(&config));

    static switch_func_pair_t button_func_pair[] = {
        {GPIO_INPUT_IO_TOGGLE_SWITCH, SWITCH_ONOFF_TOGGLE_CONTROL}};
    switch_driver_init(button_func_pair, PAIR_SIZE(button_func_pair), zb_buttons_handler);

    xTaskCreate(chronothermostat_task, "task_crono", 4096, NULL, 5, NULL);
    xTaskCreate(esp_zb_task, "Zigbee_main", 6144, NULL, 5, NULL);
}
