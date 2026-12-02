#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

/* First thing in app_main(), before any task is created: wraps stdout so every
 * line printed by any task still goes to the UART and is also copied into a
 * line queue for the UDP uplink. Raw CSI '#C:' lines are never copied. Without
 * CONFIG_UPLINK_ENABLE this is a no-op. */
esp_err_t tee_init(void);

/* Lines are only queued while enabled (the uplink has an IP address), so the
 * queue does not fill with stale output while offline. */
void tee_set_enabled(bool on);

/* Copies whole queued lines, each ending in '\n', into buf until the next line
 * would not fit. Returns the number of bytes written, 0 if the queue is empty. */
size_t tee_take(char *buf, size_t len);
