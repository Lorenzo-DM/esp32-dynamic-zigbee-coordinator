/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#define CONFIG_STORE_MAX_SIZE 4096

/** Initializes NVS-backed configuration storage and loads any saved config.json. */
void config_store_init(void);

/**
 * Copies the current config.json into `out` (NUL-terminated).
 * Returns the JSON length in bytes, or -1 if `out_size` is too small.
 */
int config_store_get(char *out, size_t out_size);

/**
 * Validates `json` via config_parse_json_into() and persists it in NVS (skipping
 * flash writes when identical). On failure, writes a short reason into `err_buf`.
 */
bool config_store_set(const char *json, int len, char *err_buf, size_t err_len);
