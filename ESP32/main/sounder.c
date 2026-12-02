#include "sounder.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "mesh_discovery.h"
#include "proto.h"

static const char *TAG = "sounder";

static TaskHandle_t s_task;
static volatile bool s_active;
static volatile int64_t s_probe_deadline_us;

static void sounder_task(void *arg)
{
    msg_sound_t pkt = {.hdr = {.type = MSG_SOUND, .version = PROTO_VERSION}};
    TickType_t period = pdMS_TO_TICKS(1000 / CONFIG_SOUND_RATE_HZ);
    if (period == 0) {
        period = 1;
    }
    uint32_t sent = 0;
    uint32_t fails = 0;
    int64_t last_log = 0;
    TickType_t wake = xTaskGetTickCount();

    for (;;) {
        if (!s_active) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            wake = xTaskGetTickCount();
            last_log = esp_timer_get_time();
            sent = 0;
            fails = 0;
            continue;
        }
        if (s_probe_deadline_us != 0 && esp_timer_get_time() > s_probe_deadline_us) {
            ESP_LOGW(TAG, "probe watchdog expired, stopping");
            sounder_set_active(false);
            continue;
        }
        pkt.seq++;
        pkt.ts_us = esp_timer_get_time();
        if (mesh_send(NULL, &pkt, sizeof(pkt)) == ESP_OK) {
            sent++;
        } else {
            fails++;
        }

        int64_t now = esp_timer_get_time();
        if (now - last_log >= (int64_t)CONFIG_CSI_STATS_INTERVAL_S * 1000000) {
            ESP_LOGI(TAG, "sounding %.1f/s fails=%lu",
                     sent * 1e6f / (float)(now - last_log), (unsigned long)fails);
            sent = 0;
            fails = 0;
            last_log = now;
        }
        vTaskDelayUntil(&wake, period);
    }
}

esp_err_t sounder_init(void)
{
    if (xTaskCreatePinnedToCore(sounder_task, "sounder", 3072, NULL, 6, &s_task, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void sounder_set_active(bool on)
{
    s_probe_deadline_us = 0;
    if (s_task == NULL) {
        return;
    }
    if (on == s_active) {
        return;
    }
    s_active = on;
    ESP_LOGI(TAG, "%s (HT20 MCS0, %d Hz)", on ? "on" : "off", CONFIG_SOUND_RATE_HZ);
    if (on) {
        xTaskNotifyGive(s_task);
    }
}

void sounder_probe_start(uint32_t duration_s)
{
    sounder_set_active(true);
    s_probe_deadline_us = esp_timer_get_time() + ((int64_t)duration_s + 5) * 1000000;
}

void sounder_probe_stop(void)
{
    s_probe_deadline_us = 0;
    sounder_set_active(false);
}
