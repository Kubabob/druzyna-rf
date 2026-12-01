#include "uplink.h"

#include "sdkconfig.h"

#if CONFIG_UPLINK_ENABLE

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "gateway.h"

static const char *TAG = "uplink";

#define SAMPLE_PERIOD_MS 1000

static volatile bool s_assoc;       /* associated with the router */
static volatile bool s_connecting;  /* esp_wifi_connect() in flight */
static volatile bool s_ip_ready;    /* got an IPv4 address */

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        wifi_event_sta_connected_t *d = data;
        ESP_LOGI(TAG, "ssid: %s", d->ssid);
        s_assoc = true;
        s_connecting = false;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = data;
        ESP_LOGW(TAG, "disconnecnted: %d", d->reason);
        s_assoc = false;
        s_connecting = false;
        s_ip_ready = false;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ESP_LOGI(TAG, "got ip");
        s_ip_ready = true;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        s_ip_ready = false;
    }
}

static void uplink_task(void *arg)
{
    static char buf[1800];

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(CONFIG_UPLINK_PORT);
    inet_pton(AF_INET, CONFIG_UPLINK_HOST_IP, &dst.sin_addr);

    int sock = -1;
    unsigned counts[GW_ROOM_COUNT] = {0};
    unsigned samples = 0;
    int64_t next_try_us = 0;
    int64_t window_start_us = esp_timer_get_time();
    bool was_ready = false;

    for (;;) {
        int64_t now = esp_timer_get_time();

        /* Aggregate: one room-state sample per second. */
        counts[gateway_room_state()]++;
        samples++;

        /* Reconnect with backoff; each attempt scans and disturbs the radio. */
        if (!s_assoc && !s_connecting && now >= next_try_us) {
            next_try_us = now + (int64_t)CONFIG_UPLINK_RETRY_S * 1000000;
            s_connecting = true;
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) {
                s_connecting = false;
                ESP_LOGW(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(err));
            } else {
                ESP_LOGI(TAG, "connecting to '%s'", CONFIG_UPLINK_WIFI_SSID);
            }
        }

        if (s_ip_ready && !was_ready) {
            uint8_t ch = 0;
            wifi_second_chan_t sec;
            esp_wifi_get_channel(&ch, &sec);
            if (ch != CONFIG_CSI_CHANNEL) {
                ESP_LOGE(TAG, "router is on channel %u but the mesh uses %d: this node has left the "
                         "mesh channel. Change CSI_CHANNEL or the router channel.",
                         ch, CONFIG_CSI_CHANNEL);
            } else {
                ESP_LOGI(TAG, "online on channel %u, reporting to %s:%d every %d s", ch,
                         CONFIG_UPLINK_HOST_IP, CONFIG_UPLINK_PORT, CONFIG_UPLINK_INTERVAL_S);
            }
        }
        was_ready = s_ip_ready;

        if (now - window_start_us >= (int64_t)CONFIG_UPLINK_INTERVAL_S * 1000000) {
            if (s_ip_ready) {
                int n = snprintf(buf, sizeof(buf),
                                 "{\"t\":%lld,\"ev\":\"agg\",\"interval_s\":%d,\"samples\":%u,"
                                 "\"counts\":{\"UNKNOWN\":%u,\"EMPTY\":%u,\"STILL\":%u,\"MOVING\":%u,"
                                 "\"CALIBRATING\":%u},\"snapshot\":",
                                 (long long)(now / 1000), CONFIG_UPLINK_INTERVAL_S, samples,
                                 counts[GW_ROOM_UNKNOWN], counts[GW_ROOM_EMPTY], counts[GW_ROOM_STILL],
                                 counts[GW_ROOM_MOVING], counts[GW_ROOM_CALIBRATING]);
                int m = (n > 0 && (size_t)n < sizeof(buf) - 2)
                            ? gateway_state_json(buf + n, sizeof(buf) - n - 2)
                            : -1;
                if (m < 0) {
                    ESP_LOGW(TAG, "report does not fit the buffer, skipped");
                } else {
                    n += m;
                    buf[n++] = '}';
                    buf[n] = '\0';
                    if (sock < 0) {
                        sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
                    }
                    if (sock >= 0 && sendto(sock, buf, n, 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
                        ESP_LOGW(TAG, "sendto failed (errno %d)", errno);
                        close(sock);
                        sock = -1;
                    }
                }
            }
            /* Each report covers its own interval, sent or not. */
            memset(counts, 0, sizeof(counts));
            samples = 0;
            window_start_us = now;
        }

        vTaskDelay(pdMS_TO_TICKS(SAMPLE_PERIOD_MS));
    }
}

esp_err_t uplink_start(bool is_gateway)
{
    if (!is_gateway) {
        return ESP_OK;
    }

    struct in_addr probe;
    if (inet_pton(AF_INET, CONFIG_UPLINK_HOST_IP, &probe) != 1) {
        ESP_LOGE(TAG, "invalid UPLINK_HOST_IP '%s', uplink disabled", CONFIG_UPLINK_HOST_IP);
        return ESP_OK;
    }
    if (strlen(CONFIG_UPLINK_WIFI_SSID) == 0) {
        ESP_LOGE(TAG, "UPLINK_WIFI_SSID is empty, uplink disabled");
        return ESP_OK;
    }

    esp_err_t err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL);
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL);
    }
    if (err != ESP_OK) {
        return err;
    }

    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, CONFIG_UPLINK_WIFI_SSID, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, CONFIG_UPLINK_WIFI_PASS, sizeof(wc.sta.password));
    wc.sta.channel = CONFIG_CSI_CHANNEL; /* scan this channel first */
    wc.sta.scan_method = WIFI_FAST_SCAN; /* stop at the first match */
    wc.sta.threshold.authmode = strlen(CONFIG_UPLINK_WIFI_PASS) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.pmf_cfg.required = false;
    err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (err != ESP_OK) {
        return err;
    }

    if (xTaskCreate(uplink_task, "uplink", 5120, NULL, 3, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

#else /* !CONFIG_UPLINK_ENABLE */

esp_err_t uplink_start(bool is_gateway)
{
    (void)is_gateway;
    return ESP_OK;
}

#endif
