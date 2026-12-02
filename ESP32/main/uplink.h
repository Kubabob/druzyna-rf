#pragma once

#include <stdbool.h>

#include "esp_err.h"

/* After gateway_start(). Gateway node only (no-op elsewhere or when
 * CONFIG_UPLINK_ENABLE is off): joins the configured router and, over UDP port
 * CONFIG_UPLINK_PORT, sends console output (see tee.h) and an aggregated
 * report every CONFIG_UPLINK_INTERVAL_S seconds, and runs console commands it
 * receives. Configuration errors are logged and disable the uplink; they never
 * stop the mesh. */
esp_err_t uplink_start(bool is_gateway);
