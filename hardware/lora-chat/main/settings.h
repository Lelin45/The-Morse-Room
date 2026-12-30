#pragma once
/* Settings that survive a restart (NVS). nvs_flash_init() must have run. */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* Returns false if nothing (or nothing valid) has been saved yet. */
bool      settings_load_lora(uint8_t *sf, uint32_t *bw_hz);
esp_err_t settings_save_lora(uint8_t sf, uint32_t bw_hz);
