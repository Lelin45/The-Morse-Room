#pragma once
/* Settings that survive a restart (NVS). nvs_flash_init() must have run. */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* Returns false if nothing (or nothing valid) has been saved yet. */
bool      settings_load_lora(uint8_t *sf, uint32_t *bw_hz);
esp_err_t settings_save_lora(uint8_t sf, uint32_t bw_hz);

/* true = the board was last used in Morse mode */
bool      settings_load_mode(void);
esp_err_t settings_save_mode(bool morse);

typedef struct {
    uint8_t channel;        /* 0 .. MORSE_CHANNELS-1 */
    uint8_t width;          /* sx1262_width_t */
    int16_t offset_hz;      /* receive offset found by tuning */
} morse_settings_t;

bool      settings_load_morse(morse_settings_t *s);
esp_err_t settings_save_morse(const morse_settings_t *s);
