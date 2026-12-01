#pragma once

#include <stdbool.h>

#include "esp_err.h"

/* Before mesh_discovery_start(): registers result / report handlers when this
 * node is the gateway. */
esp_err_t gateway_init(bool is_gateway);

/* After mesh_discovery_start(): UART command console on every node, plus the
 * once-per-second '#J:' JSON room state on the gateway. */
esp_err_t gateway_start(void);
