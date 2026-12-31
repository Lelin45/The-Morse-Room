#include "led.h"
#include "board.h"
#include "morse_code.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#define BLINK_MAX_UNITS 150

static esp_timer_handle_t s_timer;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static morse_pattern_t s_pat;
static unsigned s_pos;
static bool s_blinking;
static bool s_direct;

static void tick(void *arg)
{
    portENTER_CRITICAL(&s_mux);
    if (s_blinking) {
        s_blinking = s_pos < s_pat.units;
        gpio_set_level(BOARD_LED, s_blinking ? morse_pattern_on(&s_pat, s_pos) : s_direct);
        s_pos++;
    }
    bool done = !s_blinking;
    portEXIT_CRITICAL(&s_mux);
    if (done) {
        esp_timer_stop(s_timer);
    }
}

void led_init(void)
{
    gpio_config_t io = { .pin_bit_mask = 1ULL << BOARD_LED, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&io);
    gpio_set_level(BOARD_LED, 0);
    const esp_timer_create_args_t args = { .callback = tick, .name = "led" };
    ESP_ERROR_CHECK(esp_timer_create(&args, &s_timer));
}

void led_set(bool on)
{
    portENTER_CRITICAL(&s_mux);
    s_direct = on;
    if (!s_blinking) {
        gpio_set_level(BOARD_LED, on);
    }
    portEXIT_CRITICAL(&s_mux);
}

void led_blink_text(const char *text)
{
    static morse_pattern_t p;       /* only the radio task calls this */
    morse_encode(text, BLINK_MAX_UNITS, &p);
    if (p.units == 0) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    s_pat = p;
    s_pos = 0;
    s_blinking = true;
    portEXIT_CRITICAL(&s_mux);
    esp_timer_stop(s_timer);        /* error if it is not running: fine */
    esp_timer_start_periodic(s_timer, MORSE_UNIT_MS * 1000);
}

void led_blink_stop(void)
{
    portENTER_CRITICAL(&s_mux);
    s_blinking = false;
    gpio_set_level(BOARD_LED, s_direct);
    portEXIT_CRITICAL(&s_mux);
    esp_timer_stop(s_timer);
}
