#pragma once

#include <stdbool.h>

#include <stddef.h>

#include "esp_err.h"

/* Before mesh_discovery_start(): registers result / report handlers when this
 * node is the gateway. */
esp_err_t gateway_init(bool is_gateway);

/* After mesh_discovery_start(): UART command console on every node, plus the
 * once-per-second '#J:' JSON room state on the gateway. */
esp_err_t gateway_start(void);

/* After gateway_start(). Runs one console command line, as typed on the UART.
 * Safe to call from any task; commands run one at a time. */
void gateway_exec_line(const char *line);

typedef enum {
    GW_ROOM_UNKNOWN = 0,
    GW_ROOM_EMPTY,
    GW_ROOM_STILL,
    GW_ROOM_MOVING,
    GW_ROOM_CALIBRATING,
    GW_ROOM_COUNT,
} gw_room_t;

/* Gateway only. Merged room state over all fresh node results. */
gw_room_t gateway_room_state(void);
const char *gateway_room_name(gw_room_t r);

/* Gateway only. Writes the same JSON object that is printed as '#J:' (without
 * the prefix and newline) into buf. Returns its length, or -1 if it does not fit. */
int gateway_state_json(char *buf, size_t len);
