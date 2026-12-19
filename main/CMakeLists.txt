set(srcs "ha_valve_regulator.c" "switch_driver.c")
if(CONFIG_VALVE_MODE_COMPANION)
    list(APPEND srcs "uart_bridge.c")
else()
    list(APPEND srcs "config_loader.c" "app_config.c")
endif()

# PRIV_REQUIRES is evaluated during ESP-IDF early expansion (before sdkconfig.cmake
# is loaded), so it must stay unconditional for MINIMAL_BUILD ON. Unreferenced
# Wi-Fi/TLS/HTTP objects are stripped by the linker in Companion mode.
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "."
    PRIV_REQUIRES nvs_flash mbedtls esp-tls esp_driver_gpio esp_driver_uart ieee802154 esp_wifi
                  esp_http_client esp_timer valve_common
)
