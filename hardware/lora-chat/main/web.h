#pragma once
#include "esp_err.h"

/* Start the HTTP server: chat page at "/", JSON API under "/api/". */
esp_err_t web_start(void);
