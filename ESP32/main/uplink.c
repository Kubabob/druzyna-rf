#include "uplink.h"

#include "sdkconfig.h"

#if CONFIG_UPLINK_ENABLE

#include <errno.h>
#include <stdlib.h>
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
#include "tee.h"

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

#define LOOP_MS       50
#define OUT_MAX       1700   /* > tee LINE_MAX, so any queued line fits one datagram */
#define IN_MAX        512
#define RECENT_IDS    8
#define REPEAT_MS     100

static struct sockaddr_in s_dst;
static bool s_have_dst;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static int open_socket(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        return -1;
    }
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    /* Bound to the uplink port, so the host can answer to the port it hears from. */
    struct sockaddr_in me = {.sin_family = AF_INET, .sin_port = htons(CONFIG_UPLINK_PORT),
                             .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(sock, (struct sockaddr *)&me, sizeof(me)) < 0) {
        ESP_LOGE(TAG, "bind :%d failed (errno %d)", CONFIG_UPLINK_PORT, errno);
        close(sock);
        return -1;
    }
    return sock;
}

static void send_to_dst(int sock, const char *buf, int n)
{
    if (sock < 0 || !s_have_dst || n <= 0) {
        return;
    }
    if (sendto(sock, buf, n, 0, (struct sockaddr *)&s_dst, sizeof(s_dst)) < 0) {
        ESP_LOGW(TAG, "sendto failed (errno %d)", errno);
    }
}

#if CONFIG_UPLINK_CMD_ENABLE

/* Ids of recent commands: a resent command is acknowledged again, not rerun. */
static uint32_t s_recent[RECENT_IDS];
static int s_recent_next;

static bool seen_id(uint32_t id)
{
    for (int i = 0; i < RECENT_IDS; i++) {
        if (s_recent[i] == id) {
            return true;
        }
    }
    s_recent[s_recent_next] = id;
    s_recent_next = (s_recent_next + 1) % RECENT_IDS;
    return false;
}

/* One line: [TOKEN ' '] ['@' id ' '] command. */
static void handle_cmd_line(char *line, const struct sockaddr_in *src)
{
    const char *tok = CONFIG_UPLINK_CMD_TOKEN;
    size_t tl = strlen(tok);
    if (tl > 0) {
        if (strncmp(line, tok, tl) != 0 || line[tl] != ' ') {
            ESP_LOGW(TAG, "command from %s without the token, dropped", inet_ntoa(src->sin_addr));
            return;
        }
        line += tl + 1;
    }
    while (*line == ' ') {
        line++;
    }
    uint32_t id = 0;
    if (*line == '@') {
        char *end;
        id = strtoul(line + 1, &end, 10);
        line = end;
        while (*line == ' ') {
            line++;
        }
    }
    if (*line == '\0') {
        return;
    }
    if (id != 0 && seen_id(id)) {
        printf("#J:{\"t\":%lld,\"ev\":\"ack\",\"id\":%lu,\"dup\":1}\n", (long long)now_ms(), (unsigned long)id);
        fflush(stdout);
        return;
    }
    ESP_LOGI(TAG, "udp command from %s: %s", inet_ntoa(src->sin_addr), line);
    gateway_exec_line(line);
    if (id != 0) {
        printf("#J:{\"t\":%lld,\"ev\":\"ack\",\"id\":%lu,\"dup\":0}\n", (long long)now_ms(), (unsigned long)id);
        fflush(stdout);
    }
}

static void handle_datagram(char *buf, int n, const struct sockaddr_in *src)
{
#if !CONFIG_UPLINK_CMD_ANY_SOURCE
    if (!s_have_dst || src->sin_addr.s_addr != s_dst.sin_addr.s_addr) {
        ESP_LOGW(TAG, "command from %s ignored: only %s may send commands", inet_ntoa(src->sin_addr),
                 CONFIG_UPLINK_HOST_IP);
        return;
    }
#else
    /* Output follows whoever sent the last command. */
    if (!s_have_dst || src->sin_addr.s_addr != s_dst.sin_addr.s_addr || src->sin_port != s_dst.sin_port) {
        ESP_LOGI(TAG, "output now goes to %s:%u", inet_ntoa(src->sin_addr), ntohs(src->sin_port));
    }
    s_dst = *src;
    s_have_dst = true;
#endif
    buf[n] = '\0';
    char *save = NULL;
    for (char *line = strtok_r(buf, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        handle_cmd_line(line, src);
    }
}

#endif /* CONFIG_UPLINK_CMD_ENABLE */

static void uplink_task(void *arg)
{
    static char out[OUT_MAX];
    static char again[OUT_MAX];
    int again_n = 0;
    int64_t again_at_us = 0;
#if CONFIG_UPLINK_AGG_ENABLE
    static char agg[1800];
    unsigned counts[GW_ROOM_COUNT] = {0};
    unsigned samples = 0;
    int64_t window_start_us = esp_timer_get_time();
#endif
#if CONFIG_UPLINK_CMD_ENABLE
    static char in[IN_MAX + 1];
#endif

    int sock = open_socket();
    int64_t next_try_us = 0;
    int64_t next_sample_us = esp_timer_get_time();
    bool was_ready = false;

    for (;;) {
        int64_t now = esp_timer_get_time();

        if (sock < 0) {
            sock = open_socket();
        }

#if CONFIG_UPLINK_AGG_ENABLE
        /* Aggregate: one room-state sample per second. */
        if (now >= next_sample_us) {
            counts[gateway_room_state()]++;
            samples++;
            next_sample_us += SAMPLE_PERIOD_MS * 1000;
        }
#else
        (void)next_sample_us;
#endif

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
            } else if (s_have_dst) {
                ESP_LOGI(TAG, "online on channel %u, output to %s:%u", ch, inet_ntoa(s_dst.sin_addr),
                         ntohs(s_dst.sin_port));
            } else {
                ESP_LOGI(TAG, "online on channel %u, waiting for a command on :%d", ch, CONFIG_UPLINK_PORT);
            }
        }
        was_ready = s_ip_ready;
        tee_set_enabled(s_ip_ready && s_have_dst);

#if CONFIG_UPLINK_AGG_ENABLE
        if (now - window_start_us >= (int64_t)CONFIG_UPLINK_INTERVAL_S * 1000000) {
            if (s_ip_ready && s_have_dst) {
                int n = snprintf(agg, sizeof(agg),
                                 "{\"t\":%lld,\"ev\":\"agg\",\"interval_s\":%d,\"samples\":%u,"
                                 "\"counts\":{\"UNKNOWN\":%u,\"EMPTY\":%u,\"STILL\":%u,\"MOVING\":%u,"
                                 "\"CALIBRATING\":%u},\"snapshot\":",
                                 (long long)(now / 1000), CONFIG_UPLINK_INTERVAL_S, samples,
                                 counts[GW_ROOM_UNKNOWN], counts[GW_ROOM_EMPTY], counts[GW_ROOM_STILL],
                                 counts[GW_ROOM_MOVING], counts[GW_ROOM_CALIBRATING]);
                int m = (n > 0 && (size_t)n < sizeof(agg) - 2)
                            ? gateway_state_json(agg + n, sizeof(agg) - n - 2)
                            : -1;
                if (m < 0) {
                    ESP_LOGW(TAG, "report does not fit the buffer, skipped");
                } else {
                    n += m;
                    agg[n++] = '}';
                    agg[n] = '\0';
                    send_to_dst(sock, agg, n);
                }
            }
            /* Each report covers its own interval, sent or not. */
            memset(counts, 0, sizeof(counts));
            samples = 0;
            window_start_us = now;
        }
#endif

        /* Console output copied by tee, packed into as few datagrams as possible.
         * Datagrams carrying a calibration event are sent a second time
         * REPEAT_MS later: a lost one stalls the host's wizard, and Wi-Fi
         * drops single UDP datagrams now and then. The host drops the copy. */
        if (s_ip_ready) {
            size_t n;
            while ((n = tee_take(out, sizeof(out) - 1)) > 0) {
                send_to_dst(sock, out, (int)n);
                out[n] = '\0';
                if (strstr(out, "\"ev\":\"cal\"") != NULL) {
                    if (again_n > 0) {
                        send_to_dst(sock, again, again_n);
                    }
                    memcpy(again, out, n);
                    again_n = (int)n;
                    again_at_us = now + REPEAT_MS * 1000;
                }
            }
        }
        if (again_n > 0 && now >= again_at_us) {
            send_to_dst(sock, again, again_n);
            again_n = 0;
        }

#if CONFIG_UPLINK_CMD_ENABLE
        if (sock >= 0) {
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(sock, &rd);
            struct timeval tv = {.tv_sec = 0, .tv_usec = LOOP_MS * 1000};
            if (select(sock + 1, &rd, NULL, NULL, &tv) > 0 && FD_ISSET(sock, &rd)) {
                struct sockaddr_in src;
                socklen_t sl = sizeof(src);
                int n = recvfrom(sock, in, IN_MAX, 0, (struct sockaddr *)&src, &sl);
                if (n > 0) {
                    handle_datagram(in, n, &src);
                }
            }
            continue;
        }
#endif
        vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
    }
}

esp_err_t uplink_start(bool is_gateway)
{
    if (!is_gateway) {
        return ESP_OK;
    }

    s_dst.sin_family = AF_INET;
    s_dst.sin_port = htons(CONFIG_UPLINK_PORT);
    if (strlen(CONFIG_UPLINK_HOST_IP) > 0) {
        if (inet_pton(AF_INET, CONFIG_UPLINK_HOST_IP, &s_dst.sin_addr) != 1) {
            ESP_LOGE(TAG, "invalid UPLINK_HOST_IP '%s', uplink disabled", CONFIG_UPLINK_HOST_IP);
            return ESP_OK;
        }
        s_have_dst = true;
    } else {
#if !(CONFIG_UPLINK_CMD_ENABLE && CONFIG_UPLINK_CMD_ANY_SOURCE)
        ESP_LOGE(TAG, "UPLINK_HOST_IP is empty and commands from any source are off, uplink disabled");
        return ESP_OK;
#endif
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

    if (xTaskCreate(uplink_task, "uplink", 6144, NULL, 3, NULL) != pdPASS) {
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
