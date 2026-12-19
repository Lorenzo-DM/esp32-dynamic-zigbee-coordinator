/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */
#pragma once

#include <stdbool.h>

/**
 * Loads the last config.json persisted in NVS (if any) and applies it to the
 * coordinator before Zigbee starts. Returns true if a valid config was loaded.
 */
bool uart_bridge_load_saved_config(void);

/**
 * Configures the companion UART link, registers coordinator event hooks, and
 * spawns the RX and TX/heartbeat FreeRTOS tasks.
 */
void uart_bridge_start(void);
