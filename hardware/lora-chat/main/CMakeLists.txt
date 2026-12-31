idf_component_register(
    SRCS "main.c"
         "sx1262.c"
         "packet.c"
         "msg_store.c"
         "chat.c"
         "lora_params.c"
         "settings.c"
         "morse_code.c"
         "morse_rx.c"
         "morse.c"
         "led.c"
         "location.c"
         "web.c"
         "dns_server.c"
         "oled.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_driver_spi
                  esp_driver_gpio
                  esp_driver_i2c
                  esp_wifi
                  esp_netif
                  esp_event
                  esp_timer
                  esp_http_server
                  nvs_flash
                  spi_flash
                  lwip
    EMBED_FILES "www/index.html"
)
