/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */

#pragma once

#include <stdbool.h>

#define APP_CFG_NVS_NAMESPACE "app_cfg"

#define APP_CFG_SSID_MAX 33
#define APP_CFG_PASS_MAX 65
#define APP_CFG_URL_MAX 192
#define APP_CFG_NAME_MAX 32

typedef struct {
    char wifi_ssid[APP_CFG_SSID_MAX];
    char wifi_pass[APP_CFG_PASS_MAX];
    char base_url[APP_CFG_URL_MAX];
    char device_name[APP_CFG_NAME_MAX];
    bool has_wifi;
    bool has_base_url;
} app_config_t;

/**
 * Loads runtime configuration from NVS ("app_cfg" namespace), falling back
 * to compile-time secrets.h values when a key is not stored in NVS (ignoring
 * unmodified "YOUR_..." placeholder strings from secrets.example).
 */
void app_config_init(app_config_t *out);

/**
 * Starts a background task listening on stdin for "CFG ..." commands
 * (CFG GET, CFG SET ssid=..., pass=..., url=..., name=..., CFG CLEAR, CFG REBOOT).
 */
void app_config_start_console_task(void);
