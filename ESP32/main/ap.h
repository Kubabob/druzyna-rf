#ifndef AP_H_
#define AP_H_

#include "esp_err.h"

#define AP_WIFI_SSID      "to_nie_jammer"
#define AP_WIFI_PASS      "rf_team_123"
#define AP_WIFI_CHANNEL   6
#define AP_MAX_CONN       4

esp_err_t wifi_ap_init(void);

#endif // AP_H_