#ifndef MESH_DISCOVERY_H
#define MESH_DISCOVERY_H

#include "esp_err.h"

/**
 * @brief Initialise Wi-Fi in STA mode and ESP-NOW, then start the
 *        mesh discovery / heartbeat task.
 *
 * Initialises NVS, the network stack, the default event loop, Wi-Fi and
 * ESP-NOW, registers the receive callback, adds the broadcast peer and
 * spawns the background network task that handles peer timeouts,
 * coordinator election and heartbeat transmission.
 *
 * @return ESP_OK on success, otherwise the first error encountered.
 */
esp_err_t mesh_discovery_start(void);

#endif /* MESH_DISCOVERY_H */
