set(COMPONENT_SRCS "ha_valve_regulator.c" "switch_driver.c")
set(COMPONENT_PRIV_REQUIRES nvs_flash mbedtls esp_driver_gpio esp_driver_uart ieee802154 esp_timer valve_common)

if(CONFIG_VALVE_MODE_COMPANION)
    list(APPEND COMPONENT_SRCS "uart_bridge.c")
else()
    list(APPEND COMPONENT_SRCS "config_loader.c")
    list(APPEND COMPONENT_PRIV_REQUIRES esp-tls esp_wifi esp_http_client)
endif()

idf_component_register(
    SRCS ${COMPONENT_SRCS}
    INCLUDE_DIRS "."
    PRIV_REQUIRES ${COMPONENT_PRIV_REQUIRES}
)
