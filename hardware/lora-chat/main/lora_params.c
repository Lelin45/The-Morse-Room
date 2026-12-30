#include <math.h>
#include "lora_params.h"

const uint32_t LORA_BW_HZ[LORA_BW_COUNT] = { 62500, 125000, 250000, 500000 };

bool lora_params_valid(uint32_t sf, uint32_t bw_hz)
{
    if (sf < LORA_SF_MIN || sf > LORA_SF_MAX) {
        return false;
    }
    for (int i = 0; i < LORA_BW_COUNT; i++) {
        if (LORA_BW_HZ[i] == bw_hz) {
            return true;
        }
    }
    return false;
}

bool lora_ldro(uint8_t sf, uint32_t bw_hz)
{
    return ((1u << sf) * 1000u) / bw_hz >= 16;
}

uint32_t lora_airtime_ms(uint8_t sf, uint32_t bw_hz, uint8_t cr, uint8_t len)
{
    /* Semtech AN1200.13 */
    float tsym = (float)(1u << sf) / (float)bw_hz * 1000.0f;
    int de = lora_ldro(sf, bw_hz) ? 1 : 0;
    int num = 8 * len - 4 * (int)sf + 28 + 16;
    int den = 4 * ((int)sf - 2 * de);
    int nsym = num > 0 ? (num + den - 1) / den : 0;
    float payload = 8.0f + (float)(nsym * cr);
    float preamble = (float)LORA_PREAMBLE_LEN + 4.25f;
    return (uint32_t)((preamble + payload) * tsym + 0.5f);
}

uint32_t lora_bitrate_bps(uint8_t sf, uint32_t bw_hz, uint8_t cr)
{
    return (uint32_t)((float)sf * (float)bw_hz / (float)(1u << sf) * 4.0f / (float)cr + 0.5f);
}

float lora_sensitivity_dbm(uint8_t sf, uint32_t bw_hz)
{
    /* Thermal noise + receiver noise figure + SNR the demodulator needs. That SNR is -7.5 dB
     * at SF7 and 2.5 dB lower per SF step. The noise figures reproduce the "RX boosted gain"
     * column of the SX1261/2 datasheet (rev 1.2, table 3-8) to within 0.6 dB:
     *   125 kHz: -124 / -137 dBm (SF7 / SF12), 250 kHz: -121 / -134, 500 kHz: -117 / -129.
     * Coding rate is not part of it: Semtech specifies no sensitivity gain for a higher CR,
     * it only buys robustness against interference at the price of airtime. */
    float noise_figure = bw_hz >= 500000 ? 8.0f : 6.0f;
    float snr_min = 10.0f - 2.5f * (float)sf;
    return -174.0f + 10.0f * log10f((float)bw_hz) + noise_figure + snr_min;
}

uint32_t lora_horizon_m(float ant_height_m)
{
    /* 4/3-earth radio horizon, seen from both ends */
    return (uint32_t)(2.0f * 4120.0f * sqrtf(ant_height_m));
}

uint32_t lora_range_m(uint8_t sf, uint32_t bw_hz, const lora_link_t *l)
{
    /* Path loss the link can afford */
    float budget = l->tx_dbm + 2.0f * l->ant_gain_dbi - lora_sensitivity_dbm(sf, bw_hz) - l->fade_margin_db;

    /* Two-ray ground reflection. Free space (loss ~ d^2) only holds close to the antennas;
     * farther out the wave reflected by the ground cancels part of the direct one and the
     * loss grows with d^4 and depends on antenna height. The smaller distance applies. */
    float free_space = powf(10.0f, (budget + 27.55f - 20.0f * log10f((float)l->freq_hz / 1e6f)) / 20.0f);
    float two_ray = powf(10.0f, (budget + 40.0f * log10f(l->ant_height_m)) / 40.0f);
    float d = fminf(free_space, two_ray);
    return (uint32_t)fminf(d, (float)lora_horizon_m(l->ant_height_m));
}
