#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "csi_frame.h"
#include "node.h"

#if CONFIG_CSI_ROLE_RX

static const char *TAG = "rx";

typedef struct {
    csi_frame_hdr_t hdr;
    int8_t iq[CSI_MAX_IQ_LEN];
} csi_slot_t;

static QueueHandle_t s_queue;
static uint8_t s_rx_mac[6];
static uint8_t s_filter_mac[6];
static bool s_filter = false;

static volatile uint32_t s_seq = 0;
static volatile uint32_t s_seen = 0;
static volatile uint32_t s_dropped = 0;
static volatile uint32_t s_written = 0;

static bool parse_mac(const char *s, uint8_t out[6])
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        out[i] = (uint8_t)v[i];
    }
    return true;
}

static void csi_cb(void *ctx, wifi_csi_info_t *info)
{
    if (info == NULL || info->buf == NULL || info->len == 0) {
        return;
    }
    if (s_filter && memcmp(info->mac, s_filter_mac, 6) != 0) {
        return;
    }
    s_seen++;

    csi_slot_t slot;
    uint16_t len = info->len > CSI_MAX_IQ_LEN ? CSI_MAX_IQ_LEN : info->len;
    const wifi_pkt_rx_ctrl_t *rc = &info->rx_ctrl;

    slot.hdr.magic = CSI_FRAME_MAGIC;
    slot.hdr.version = CSI_FRAME_VERSION;
    slot.hdr.flags = info->first_word_invalid ? CSI_FLAG_FIRST_WORD_INVALID : 0;
    slot.hdr.seq = s_seq++;
    slot.hdr.ts_us = (uint64_t)esp_timer_get_time();
    memcpy(slot.hdr.rx_mac, s_rx_mac, 6);
    memcpy(slot.hdr.tx_mac, info->mac, 6);
    slot.hdr.rssi = (int8_t)rc->rssi;
    slot.hdr.noise_floor = (int8_t)rc->noise_floor;
    slot.hdr.channel = rc->channel;
    slot.hdr.sig_mode = rc->sig_mode;
    slot.hdr.mcs = rc->mcs;
    slot.hdr.cwb = rc->cwb;
    slot.hdr.iq_len = len;
    memcpy(slot.iq, info->buf, len);

    if (xQueueSend(s_queue, &slot, 0) != pdTRUE) {
        s_dropped++;
    }
}

static void promisc_cb(void *buf, wifi_promiscuous_pkt_type_t type)
{
}

static size_t b64_encode(const uint8_t *in, size_t len, char *out)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    size_t i = 0;
    for (; i + 2 < len; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = tbl[(v >> 6) & 63];
        out[o++] = tbl[v & 63];
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) {
            v |= (uint32_t)in[i + 1] << 8;
        }
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    return o;
}

static void writer_task(void *arg)
{
    static csi_slot_t slot;
    static char line[sizeof(CSI_LINE_PREFIX) + ((sizeof(csi_slot_t) + 2) / 3) * 4 + 2];
    const size_t prefix_len = strlen(CSI_LINE_PREFIX);

    for (;;) {
        if (xQueueReceive(s_queue, &slot, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        size_t n = sizeof(csi_frame_hdr_t) + slot.hdr.iq_len;
        size_t o = 0;
        memcpy(line, CSI_LINE_PREFIX, prefix_len);
        o += prefix_len;
        o += b64_encode((const uint8_t *)&slot, n, &line[o]);
        line[o++] = '\n';
        fwrite(line, 1, o, stdout);
        fflush(stdout);
        s_written++;
    }
}

void rx_run(void)
{
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, s_rx_mac));

    if (strlen(CONFIG_CSI_FILTER_MAC) > 0) {
        if (!parse_mac(CONFIG_CSI_FILTER_MAC, s_filter_mac)) {
            ESP_LOGE(TAG, "bad CONFIG_CSI_FILTER_MAC '%s', not filtering", CONFIG_CSI_FILTER_MAC);
        } else {
            s_filter = true;
            ESP_LOGI(TAG, "filter tx_mac=" MACSTR, MAC2STR(s_filter_mac));
        }
    }

    s_queue = xQueueCreate(CONFIG_CSI_RX_QUEUE_LEN, sizeof(csi_slot_t));
    if (s_queue == NULL) {
        ESP_LOGE(TAG, "queue alloc failed");
        return;
    }
    xTaskCreatePinnedToCore(writer_task, "csi_writer", 4096, NULL, 5, NULL, 1);

    wifi_promiscuous_filter_t filt = {.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT};
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_filter(&filt));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_rx_cb(promisc_cb));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous(true));

    wifi_csi_config_t csi_cfg = {
        .lltf_en = true,
        .htltf_en = true,
        .stbc_htltf2_en = true,
        .ltf_merge_en = true,
        .channel_filter_en = false,
        .manu_scale = false,
        .shift = 0,
    };
    ESP_ERROR_CHECK(esp_wifi_set_csi_config(&csi_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_csi_rx_cb(csi_cb, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_csi(true));

    ESP_LOGI(TAG, "CSI capture on, streaming '%s<base64>' lines", CSI_LINE_PREFIX);

    uint32_t last_seen = 0;
    uint32_t last_written = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(CONFIG_CSI_STATS_INTERVAL_S * 1000));
        uint32_t seen = s_seen;
        uint32_t written = s_written;
        ESP_LOGI(TAG, "csi=%.1f/s out=%.1f/s dropped=%lu",
                 (seen - last_seen) / (float)CONFIG_CSI_STATS_INTERVAL_S,
                 (written - last_written) / (float)CONFIG_CSI_STATS_INTERVAL_S,
                 (unsigned long)s_dropped);
        last_seen = seen;
        last_written = written;
    }
}

#else

void rx_run(void)
{
}

#endif
