/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */
#pragma once

#include "esp_zigbee_core.h"
#include "switch_driver.h"
#include "uart_proto.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Zigbee configuration (see Kconfig.projbuild for tunable values) */
#define MAX_CHILDREN CONFIG_VALVE_ZB_MAX_CHILDREN            /* the max amount of connected devices */
#define INSTALLCODE_POLICY_ENABLE false                      /* enable the install code policy for security */
#define HA_VALVE_REGULATOR_ENDPOINT CONFIG_VALVE_ZB_ENDPOINT /* valve regulator device endpoint */

/* Basic manufacturer information */
#define ESP_MANUFACTURER_NAME "\x09" \
                              "ESPRESSIF"             /* Customized manufacturer name */
#define ESP_MODEL_IDENTIFIER "\x07" CONFIG_IDF_TARGET /* Customized model identifier */

#define ESP_ZB_ZC_CONFIG()                                \
    {                                                     \
        .esp_zb_role = ESP_ZB_DEVICE_TYPE_COORDINATOR,    \
        .install_code_policy = INSTALLCODE_POLICY_ENABLE, \
        .nwk_cfg.zczr_cfg = {                             \
            .max_children = MAX_CHILDREN,                 \
        },                                                \
    }

#define ESP_ZB_DEFAULT_RADIO_CONFIG()       \
    {                                       \
        .radio_mode = ZB_RADIO_MODE_NATIVE, \
    }

#define ESP_ZB_DEFAULT_HOST_CONFIG()                          \
    {                                                         \
        .host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE, \
    }

/*
 * Optional event hooks used by Companion (UART) mode; NULL in Standalone mode.
 *
 * IMPORTANT: Hooks may be invoked from the Zigbee task while `esp_zb_lock` is
 * held (never while `s_state_mutex` is held). Callbacks MUST be non-blocking
 * (e.g., enqueue a notification or wake a task) and MUST NEVER call
 * `esp_zb_lock_acquire()` or block on a task that calls `valve_*` APIs.
 */
typedef struct {
    void (*on_zb_ready)(uint16_t pan_id, uint8_t channel, bool has_config, bool time_valid);
    void (*on_device_joined)(const uint8_t ieee[8], uint16_t short_addr, bool matched, const char *name);
    void (*on_status_changed)(void);
} valve_event_hooks_t;

void valve_register_hooks(const valve_event_hooks_t *hooks);

/**
 * Thread-safe live config reload. Parses `json` into temporary storage first so invalid
 * JSON never clobbers the active config, preserves active Zigbee connections and local
 * temperatures by IEEE, and immediately applies setpoints to connected enabled valves.
 */
bool valve_apply_config_json(const char *json, int len, char *err_buf, size_t err_len);

/** Sets system wall-clock time (UTC epoch) and optional POSIX timezone string. */
bool valve_set_time(int64_t epoch, const char *tz);

/** Opens Zigbee pairing for `seconds` (1..254) or closes it (`0`). */
bool valve_permit_join(uint8_t seconds);

/** Applies a manual override (AUTO/HIGH/LOW/TEMP) globally or to a single IEEE device. */
bool valve_set_override(bool all, const uint8_t ieee[8], uart_override_mode_t mode, int16_t temp);

/** Snapshots current coordinator, valve, and unknown-device state into `out`. */
void valve_get_status(uint32_t req_id, uart_status_t *out);

/** Returns true once at least one valid configuration has been loaded. */
bool valve_has_config(void);
