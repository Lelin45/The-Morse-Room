#pragma once
/* White LED: follows the radio, and can blink a text in Morse. */
#include <stdbool.h>

void led_init(void);
/* On/off by the radio task. Has no effect while a text is being blinked. */
void led_set(bool on);
/* Blink the beginning of a text (about 12 seconds at most). Does not block. */
void led_blink_text(const char *text);
void led_blink_stop(void);
