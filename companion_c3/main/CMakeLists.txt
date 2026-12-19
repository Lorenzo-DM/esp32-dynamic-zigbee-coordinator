idf_component_register(
    SRCS "main.c" "app_config.c" "config_store.c" "c6_link.c" "web_server.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "web/index.html"
    PRIV_REQUIRES nvs_flash esp_wifi esp_netif esp_event esp_http_server
                  esp_driver_uart esp_timer lwip valve_common
)
