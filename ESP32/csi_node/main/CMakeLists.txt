idf_component_register(
    SRCS "main.c" "tx.c" "rx.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event nvs_flash esp_timer
)
