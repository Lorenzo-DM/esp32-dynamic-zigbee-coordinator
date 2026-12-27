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
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

static const char *TAG = "VALVE_WEB_C3";
static app_config_t s_app_cfg;

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_DISCONNECTED_BIT BIT1
#define WIFI_STARTED_BIT BIT2

static EventGroupHandle_t s_wifi_event_group;

static void wifi_apply_country_code(void) {
    esp_err_t err = esp_wifi_set_country_code(CONFIG_COMPANION_WIFI_COUNTRY_CODE, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to set Wi-Fi country code '%s': %s",
                 CONFIG_COMPANION_WIFI_COUNTRY_CODE, esp_err_to_name(err));
    }
}

static void sntp_sync_cb(struct timeval *tv) {
    (void)tv;
    ESP_LOGI(TAG, "SNTP synchronized; notifying C6 link");
    c6_link_notify_time_synced();
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        xEventGroupSetBits(s_wifi_event_group, WIFI_STARTED_BIT);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)event_data;
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason: %d)", ev->reason);
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        xEventGroupSetBits(s_wifi_event_group, WIFI_DISCONNECTED_BIT);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)event_data;
        wifi_ap_record_t ap_info;
        int8_t tx_power = 0;
        esp_wifi_get_max_tx_power(&tx_power);
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            ESP_LOGI(TAG, "Wi-Fi connected! (ch=%u, rssi=%d dBm, max_tx=%.2f dBm)",
                     (unsigned int)ap_info.primary, (int)ap_info.rssi, tx_power / 4.0);
        }
#if CONFIG_COMPANION_HTTP_PORT == 80
        ESP_LOGI(TAG, "Web UI: http://" IPSTR "/", IP2STR(&ev->ip_info.ip));
#else
        ESP_LOGI(TAG, "Web UI: http://" IPSTR ":%d/",
                 IP2STR(&ev->ip_info.ip), CONFIG_COMPANION_HTTP_PORT);
#endif
        xEventGroupClearBits(s_wifi_event_group, WIFI_DISCONNECTED_BIT);
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        // Trigger an immediate SNTP poll instead of waiting through initial DNS backoff.
        if (esp_sntp_enabled()) esp_sntp_restart();
    }
}

static void wifi_log_diagnostic_scan(const char *target_ssid) {
    wifi_scan_config_t scan_cfg = {
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Diagnostic scan failed: %s", esp_err_to_name(err));
        return;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num == 0) {
        ESP_LOGW(TAG, "Diagnostic scan found 0 APs (check antenna/power/RF)");
        return;
    }

    uint16_t fetch = ap_num > 12 ? 12 : ap_num;
    wifi_ap_record_t *recs = (wifi_ap_record_t *)calloc(fetch, sizeof(wifi_ap_record_t));
    if (!recs) return;

    if (esp_wifi_scan_get_ap_records(&fetch, recs) == ESP_OK) {
        bool target_seen = false;
        ESP_LOGI(TAG, "Diagnostic scan found %u AP(s) (showing %u):",
                 (unsigned int)ap_num, (unsigned int)fetch);
        for (uint16_t i = 0; i < fetch; i++) {
            bool match = (strncmp((const char *)recs[i].ssid, target_ssid, 32) == 0);
            if (match) target_seen = true;
            ESP_LOGI(TAG, "  [%s] ch=%u rssi=%d auth=%d%s",
                     (const char *)recs[i].ssid,
                     (unsigned int)recs[i].primary,
                     (int)recs[i].rssi,
                     (int)recs[i].authmode,
                     match ? " <-- TARGET" : "");
        }
        if (!target_seen) {
            ESP_LOGW(TAG, "Target SSID '%s' not seen in scan", target_ssid);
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
        ESP_LOGW(TAG, "Timed out waiting for WIFI_EVENT_STA_START");
        return false;
    }
    wifi_apply_country_code();
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    return true;
}

static void wifi_connect_task(void *pvParameters) {
    (void)pvParameters;
    const int8_t tx_steps[] = {
        CONFIG_COMPANION_WIFI_MAX_TX_POWER,
        40,
        34,
        40,
        68,
        34,
    };
    const unsigned int num_steps = (unsigned int)(sizeof(tx_steps) / sizeof(tx_steps[0]));
    unsigned int fail_count = 0;

    while (!wifi_start_and_wait()) {
        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    while (1) {
        unsigned int step = fail_count % num_steps;
        if (fail_count > 0 && (fail_count % 3U) == 0) {
            ESP_LOGW(TAG, "Resetting Wi-Fi radio stack after %u failed attempts...", fail_count);
            esp_wifi_stop();
            vTaskDelay(pdMS_TO_TICKS(500));
            if (!wifi_start_and_wait()) {
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }
            esp_wifi_set_max_tx_power(tx_steps[step]);
            if (fail_count == 3U) {
                wifi_log_diagnostic_scan(s_app_cfg.wifi_ssid);
            }
        }

        esp_wifi_set_max_tx_power(tx_steps[step]);
        xEventGroupClearBits(s_wifi_event_group, WIFI_DISCONNECTED_BIT);

        ESP_LOGI(TAG, "Wi-Fi connecting (attempt %u, max_tx=%.2f dBm)...",
                 fail_count + 1U, tx_steps[step] / 4.0);
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(err));
            fail_count++;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                               WIFI_CONNECTED_BIT | WIFI_DISCONNECTED_BIT,
                                               pdFALSE, pdFALSE,
                                               pdMS_TO_TICKS(10000));
        if (bits & WIFI_CONNECTED_BIT) {
            fail_count = 0;
            // Stay idle until Wi-Fi actually drops.
            xEventGroupWaitBits(s_wifi_event_group, WIFI_DISCONNECTED_BIT,
                                pdTRUE, pdFALSE, portMAX_DELAY);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        if (!(bits & WIFI_DISCONNECTED_BIT)) {
            ESP_LOGW(TAG, "Wi-Fi connect attempt timed out");
            esp_wifi_disconnect();
        }
        fail_count++;
        vTaskDelay(pdMS_TO_TICKS(fail_count < 3U ? 1000U : 3000U));
    }
}

static void wifi_init_sta(const app_config_t *app_cfg) {
    s_wifi_event_group = xEventGroupCreate();
    configASSERT(s_wifi_event_group != NULL);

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
            .scan_method = WIFI_ALL_CHANNEL_SCAN,
            .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
            .threshold.authmode = WIFI_AUTH_OPEN,
            .pmf_cfg = {
                .capable = true,
                .required = false,
            },
        },
    };
    memcpy(wifi_cfg.sta.ssid, app_cfg->wifi_ssid,
           strnlen(app_cfg->wifi_ssid, sizeof(wifi_cfg.sta.ssid)));
    memcpy(wifi_cfg.sta.password, app_cfg->wifi_pass,
           strnlen(app_cfg->wifi_pass, sizeof(wifi_cfg.sta.password)));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_apply_country_code();
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));

    configASSERT(xTaskCreate(wifi_connect_task, "wifi_mgr", 4096, NULL, 3, NULL) == pdPASS);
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
