#include <inttypes.h>
#include "settings.h"
#include "lora_params.h"
#include "morse.h"
#include "sx1262.h"
#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "settings";

#define NS       "lorachat"
#define KEY_MOD  "lora_mod"     /* SF in the top byte, bandwidth in Hz below: one key, so it
                                 * can never be half-written if power fails */
#define KEY_MODE "mode"         /* 0 LoRa, 1 Morse */
#define KEY_MORSE "morse"       /* channel, width, offset (16 bit) from the top byte down */

/* Returns false if nothing has been saved under this key yet */
static bool load(const char *key, uint32_t *v)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false; /* namespace does not exist before the first save */
    }
    esp_err_t err = nvs_get_u32(h, key, v);
    nvs_close(h);
    return err == ESP_OK;
}

static esp_err_t save(const char *key, uint32_t v)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u32(h, key, v);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "saving \"%s\" failed: %s", key, esp_err_to_name(err));
    }
    return err;
}

bool settings_load_lora(uint8_t *sf, uint32_t *bw_hz)
{
    uint32_t v = 0;
    if (!load(KEY_MOD, &v)) {
        return false;
    }
    if (!lora_params_valid(v >> 24, v & 0xFFFFFF)) {
        ESP_LOGW(TAG, "ignoring invalid saved LoRa settings (0x%08" PRIX32 ")", v);
        return false;
    }
    *sf = (uint8_t)(v >> 24);
    *bw_hz = v & 0xFFFFFF;
    return true;
}

esp_err_t settings_save_lora(uint8_t sf, uint32_t bw_hz)
{
    return save(KEY_MOD, ((uint32_t)sf << 24) | bw_hz);
}

bool settings_load_mode(void)
{
    uint32_t v = 0;
    return load(KEY_MODE, &v) && v == 1;
}

esp_err_t settings_save_mode(bool morse)
{
    return save(KEY_MODE, morse);
}

bool settings_load_morse(morse_settings_t *s)
{
    uint32_t v = 0;
    if (!load(KEY_MORSE, &v) || (v >> 24) >= MORSE_CHANNELS || (v >> 16 & 0xFF) >= SX1262_WIDTHS) {
        return false;
    }
    *s = (morse_settings_t){ .channel = (uint8_t)(v >> 24), .width = (uint8_t)(v >> 16), .offset_hz = (int16_t)v };
    return true;
}

esp_err_t settings_save_morse(const morse_settings_t *s)
{
    return save(KEY_MORSE, (uint32_t)s->channel << 24 | (uint32_t)s->width << 16 | (uint16_t)s->offset_hz);
}
