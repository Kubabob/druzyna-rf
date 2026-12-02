#pragma once

#include "esp_err.h"

#include "proto.h"

/* Before mesh_discovery_start(): allocates DSP buffers, registers the mesh
 * handlers and the role callback. */
esp_err_t csi_node_init(void);

/* After mesh_discovery_start(): enables CSI capture and starts the DSP task.
 * The node then follows the mesh: coordinator = sounder, others = receivers
 * that calibrate, detect and report to the gateway. */
esp_err_t csi_node_start(void);

/* Apply a control command locally (used by the gateway for its own node). */
void csi_node_ctrl(const msg_ctrl_t *ctrl);

/* Print the local per-link calibration coverage. */
void csi_node_cal_status(void);
