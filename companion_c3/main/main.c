/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */

#include "app_config.h"
#include "c6_link.h"
#include "config_store.h"
#include "web_server.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

static const char *TAG = "VALVE_WEB_C3";
static app_config_t s_app_cfg;

static void sntp_sync_cb(struct timeval *tv) {
    (void)tv;
    ESP_LOGI(TAG, "SNTP synchronized; notifying C6 link");
    c6_link_notify_time_synced();
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "Wi-Fi STA started, connecting...");
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)event_data;
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason: %d), reconnecting...", ev->reason);
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)event_data;
#if CONFIG_COMPANION_HTTP_PORT == 80
        ESP_LOGI(TAG, "Wi-Fi connected! Web UI: http://" IPSTR "/", IP2STR(&ev->ip_info.ip));
#else
        ESP_LOGI(TAG, "Wi-Fi connected! Web UI: http://" IPSTR ":%d/",
                 IP2STR(&ev->ip_info.ip), CONFIG_COMPANION_HTTP_PORT);
#endif
        // Trigger an immediate SNTP poll instead of waiting through initial DNS backoff.
        if (esp_sntp_enabled()) esp_sntp_restart();
    }
}

static void wifi_init_sta(const app_config_t *app_cfg) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    wifi_config_t wifi_cfg = {
        .sta = {
            .threshold.rssi = -127,
            .scan_method = WIFI_FAST_SCAN,
            .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
            .threshold.authmode = WIFI_AUTH_OPEN,
        },
    };
    memcpy(wifi_cfg.sta.ssid, app_cfg->wifi_ssid,
           strnlen(app_cfg->wifi_ssid, sizeof(wifi_cfg.sta.ssid)));
    memcpy(wifi_cfg.sta.password, app_cfg->wifi_pass,
           strnlen(app_cfg->wifi_pass, sizeof(wifi_cfg.sta.password)));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
}

static void sntp_init_clock(void) {
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, CONFIG_COMPANION_NTP_SERVER);
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();
}

void app_main(void) {
    // Configure TZ before spawning any tasks that call localtime_r().
    setenv("TZ", CONFIG_COMPANION_TIMEZONE, 1);
    tzset();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    app_config_init(&s_app_cfg);
    TAG = s_app_cfg.device_name;
    app_config_start_console_task();

    ESP_LOGI(TAG, "=============================================");
    ESP_LOGI(TAG, " ZIGBEE VALVE WEB COMPANION - ESP32-C3");
    ESP_LOGI(TAG, "=============================================");

    config_store_init();
    c6_link_start();

    if (!s_app_cfg.has_wifi) {
        ESP_LOGW(TAG, "Wi-Fi not configured in NVS or secrets.h.");
        ESP_LOGW(TAG, "=> Configure Wi-Fi via the Web Flasher (NVS) or serial console ('CFG SET ...') and reboot.");
        return;
    }

    wifi_init_sta(&s_app_cfg);
    sntp_init_clock();
    web_server_start();
}
