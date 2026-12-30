#pragma once
#include <stdint.h>
#include "esp_err.h"

/* Tiny captive-portal DNS: answers every A query with `ip` (lwIP byte order). */
esp_err_t dns_server_start(uint32_t ip);
