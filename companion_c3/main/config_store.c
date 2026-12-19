/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */

#include "config_store.h"
#include "config_parser.h"
#include "uart_proto.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "CONFIG_STORE";

#define NVS_NS "valve_web"
#define NVS_KEY "config_json"
#define DEFAULT_CONFIG_JSON "{\"devices\":[]}"

static SemaphoreHandle_t s_mutex = NULL;
static char s_config_buf[CONFIG_STORE_MAX_SIZE + 1];
static int s_config_len = 0;

static void set_default_locked(void) {
    s_config_len = (int)strlen(DEFAULT_CONFIG_JSON);
    memcpy(s_config_buf, DEFAULT_CONFIG_JSON, (size_t)s_config_len + 1);
}

void config_store_init(void) {
    s_mutex = xSemaphoreCreateMutex();
    configASSERT(s_mutex != NULL);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    set_default_locked();

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        size_t req = 0;
        err = nvs_get_blob(h, NVS_KEY, NULL, &req);
        if (err == ESP_OK && req > 0 && req <= CONFIG_STORE_MAX_SIZE) {
            err = nvs_get_blob(h, NVS_KEY, s_config_buf, &req);
            if (err == ESP_OK) {
                s_config_buf[req] = '\0';
                device_config_t *tmp = (device_config_t *)calloc(MAX_DEVICES, sizeof(device_config_t));
                int count = 0;
                if (tmp && config_parse_json_into(s_config_buf, (int)req, tmp, MAX_DEVICES, &count)) {
                    s_config_len = (int)req;
                    ESP_LOGI(TAG, "Loaded config from NVS (%d bytes, %d devices)", s_config_len, count);
                } else {
                    ESP_LOGW(TAG, "Stored NVS config invalid; falling back to empty config");
                    set_default_locked();
                }
                free(tmp);
            } else {
                ESP_LOGW(TAG, "Failed reading NVS config blob (%s); falling back to empty config",
                         esp_err_to_name(err));
                set_default_locked();
            }
        }
        nvs_close(h);
    } else {
        ESP_LOGI(TAG, "No saved config in NVS (%s); starting with empty config", esp_err_to_name(err));
    }
    xSemaphoreGive(s_mutex);
}

int config_store_get(char *out, size_t out_size) {
    if (!out || out_size == 0) return -1;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int len = s_config_len;
    if ((size_t)len + 1 > out_size) {
        xSemaphoreGive(s_mutex);
        return -1;
    }
    memcpy(out, s_config_buf, (size_t)len + 1);
    xSemaphoreGive(s_mutex);
    return len;
}

bool config_store_set(const char *json, int len, char *err_buf, size_t err_len) {
    if (!json || len <= 0) {
        if (err_buf && err_len > 0) snprintf(err_buf, err_len, "empty_config");
        return false;
    }
    if (len > CONFIG_STORE_MAX_SIZE) {
        if (err_buf && err_len > 0) snprintf(err_buf, err_len, "config_too_large");
        return false;
    }

    device_config_t *tmp = (device_config_t *)calloc(MAX_DEVICES, sizeof(device_config_t));
    char *frame_check = (char *)malloc(UART_PROTO_MAX_LINE);
    if (!tmp || !frame_check) {
        free(tmp);
        free(frame_check);
        if (err_buf && err_len > 0) snprintf(err_buf, err_len, "oom");
        return false;
    }
    int count = 0;
    // Validate both schema (config_parse_json_into) and strict single-object UART framing.
    bool valid = (uart_proto_build_set_config(frame_check, UART_PROTO_MAX_LINE, 1, json, len) > 0) &&
                 config_parse_json_into(json, len, tmp, MAX_DEVICES, &count);
    free(tmp);
    free(frame_check);
    if (!valid) {
        if (err_buf && err_len > 0) snprintf(err_buf, err_len, "invalid_config");
        return false;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool unchanged = (len == s_config_len && memcmp(s_config_buf, json, (size_t)len) == 0);
    if (!unchanged) {
        nvs_handle_t h;
        esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
        if (err != ESP_OK) {
            xSemaphoreGive(s_mutex);
            if (err_buf && err_len > 0) snprintf(err_buf, err_len, "nvs_open_failed");
            return false;
        }
        err = nvs_set_blob(h, NVS_KEY, json, (size_t)len);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
        if (err != ESP_OK) {
            xSemaphoreGive(s_mutex);
            if (err_buf && err_len > 0) snprintf(err_buf, err_len, "nvs_write_failed");
            return false;
        }
        memcpy(s_config_buf, json, (size_t)len);
        s_config_buf[len] = '\0';
        s_config_len = len;
        ESP_LOGI(TAG, "Saved config to NVS (%d bytes, %d devices)", len, count);
    }
    xSemaphoreGive(s_mutex);
    return true;
}
