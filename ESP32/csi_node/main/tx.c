#include <string.h>

#include "esp_log.h"
#include "esp_now.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "csi_frame.h"
#include "node.h"

#if CONFIG_CSI_ROLE_TX

static const char *TAG = "tx";

static const uint8_t BROADCAST[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

void tx_run(void)
{
    ESP_ERROR_CHECK(esp_now_init());

    esp_now_peer_info_t peer = {0};
    memcpy(peer.peer_addr, BROADCAST, sizeof(BROADCAST));
    peer.channel = 0;
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;
    ESP_ERROR_CHECK(esp_now_add_peer(&peer));

    esp_now_rate_config_t rate = {
        .phymode = WIFI_PHY_MODE_HT20,
        .rate = WIFI_PHY_RATE_MCS0_LGI,
        .ersu = false,
        .dcm = false,
    };
    ESP_ERROR_CHECK(esp_now_set_peer_rate_config(BROADCAST, &rate));

    ESP_LOGI(TAG, "broadcasting ESP-NOW HT20 MCS0 at %d Hz", CONFIG_CSI_TX_RATE_HZ);

    csi_tx_payload_t payload = {.magic = CSI_TX_PAYLOAD_MAGIC};
    uint32_t fails = 0;
    const TickType_t period = pdMS_TO_TICKS(1000 / CONFIG_CSI_TX_RATE_HZ) > 0
                                  ? pdMS_TO_TICKS(1000 / CONFIG_CSI_TX_RATE_HZ)
                                  : 1;
    int64_t last_log = esp_timer_get_time();
    TickType_t wake = xTaskGetTickCount();

    for (;;) {
        payload.seq++;
        payload.ts_us = esp_timer_get_time();
        if (esp_now_send(BROADCAST, (const uint8_t *)&payload, sizeof(payload)) != ESP_OK) {
            fails++;
        }

        int64_t now = esp_timer_get_time();
        if (now - last_log >= (int64_t)CONFIG_CSI_STATS_INTERVAL_S * 1000000) {
            ESP_LOGI(TAG, "seq=%lu fails=%lu", (unsigned long)payload.seq, (unsigned long)fails);
            last_log = now;
        }

        vTaskDelayUntil(&wake, period);
    }
}

#else

void tx_run(void)
{
}

#endif
