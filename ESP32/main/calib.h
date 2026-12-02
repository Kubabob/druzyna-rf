#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "proto.h"

/* Round-robin calibration orchestrated by the coordinator. The console
 * commands enqueue work; a dedicated task runs the long phase sequences so
 * the UART stays responsive. */

esp_err_t calib_init(void);

void calib_cmd_start(uint32_t duration_s);
void calib_cmd_phase(uint8_t phase);
void calib_cmd_finalize(void);
void calib_cmd_abort(void);
void calib_status(void);

/* Called by csi_node after a locally generated calibration report, so the
 * orchestrator counts and prints its own results even though ESP-NOW does
 * not loop broadcasts back to the sender. */
void calib_on_local_report(const msg_cal_report_t *r);
