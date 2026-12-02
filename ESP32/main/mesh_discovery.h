#ifndef MESH_DISCOVERY_H
#define MESH_DISCOVERY_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* Called from the Wi-Fi task for every non-heartbeat packet of that type
 * (or synchronously from mesh_send() for packets addressed to ourselves).
 * Keep it short: copy and hand off to a queue. */
typedef void (*mesh_rx_handler_t)(const uint8_t src[6], const uint8_t *data, int len, int8_t rssi);

/* Called from the mesh task once a role has held for a short settle time. */
typedef void (*mesh_role_cb_t)(bool is_coordinator, const uint8_t coord_mac[6]);

/**
 * @brief Initialise Wi-Fi in STA mode and ESP-NOW, then start the
 *        mesh discovery / heartbeat task.
 *
 * NVS must already be initialised. Initialises the network stack, the
 * default event loop, Wi-Fi and ESP-NOW, registers the receive callback,
 * adds the broadcast peer and spawns the background network task that
 * handles peer timeouts, coordinator election and heartbeat transmission.
 *
 * @param is_gateway advertise this node as the gateway in its heartbeats.
 * @return ESP_OK on success, otherwise the first error encountered.
 */
esp_err_t mesh_discovery_start(bool is_gateway);

/* Register before mesh_discovery_start(). */
esp_err_t mesh_register_handler(uint8_t type, mesh_rx_handler_t cb);
void mesh_on_role_change(mesh_role_cb_t cb);

void mesh_own_mac(uint8_t mac[6]);
/* Copy active peer MACs (does not include self). Returns the count. */
int mesh_peer_snapshot(uint8_t macs[][6], int max);
/* Returns true if this node is the coordinator; mac gets the coordinator MAC. */
bool mesh_coordinator(uint8_t mac[6]);
/* Returns true if a gateway is known (possibly this node). */
bool mesh_gateway(uint8_t mac[6]);
bool mesh_is_gateway(void);

/* dst NULL broadcasts; dst equal to our own MAC is delivered locally. */
esp_err_t mesh_send(const uint8_t *dst, const void *data, int len);

#endif /* MESH_DISCOVERY_H */
