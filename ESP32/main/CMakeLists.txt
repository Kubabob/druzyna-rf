idf_component_register(SRCS "main.c" "mesh_discovery.c" "sounder.c" "csi_node.c" "csi_dsp.c"
                            "store.c" "gateway.c" "calib.c" "uplink.c" "tee.c"
                    INCLUDE_DIRS "."
                    REQUIRES esp_wifi esp_event esp_netif lwip nvs_flash esp_timer esp_driver_uart esp_ringbuf)
