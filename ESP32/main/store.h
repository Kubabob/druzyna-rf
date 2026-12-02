#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "csi_dsp.h"

/* NVS must be initialised. Calibration is stored per transmitter, because it
 * describes one TX->RX link. */
bool store_calib_load(const uint8_t tx_mac[6], dsp_calib_t *c);
esp_err_t store_calib_save(const uint8_t tx_mac[6], const dsp_calib_t *c);
esp_err_t store_calib_erase(const uint8_t tx_mac[6]);

bool store_gateway_get(void);
esp_err_t store_gateway_set(bool on);

/* Print the calibrations persisted in NVS, independent of the RAM session
 * cache. Returns the number of valid blobs found. */
int store_calib_list(void);
