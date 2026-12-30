#pragma once
/*
 * LoRa modulation maths shared by the driver, the radio task and the web API.
 * Pure functions, no hardware access.
 */
#include <stdbool.h>
#include <stdint.h>

/* Spreading factors and bandwidths this firmware drives the SX1262 with. Every SF works
 * with every bandwidth, so the valid settings are the full SF x BW grid. */
#define LORA_SF_MIN         7
#define LORA_SF_MAX         12
#define LORA_BW_COUNT       4
#define LORA_PREAMBLE_LEN   16

extern const uint32_t LORA_BW_HZ[LORA_BW_COUNT];    /* ascending */

bool     lora_params_valid(uint32_t sf, uint32_t bw_hz);

/* Low data rate optimisation: needed once a symbol lasts 16 ms or longer. */
bool     lora_ldro(uint8_t sf, uint32_t bw_hz);

/* Time on air of a `len` byte packet (explicit header, CRC on). cr = 5..8 for 4/5..4/8. */
uint32_t lora_airtime_ms(uint8_t sf, uint32_t bw_hz, uint8_t cr, uint8_t len);

/* Raw data rate after coding, in bit/s. */
uint32_t lora_bitrate_bps(uint8_t sf, uint32_t bw_hz, uint8_t cr);

/* Typical SX1262 receiver sensitivity with boosted RX gain, in dBm. */
float    lora_sensitivity_dbm(uint8_t sf, uint32_t bw_hz);

/* Both ends of the link are assumed to use the same antenna at the same height. */
typedef struct {
    uint32_t freq_hz;
    float tx_dbm;
    float ant_gain_dbi;
    float ant_height_m;
    float fade_margin_db;
} lora_link_t;

/* Theoretical line-of-sight range in metres (see lora_params.c for the model). */
uint32_t lora_range_m(uint8_t sf, uint32_t bw_hz, const lora_link_t *link);

/* Farthest distance at which two antennas at this height still see each other. */
uint32_t lora_horizon_m(float ant_height_m);
