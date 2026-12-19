/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */

#include "app_config.h"

#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include <stdio.h>
#include <string.h>

#if __has_include("secrets.h")
#include "secrets.h"
#endif

#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASS
#define WIFI_PASS ""
#endif
#ifndef BASE_URL
#define BASE_URL ""
#endif
#ifndef DEVICE_NAME
#define DEVICE_NAME ""
#endif

static const char *TAG = "APP_CONFIG";
static app_config_t s_active_cfg;

static bool is_placeholder_or_empty(const char *s, const char *placeholder) {
    if (!s || s[0] == '\0') {
        return true;
    }
    return placeholder && strcmp(s, placeholder) == 0;
}

static void copy_trimmed_url(char *dst, size_t dst_size, const char *src) {
    if (dst != src) {
        snprintf(dst, dst_size, "%s", src ? src : "");
    }
    size_t len = strlen(dst);
    while (len > 0 && dst[len - 1] == '/') {
        dst[--len] = '\0';
    }
}

static bool read_nvs_str(nvs_handle_t handle, const char *key, char *out, size_t out_size) {
    size_t len = out_size;
    esp_err_t err = nvs_get_str(handle, key, out, &len);
    return err == ESP_OK;
}

static esp_err_t save_nvs_str(const char *key, const char *val) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(APP_CFG_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(handle, key, val);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

void app_config_init(app_config_t *out) {
    memset(out, 0, sizeof(*out));

    nvs_handle_t handle;
    bool nvs_ok = (nvs_open(APP_CFG_NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK);

    bool ssid_from_nvs = nvs_ok && read_nvs_str(handle, "wifi_ssid", out->wifi_ssid, sizeof(out->wifi_ssid));
    bool pass_from_nvs = nvs_ok && read_nvs_str(handle, "wifi_pass", out->wifi_pass, sizeof(out->wifi_pass));
    bool url_from_nvs = nvs_ok && read_nvs_str(handle, "base_url", out->base_url, sizeof(out->base_url));
    bool name_from_nvs = nvs_ok && read_nvs_str(handle, "device_name", out->device_name, sizeof(out->device_name));

    if (nvs_ok) {
        nvs_close(handle);
    }

    if (!ssid_from_nvs && !is_placeholder_or_empty(WIFI_SSID, "YOUR_WIFI_NAME")) {
        snprintf(out->wifi_ssid, sizeof(out->wifi_ssid), "%s", WIFI_SSID);
    }
    if (!pass_from_nvs && !is_placeholder_or_empty(WIFI_PASS, "YOUR_WIFI_PASSWORD")) {
        snprintf(out->wifi_pass, sizeof(out->wifi_pass), "%s", WIFI_PASS);
    }
    if (!url_from_nvs && !is_placeholder_or_empty(BASE_URL, "YOUR_BASE_URL")) {
        copy_trimmed_url(out->base_url, sizeof(out->base_url), BASE_URL);
    } else if (url_from_nvs) {
        copy_trimmed_url(out->base_url, sizeof(out->base_url), out->base_url);
    }
    if (!name_from_nvs && !is_placeholder_or_empty(DEVICE_NAME, "YOUR_DEVICE_NAME")) {
        snprintf(out->device_name, sizeof(out->device_name), "%s", DEVICE_NAME);
    }

    if (out->device_name[0] == '\0') {
        snprintf(out->device_name, sizeof(out->device_name), "ZIGBEE_COORD");
    }

    out->has_wifi = out->wifi_ssid[0] != '\0';
    out->has_base_url = out->base_url[0] != '\0';
    s_active_cfg = *out;

    ESP_LOGI(TAG, "Config loaded: name='%s' ssid=%s base_url=%s",
             out->device_name,
             out->has_wifi ? out->wifi_ssid : "(unset)",
             out->has_base_url ? out->base_url : "(unset)");
}

static void handle_cfg_line(char *line) {
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        line[--len] = '\0';
    }
    if (strncmp(line, "CFG ", 4) != 0) {
        return;
    }

    const char *cmd = line + 4;
    if (strcmp(cmd, "GET") == 0) {
        ESP_LOGI(TAG, "CFG name=\"%s\" ssid=\"%s\" pass=%s url=\"%s\"",
                 s_active_cfg.device_name,
                 s_active_cfg.wifi_ssid,
                 s_active_cfg.wifi_pass[0] ? "****" : "(empty)",
                 s_active_cfg.base_url);
    } else if (strncmp(cmd, "SET ", 4) == 0) {
        const char *kv = cmd + 4;
        esp_err_t err = ESP_ERR_INVALID_ARG;
        if (strncmp(kv, "ssid=", 5) == 0) {
            snprintf(s_active_cfg.wifi_ssid, sizeof(s_active_cfg.wifi_ssid), "%s", kv + 5);
            err = save_nvs_str("wifi_ssid", s_active_cfg.wifi_ssid);
        } else if (strncmp(kv, "pass=", 5) == 0) {
            snprintf(s_active_cfg.wifi_pass, sizeof(s_active_cfg.wifi_pass), "%s", kv + 5);
            err = save_nvs_str("wifi_pass", s_active_cfg.wifi_pass);
        } else if (strncmp(kv, "url=", 4) == 0) {
            copy_trimmed_url(s_active_cfg.base_url, sizeof(s_active_cfg.base_url), kv + 4);
            err = save_nvs_str("base_url", s_active_cfg.base_url);
        } else if (strncmp(kv, "name=", 5) == 0) {
            snprintf(s_active_cfg.device_name, sizeof(s_active_cfg.device_name), "%s", kv + 5);
            err = save_nvs_str("device_name", s_active_cfg.device_name);
        }
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "CFG OK: saved to NVS");
        } else {
            ESP_LOGE(TAG, "CFG ERR: %s", esp_err_to_name(err));
        }
    } else if (strcmp(cmd, "SAVE") == 0) {
        ESP_LOGI(TAG, "CFG OK: committed");
    } else if (strcmp(cmd, "CLEAR") == 0) {
        nvs_handle_t handle;
        esp_err_t err = nvs_open(APP_CFG_NVS_NAMESPACE, NVS_READWRITE, &handle);
        if (err == ESP_OK) {
            err = nvs_erase_all(handle);
            if (err == ESP_OK) {
                err = nvs_commit(handle);
            }
            nvs_close(handle);
        }
        if (err == ESP_OK) {
            memset(&s_active_cfg, 0, sizeof(s_active_cfg));
            ESP_LOGI(TAG, "CFG OK: NVS cleared");
        } else {
            ESP_LOGE(TAG, "CFG ERR: %s", esp_err_to_name(err));
        }
    } else if (strcmp(cmd, "REBOOT") == 0) {
        ESP_LOGI(TAG, "CFG OK: rebooting...");
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else {
        ESP_LOGI(TAG, "Commands: CFG GET | CFG SET ssid=.. | pass=.. | url=.. | name=.. | CFG CLEAR | CFG REBOOT");
    }
}

static void console_task(void *pvParameters) {
    (void)pvParameters;
    char line[256];
    while (1) {
        if (fgets(line, sizeof(line), stdin) != NULL) {
            handle_cfg_line(line);
        } else {
            clearerr(stdin);
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}

void app_config_start_console_task(void) {
    xTaskCreate(console_task, "cfg_console", 3072, NULL, tskIDLE_PRIORITY + 1, NULL);
}
