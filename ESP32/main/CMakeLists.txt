idf_component_register(SRCS "main.c" "ap.c"
                    INCLUDE_DIRS "."
                    REQUIRES esp_driver_gpio esp_wifi esp_event esp_netif nvs_flash log)
