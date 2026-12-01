idf_component_register(SRCS "main.c" "mesh_discovery.c"
                    INCLUDE_DIRS "."
                    REQUIRES esp_driver_gpio esp_wifi nvs_flash esp_timer)
