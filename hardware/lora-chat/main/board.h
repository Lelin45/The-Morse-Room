#pragma once
/*
 * Heltec WiFi LoRa 32 V3 / V3.1 / V3.2
 * Silkscreen model: HTIT-WB32LAF (863-928 MHz)  /  HTIT-WB32LA (470-510 MHz)
 *
 *   MCU   : ESP32-S3FN8 - dual-core LX7 @ 240 MHz, 512 KB SRAM, 8 MB in-package flash, no PSRAM
 *   Radio : Semtech SX1262 on SPI, 32 MHz TCXO powered from SX1262 DIO3 (1.8 V),
 *           antenna RF switch driven by SX1262 DIO2
 *   OLED  : SSD1306 128x64 on I2C, powered from the Vext rail
 *   USB   : CP2102 USB-UART bridge -> UART0 (console / flashing)
 *
 * NOTE: Heltec V1/V2 use an ESP32 + SX1276/78 with completely different pins and are
 * NOT supported. V4 shares these SX1262 pins but adds an external PA/LNA front end
 * (GC1109 or KCT8103L depending on revision) that this firmware does not drive.
 */

/* SX1262 (SPI2 / FSPI) */
#define BOARD_LORA_NSS      8
#define BOARD_LORA_SCK      9
#define BOARD_LORA_MOSI     10
#define BOARD_LORA_MISO     11
#define BOARD_LORA_RST      12
#define BOARD_LORA_BUSY     13
#define BOARD_LORA_DIO1     14
#define BOARD_LORA_TCXO_1V8 1      /* TCXO supply via DIO3 */
#define BOARD_LORA_DIO2_RFSW 1     /* DIO2 controls the antenna switch */

/* SSD1306 OLED */
#define BOARD_OLED_SDA      17
#define BOARD_OLED_SCL      18
#define BOARD_OLED_RST      21
#define BOARD_OLED_ADDR     0x3C

/* Misc */
#define BOARD_VEXT_CTRL     36     /* LOW = Vext on (OLED + LoRa antenna boost) */
#define BOARD_LED           35     /* white LED, HIGH = on */
#define BOARD_BUTTON_PRG    0      /* PRG/BOOT button, LOW when pressed */

#define BOARD_EXPECTED_FLASH_MB 8

/* Kconfig bools are undefined when "n" - turn them into 0/1 for plain if() use */
#include "sdkconfig.h"
#ifdef CONFIG_LORACHAT_CAPTIVE_PORTAL
#define APP_CAPTIVE_PORTAL 1
#else
#define APP_CAPTIVE_PORTAL 0
#endif
#ifdef CONFIG_LORACHAT_REMOTE_LORA_CFG
#define APP_REMOTE_LORA_CFG 1
#else
#define APP_REMOTE_LORA_CFG 0
#endif
#ifdef CONFIG_LORACHAT_OLED
#define APP_USE_OLED 1
#else
#define APP_USE_OLED 0
#endif
