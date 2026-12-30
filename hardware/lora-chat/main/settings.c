#include <inttypes.h>
#include "settings.h"
#include "lora_params.h"
#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "settings";

#define NS       "lorachat"
#define KEY_MOD  "lora_mod"     /* SF in the top byte, bandwidth in Hz below: one key, so it
                                 * can never be half-written if power fails */

bool settings_load_lora(uint8_t *sf, uint32_t *bw_hz)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false; /* namespace does not exist before the first save */
    }
    uint32_t v = 0;
    esp_err_t err = nvs_get_u32(h, KEY_MOD, &v);
    nvs_close(h);
    if (err != ESP_OK) {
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
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u32(h, KEY_MOD, ((uint32_t)sf << 24) | bw_hz);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "saving LoRa settings failed: %s", esp_err_to_name(err));
    }
    return err;
}
