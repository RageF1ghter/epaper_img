idf_component_register(SRCS "epaper_img_main.c"
                       PRIV_REQUIRES esp_driver_gpio esp_driver_spi esp_wifi esp_event esp_netif esp_http_server nvs_flash spi_flash
                       INCLUDE_DIRS "")
