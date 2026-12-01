#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_now.h"
#include "esp_mac.h"
#include "esp_timer.h"

#include "mesh_discovery.h"

#define WIFI_CHANNEL            6
#define MAX_PEERS               8
#define MSG_TYPE_HEARTBEAT      0x01
#define HEARTBEAT_INTERVAL_MS   300
#define PEER_TIMEOUT_MS         1200
#define STATUS_LOG_INTERVAL_MS  2000
#define LOOP_TICK_MS            50

#define MESH_CHECK(x) do {                    \
        esp_err_t err_ = (x);                 \
        if (err_ != ESP_OK) {                 \
            return err_;                      \
        }                                     \
    } while (0)

static const char *TAG = "MESH_DISCOVERY";
static const uint8_t broadcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

typedef struct __attribute__((packed)) {
    uint8_t msg_type;
    uint8_t coord_mac[6];
    uint32_t epoch;
} heartbeat_pkt_t;

typedef struct {
    bool active;
    uint8_t mac[6];
    int64_t last_seen_ms;
    int8_t rssi;
} peer_entry_t;

static peer_entry_t peers[MAX_PEERS];
static uint8_t own_mac[6];
static uint8_t coord_mac[6];
static uint32_t current_epoch = 0;
static bool is_coordinator = true;
static bool topology_dirty = true;
static SemaphoreHandle_t peer_mutex;

static void upsert_peer(const uint8_t *mac, int8_t rssi)
{
    int64_t now_ms = esp_timer_get_time() / 1000;
    int free_idx = -1;

    for (int i = 0; i < MAX_PEERS; i++) {
        if (peers[i].active && memcmp(peers[i].mac, mac, 6) == 0) {
            peers[i].last_seen_ms = now_ms;
            peers[i].rssi = rssi;
            return;
        }
        if (!peers[i].active && free_idx == -1) {
            free_idx = i;
        }
    }

    if (free_idx != -1) {
        peers[free_idx].active = true;
        memcpy(peers[free_idx].mac, mac, 6);
        peers[free_idx].last_seen_ms = now_ms;
        peers[free_idx].rssi = rssi;
        topology_dirty = true;
        ESP_LOGI(TAG, "[JOIN] New node detected: " MACSTR " (RSSI: %d dBm)", MAC2STR(mac), rssi);
    }
}

static void espnow_recv_cb(const esp_now_recv_info_t *recv_info, const uint8_t *data, int len)
{
    if (recv_info == NULL || recv_info->src_addr == NULL || data == NULL ||
        len != sizeof(heartbeat_pkt_t)) {
        return;
    }

    const heartbeat_pkt_t *pkt = (const heartbeat_pkt_t *)data;
    if (pkt->msg_type != MSG_TYPE_HEARTBEAT) {
        return;
    }

    /* The radio reports the real source address; never trust the payload for identity. */
    const uint8_t *src_mac = recv_info->src_addr;
    if (memcmp(src_mac, own_mac, 6) == 0) {
        return;
    }

    int8_t rssi = (recv_info->rx_ctrl != NULL) ? recv_info->rx_ctrl->rssi : 0;

    xSemaphoreTake(peer_mutex, portMAX_DELAY);
    upsert_peer(src_mac, rssi);
    if (!is_coordinator && memcmp(src_mac, coord_mac, 6) == 0 && pkt->epoch > current_epoch) {
        current_epoch = pkt->epoch;
    }
    xSemaphoreGive(peer_mutex);
}

static void evaluate_topology(void)
{
    uint8_t best_mac[6];
    memcpy(best_mac, own_mac, 6);
    int active_count = 1;

    for (int i = 0; i < MAX_PEERS; i++) {
        if (peers[i].active) {
            active_count++;
            if (memcmp(peers[i].mac, best_mac, 6) < 0) {
                memcpy(best_mac, peers[i].mac, 6);
            }
        }
    }

    bool coord_changed = (memcmp(best_mac, coord_mac, 6) != 0);
    memcpy(coord_mac, best_mac, 6);
    is_coordinator = (memcmp(own_mac, coord_mac, 6) == 0);

    if (is_coordinator && (coord_changed || topology_dirty)) {
        current_epoch++;
    }

    const char *mode = "STANDALONE";
    if (active_count == 2) {
        mode = "PAIR_LINK";
    } else if (active_count >= 3) {
        mode = "MESH_TDMA";
    }

    ESP_LOGI(TAG, "=== TOPOLOGY RECONFIGURED ===");
    ESP_LOGI(TAG, "Mode: %s | Total Nodes: %d | Coordinator: " MACSTR " (%s) | Epoch: %lu",
             mode, active_count, MAC2STR(coord_mac),
             is_coordinator ? "SELF" : "REMOTE",
             (unsigned long)current_epoch);

    for (int i = 0; i < MAX_PEERS; i++) {
        if (peers[i].active) {
            ESP_LOGI(TAG, "  Link: " MACSTR " <-> " MACSTR " | RSSI: %d dBm",
                     MAC2STR(own_mac), MAC2STR(peers[i].mac), peers[i].rssi);
        }
    }

    topology_dirty = false;
}

static void network_task(void *pvParameters)
{
    int64_t last_hb_ms = 0;
    int64_t last_status_ms = 0;

    while (1) {
        int64_t now_ms = esp_timer_get_time() / 1000;

        xSemaphoreTake(peer_mutex, portMAX_DELAY);

        for (int i = 0; i < MAX_PEERS; i++) {
            if (peers[i].active && (now_ms - peers[i].last_seen_ms > PEER_TIMEOUT_MS)) {
                peers[i].active = false;
                topology_dirty = true;
                ESP_LOGW(TAG, "[LEAVE] Node timeout: " MACSTR, MAC2STR(peers[i].mac));
            }
        }

        if (topology_dirty) {
            evaluate_topology();
        }

        if (now_ms - last_hb_ms >= HEARTBEAT_INTERVAL_MS) {
            heartbeat_pkt_t pkt = {
                .msg_type = MSG_TYPE_HEARTBEAT,
                .epoch = current_epoch
            };
            memcpy(pkt.coord_mac, coord_mac, 6);

            xSemaphoreGive(peer_mutex);
            esp_now_send(broadcast_mac, (uint8_t *)&pkt, sizeof(pkt));
            last_hb_ms = now_ms;
        } else {
            xSemaphoreGive(peer_mutex);
        }

        if (now_ms - last_status_ms >= STATUS_LOG_INTERVAL_MS) {
            xSemaphoreTake(peer_mutex, portMAX_DELAY);
            int peer_count = 0;
            for (int i = 0; i < MAX_PEERS; i++) {
                if (peers[i].active) {
                    peer_count++;
                }
            }
            ESP_LOGI(TAG, "[HEARTBEAT] Self: " MACSTR " | Role: %s | Active Peers: %d | Epoch: %lu",
                     MAC2STR(own_mac),
                     is_coordinator ? "COORDINATOR" : "WORKER",
                     peer_count,
                     (unsigned long)current_epoch);
            xSemaphoreGive(peer_mutex);
            last_status_ms = now_ms;
        }

        vTaskDelay(pdMS_TO_TICKS(LOOP_TICK_MS));
    }
}

esp_err_t mesh_discovery_start(void)
{
    peer_mutex = xSemaphoreCreateMutex();
    if (peer_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memset(peers, 0, sizeof(peers));

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    MESH_CHECK(ret);

    MESH_CHECK(esp_netif_init());
    MESH_CHECK(esp_event_loop_create_default());

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    MESH_CHECK(esp_wifi_init(&cfg));
    MESH_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    MESH_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    MESH_CHECK(esp_wifi_start());
    MESH_CHECK(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20));
    MESH_CHECK(esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE));
    MESH_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    MESH_CHECK(esp_read_mac(own_mac, ESP_MAC_WIFI_STA));
    memcpy(coord_mac, own_mac, 6);

    MESH_CHECK(esp_now_init());
    MESH_CHECK(esp_now_register_recv_cb(espnow_recv_cb));

    esp_now_peer_info_t peer_info = {0};
    memcpy(peer_info.peer_addr, broadcast_mac, 6);
    peer_info.channel = WIFI_CHANNEL;
    peer_info.ifidx = WIFI_IF_STA;
    peer_info.encrypt = false;
    MESH_CHECK(esp_now_add_peer(&peer_info));

    ESP_LOGI(TAG, "Node initialized. Own MAC: " MACSTR " on Channel %d",
             MAC2STR(own_mac), WIFI_CHANNEL);

    if (xTaskCreate(network_task, "network_task", 4096, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}
