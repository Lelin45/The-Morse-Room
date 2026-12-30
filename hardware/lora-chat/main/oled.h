#pragma once
/* Minimal SSD1306 128x64 text display: 21 columns x 8 rows, 5x7 font. */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define OLED_COLS 21
#define OLED_ROWS 8

esp_err_t oled_init(int sda, int scl, int rst, uint8_t addr);
void      oled_clear(void);
/* Print on one row (clears the row first). Non-ASCII characters are shown as '?'. */
void      oled_row(int row, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
esp_err_t oled_flush(void);
