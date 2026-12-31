#pragma once
/*
 * Minimal Semtech SX1262 LoRa driver for ESP-IDF (spi_master + gpio).
 * Not thread-safe: after sx1262_init() only ONE task (the radio task) may call it.
 */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    int pin_nss, pin_sck, pin_mosi, pin_miso;
    int pin_rst, pin_busy, pin_dio1;
    bool tcxo_1v8;          /* TCXO powered from DIO3 at 1.8 V */
    bool dio2_rf_switch;    /* DIO2 drives the antenna switch */
    uint32_t freq_hz;
    int8_t power_dbm;       /* -9 .. +22 */
    uint8_t sf;             /* 7 .. 12 */
    uint32_t bw_hz;         /* 62500, 125000, 250000, 500000 */
    uint8_t cr;             /* 5..8  => 4/5 .. 4/8 */
    uint8_t sync_word;      /* SX127x-style single byte, e.g. 0x12 */
} sx1262_config_t;

/* IRQ bits (SX1262 datasheet table 13-29) */
#define SX1262_IRQ_TX_DONE        0x0001
#define SX1262_IRQ_RX_DONE        0x0002
#define SX1262_IRQ_PREAMBLE_DET   0x0004
#define SX1262_IRQ_SYNCWORD_VALID 0x0008
#define SX1262_IRQ_HEADER_VALID   0x0010
#define SX1262_IRQ_HEADER_ERR     0x0020
#define SX1262_IRQ_CRC_ERR        0x0040
#define SX1262_IRQ_CAD_DONE       0x0080
#define SX1262_IRQ_CAD_DETECTED   0x0100
#define SX1262_IRQ_TIMEOUT        0x0200

typedef void (*sx1262_dio1_isr_t)(void *arg);

/* Reset, detect and configure the radio, then enter continuous RX.
 * `isr` is called from interrupt context on each DIO1 rising edge. */
esp_err_t sx1262_init(const sx1262_config_t *cfg, sx1262_dio1_isr_t isr, void *isr_arg);

esp_err_t sx1262_start_rx(void);

/* Change spreading factor and bandwidth on the running radio, then re-enter RX.
 * ESP_ERR_INVALID_ARG for an unsupported combination, ESP_FAIL if the chip refused it. */
esp_err_t sx1262_set_modulation(uint8_t sf, uint32_t bw_hz);

/* Blocking transmit (polls DIO1). Leaves the radio in standby - call sx1262_start_rx() after. */
esp_err_t sx1262_transmit(const uint8_t *data, uint8_t len, uint32_t timeout_ms);

/* Channel activity detection (listen-before-talk). Leaves the radio in standby. */
esp_err_t sx1262_channel_busy(bool *busy);

bool      sx1262_dio1_active(void);
esp_err_t sx1262_get_irq(uint16_t *irq);
esp_err_t sx1262_clear_irq(uint16_t irq);

/* Read the last received packet. snr_x4 is SNR in units of 0.25 dB. */
esp_err_t sx1262_read_packet(uint8_t *buf, size_t cap, uint8_t *len, int16_t *rssi_dbm, int8_t *snr_x4);

/* Make sure the chip is in RX mode; re-enters RX if not. *was_ok=false if it had to recover. */
esp_err_t sx1262_ensure_rx(bool *was_ok);

/* Time on air for a payload of `len` bytes with the current settings. */
uint32_t  sx1262_airtime_ms(uint8_t len);

/* ---- Morse mode: a plain carrier that is switched on and off, received by its strength.
 * The first call of any of these ends LoRa operation; sx1262_init() brings it back. */

typedef enum { SX1262_WIDTH_4K8 = 0, SX1262_WIDTH_9K7, SX1262_WIDTH_19K5, SX1262_WIDTHS } sx1262_width_t;

/* Listen on freq_hz with a narrow channel filter. Nothing is demodulated: use sx1262_rssi_read(). */
esp_err_t sx1262_rssi_start(uint32_t freq_hz, sx1262_width_t width);
esp_err_t sx1262_rssi_retune(uint32_t freq_hz);
/* Signal strength right now: -half_dbm / 2 dBm */
esp_err_t sx1262_rssi_read(uint8_t *half_dbm);

/* Transmit: prepare once, then switch the carrier on and off. Start listening again afterwards. */
esp_err_t sx1262_carrier_prepare(uint32_t freq_hz);
esp_err_t sx1262_carrier(bool on);

esp_err_t sx1262_get_mode(bool *rx, bool *tx);
