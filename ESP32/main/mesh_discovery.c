#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_now.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "mesh_discovery.h"
#include "proto.h"

#define WIFI_CHANNEL            CONFIG_CSI_CHANNEL
#define MAX_PEERS               8
#define HEARTBEAT_INTERVAL_MS   300
#define PEER_TIMEOUT_MS         1200
#define STATUS_LOG_INTERVAL_MS  2000
#define LOOP_TICK_MS            50
#define EVICT_MIN_RSSI          (-85)   /* do not evict a live peer for a weaker newcomer */
#define ROLE_SETTLE_MS          600     /* role must hold this long before listeners hear about it */

#define MESH_CHECK(x) do {                    \
        esp_err_t err_ = (x);                 \
        if (err_ != ESP_OK) {                 \
            return err_;                      \
        }                                     \
    } while (0)

static const char *TAG = "MESH_DISCOVERY";
static const uint8_t broadcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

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

static bool self_gateway = false;
static bool gateway_known = false;
static uint8_t gateway_mac[6];
static int64_t gateway_seen_ms = 0;

static mesh_rx_handler_t handlers[MSG_TYPE_MAX];
static mesh_role_cb_t role_cb = NULL;

typedef enum {
    PEER_UPDATED = 0,
    PEER_ADDED,
    PEER_EVICTED,   /* table was full, least recently heard peer was dropped */
    PEER_DROPPED,   /* table full and the newcomer is not worth an eviction */
} peer_evt_t;

/* Must be called with peer_mutex held. Never logs: the caller does that
 * after releasing the mutex so the Wi-Fi RX path is not blocked on the
 * UART. */
static peer_evt_t upsert_peer(const uint8_t *mac, int8_t rssi, uint8_t evicted_mac[6])
{
    int64_t now_ms = esp_timer_get_time() / 1000;
    int free_idx = -1;

    for (int i = 0; i < MAX_PEERS; i++) {
        if (peers[i].active && memcmp(peers[i].mac, mac, 6) == 0) {
            peers[i].last_seen_ms = now_ms;
            peers[i].rssi = rssi;
            return PEER_UPDATED;
        }
        if (!peers[i].active && free_idx == -1) {
            free_idx = i;
        }
    }

    peer_evt_t evt = PEER_ADDED;

    if (free_idx == -1) {
        /* Table full: drop the peer we have not heard from for the longest
         * time. If every slot is still fresh and the newcomer is weak,
         * prefer the established links instead. */
        free_idx = 0;
        for (int i = 1; i < MAX_PEERS; i++) {
            if (peers[i].last_seen_ms < peers[free_idx].last_seen_ms) {
                free_idx = i;
            }
        }
        if ((now_ms - peers[free_idx].last_seen_ms <= PEER_TIMEOUT_MS) &&
            rssi < EVICT_MIN_RSSI) {
            return PEER_DROPPED;
        }
        memcpy(evicted_mac, peers[free_idx].mac, 6);
        evt = PEER_EVICTED;
    }

    peers[free_idx].active = true;
    memcpy(peers[free_idx].mac, mac, 6);
    peers[free_idx].last_seen_ms = now_ms;
    peers[free_idx].rssi = rssi;
    topology_dirty = true;
    return evt;
}

static void dispatch(const uint8_t *src_mac, const uint8_t *data, int len, int8_t rssi)
{
    mesh_rx_handler_t h = handlers[data[0]];
    if (h != NULL) {
        h(src_mac, data, len, rssi);
    }
}

static void espnow_recv_cb(const esp_now_recv_info_t *recv_info, const uint8_t *data, int len)
{
    if (recv_info == NULL || recv_info->src_addr == NULL || data == NULL ||
        len < (int)sizeof(proto_hdr_t)) {
        return;
    }

    const proto_hdr_t *hdr = (const proto_hdr_t *)data;
    if (hdr->version != PROTO_VERSION || hdr->type == 0 || hdr->type >= MSG_TYPE_MAX) {
        return;
    }

    /* The radio reports the real source address; never trust the payload for identity. */
    const uint8_t *src_mac = recv_info->src_addr;
    if (memcmp(src_mac, own_mac, 6) == 0) {
        return;
    }

    int8_t rssi = (recv_info->rx_ctrl != NULL) ? recv_info->rx_ctrl->rssi : 0;

    if (hdr->type != MSG_HEARTBEAT) {
        dispatch(src_mac, data, len, rssi);
        return;
    }
    if (len != sizeof(msg_heartbeat_t)) {
        return;
    }

    const msg_heartbeat_t *pkt = (const msg_heartbeat_t *)data;
    uint8_t evicted_mac[6] = {0};
    peer_evt_t evt;
    bool gw_changed = false;

    xSemaphoreTake(peer_mutex, portMAX_DELAY);
    evt = upsert_peer(src_mac, rssi, evicted_mac);

    if ((pkt->flags & HB_FLAG_GATEWAY) && !self_gateway) {
        int64_t now_ms = esp_timer_get_time() / 1000;
        bool same = gateway_known && memcmp(gateway_mac, src_mac, 6) == 0;
        bool stale = !gateway_known || now_ms - gateway_seen_ms > PEER_TIMEOUT_MS;
        if (same || stale || memcmp(src_mac, gateway_mac, 6) < 0) {
            gw_changed = !same;
            memcpy(gateway_mac, src_mac, 6);
            gateway_known = true;
            gateway_seen_ms = now_ms;
        }
    }

    /* Coordinator gossip: the sender's view of who leads. Higher epoch wins,
     * ties go to the lower MAC. */
    if (memcmp(pkt->coord_mac, coord_mac, 6) != 0 &&
        (pkt->epoch > current_epoch ||
         (pkt->epoch == current_epoch && memcmp(pkt->coord_mac, coord_mac, 6) < 0))) {
        memcpy(coord_mac, pkt->coord_mac, 6);
        current_epoch = pkt->epoch;
        is_coordinator = (memcmp(own_mac, coord_mac, 6) == 0);
        topology_dirty = true;
    } else if (pkt->epoch > current_epoch) {
        current_epoch = pkt->epoch;
    }
    xSemaphoreGive(peer_mutex);

    if (evt == PEER_ADDED) {
        ESP_LOGI(TAG, "[JOIN] New node detected: " MACSTR " (RSSI: %d dBm)", MAC2STR(src_mac), rssi);
    } else if (evt == PEER_EVICTED) {
        ESP_LOGW(TAG, "[EVICT] Peer table full, dropping " MACSTR, MAC2STR(evicted_mac));
        ESP_LOGI(TAG, "[JOIN] New node detected: " MACSTR " (RSSI: %d dBm)", MAC2STR(src_mac), rssi);
    } else if (evt == PEER_DROPPED) {
        ESP_LOGD(TAG, "[FULL] Ignoring " MACSTR " (RSSI: %d dBm)", MAC2STR(src_mac), rssi);
    }
    if (gw_changed) {
        ESP_LOGI(TAG, "[GATEWAY] " MACSTR, MAC2STR(src_mac));
    }
}

static bool peer_active(const uint8_t mac[6])
{
    for (int i = 0; i < MAX_PEERS; i++) {
        if (peers[i].active && memcmp(peers[i].mac, mac, 6) == 0) {
            return true;
        }
    }
    return false;
}

/* Mutates the shared mesh state on a membership change. Must be called
 * with peer_mutex held; all logging happens in the log_* helpers below,
 * after the mutex is released.
 *
 * Election only decides who *should* lead based on what we hear directly;
 * the gossip in espnow_recv_cb() decides what everyone *agrees* on, and
 * the epoch breaks ties so the mesh converges instead of flapping.
 *
 * Liveness is direct-contact only: a coordinator we do not hear ourselves
 * counts as gone. Second-hand liveness would be self-sustaining, because
 * followers keep echoing a dead coordinator to each other. */
static void evaluate_topology(void)
{
    uint8_t best_mac[6];
    memcpy(best_mac, own_mac, 6);

    for (int i = 0; i < MAX_PEERS; i++) {
        if (peers[i].active && memcmp(peers[i].mac, best_mac, 6) < 0) {
            memcpy(best_mac, peers[i].mac, 6);
        }
    }

    bool self_is_coord = (memcmp(coord_mac, own_mac, 6) == 0);
    bool coord_alive = self_is_coord || peer_active(coord_mac);

    if (memcmp(best_mac, own_mac, 6) == 0) {
        if (!coord_alive) {
            /* The coordinator we followed is gone: take over, new generation. */
            memcpy(coord_mac, own_mac, 6);
            is_coordinator = true;
            current_epoch++;
        } else if (self_is_coord) {
            /* Still leading, but the membership changed. */
            current_epoch++;
        }
    } else if (memcmp(best_mac, coord_mac, 6) < 0) {
        /* A lower MAC is reachable; follow it. The epoch is reconciled from
         * its announcements, not reset here. */
        memcpy(coord_mac, best_mac, 6);
        is_coordinator = false;
    }

    topology_dirty = false;
}

/* Point-in-time copy of the mesh state, so logging can run without the
 * mutex held. Must be called with peer_mutex held. */
typedef struct {
    peer_entry_t peers[MAX_PEERS];
    int peer_count;
    uint8_t coord_mac[6];
    bool is_coordinator;
    uint32_t epoch;
    uint8_t left[MAX_PEERS][6];
    int left_count;
} mesh_snapshot_t;

static void snapshot_fill(mesh_snapshot_t *snap)
{
    memcpy(snap->peers, peers, sizeof(peers));
    snap->peer_count = 0;
    for (int i = 0; i < MAX_PEERS; i++) {
        if (snap->peers[i].active) {
            snap->peer_count++;
        }
    }
    memcpy(snap->coord_mac, coord_mac, 6);
    snap->is_coordinator = is_coordinator;
    snap->epoch = current_epoch;
}

static void log_leaves(const mesh_snapshot_t *snap)
{
    for (int i = 0; i < snap->left_count; i++) {
        ESP_LOGW(TAG, "[LEAVE] Node timeout: " MACSTR, MAC2STR(snap->left[i]));
    }
}

static void log_topology(const mesh_snapshot_t *snap)
{
    int total_nodes = snap->peer_count + 1;
    const char *mode = "STANDALONE";
    if (total_nodes == 2) {
        mode = "PAIR_LINK";
    } else if (total_nodes >= 3) {
        mode = "MESH_TDMA";
    }

    ESP_LOGI(TAG, "=== TOPOLOGY RECONFIGURED ===");
    ESP_LOGI(TAG, "Mode: %s | Total Nodes: %d | Coordinator: " MACSTR " (%s) | Epoch: %lu",
             mode, total_nodes, MAC2STR(snap->coord_mac),
             snap->is_coordinator ? "SELF" : "REMOTE",
             (unsigned long)snap->epoch);

    for (int i = 0; i < MAX_PEERS; i++) {
        if (snap->peers[i].active) {
            ESP_LOGI(TAG, "  Link: " MACSTR " <-> " MACSTR " | RSSI: %d dBm",
                     MAC2STR(own_mac), MAC2STR(snap->peers[i].mac), snap->peers[i].rssi);
        }
    }
}

static void log_status(const mesh_snapshot_t *snap)
{
    ESP_LOGI(TAG, "[HEARTBEAT] Self: " MACSTR " | Role: %s | Active Peers: %d | Epoch: %lu%s",
             MAC2STR(own_mac),
             snap->is_coordinator ? "COORDINATOR" : "WORKER",
             snap->peer_count,
             (unsigned long)snap->epoch,
             self_gateway ? " | GATEWAY" : "");
}

static void network_task(void *pvParameters)
{
    int64_t last_hb_ms = 0;
    int64_t last_status_ms = 0;
    int hb_fail_streak = 0;
    mesh_snapshot_t snap;

    bool notified = false;
    bool notified_coord = false;
    uint8_t notified_mac[6] = {0};
    bool pending_coord = false;
    uint8_t pending_mac[6] = {0};
    int64_t pending_since_ms = 0;

    while (1) {
        int64_t now_ms = esp_timer_get_time() / 1000;
        msg_heartbeat_t pkt = {
            .hdr = { .type = MSG_HEARTBEAT, .version = PROTO_VERSION },
            .flags = self_gateway ? HB_FLAG_GATEWAY : 0,
        };
        bool log_topo;
        bool cur_coord;
        uint8_t cur_mac[6];
        bool send_hb;
        bool log_status_now;

        snap.left_count = 0;

        /* --- locked section: state mutation only, no logging --- */
        xSemaphoreTake(peer_mutex, portMAX_DELAY);

        for (int i = 0; i < MAX_PEERS; i++) {
            if (peers[i].active && (now_ms - peers[i].last_seen_ms > PEER_TIMEOUT_MS)) {
                peers[i].active = false;
                topology_dirty = true;
                memcpy(snap.left[snap.left_count++], peers[i].mac, 6);
            }
        }

        log_topo = topology_dirty;
        if (log_topo) {
            evaluate_topology();
        }

        send_hb = (now_ms - last_hb_ms >= HEARTBEAT_INTERVAL_MS);
        if (send_hb) {
            pkt.epoch = current_epoch;
            memcpy(pkt.coord_mac, coord_mac, 6);
        }

        log_status_now = (now_ms - last_status_ms >= STATUS_LOG_INTERVAL_MS);
        if (log_topo || log_status_now) {
            snapshot_fill(&snap);
        }

        cur_coord = is_coordinator;
        memcpy(cur_mac, coord_mac, 6);

        if (gateway_known && !self_gateway && now_ms - gateway_seen_ms > PEER_TIMEOUT_MS) {
            gateway_known = false;
        }

        xSemaphoreGive(peer_mutex);
        /* --- unlocked section: logging and radio I/O --- */

        log_leaves(&snap);

        if (log_topo) {
            log_topology(&snap);
        }

        if (send_hb) {
            esp_err_t err = esp_now_send(broadcast_mac, (uint8_t *)&pkt, sizeof(pkt));
            if (err == ESP_OK) {
                hb_fail_streak = 0;
                last_hb_ms = now_ms;
            } else {
                /* Leave last_hb_ms alone so the next 50 ms tick retries
                 * instead of waiting out a whole interval. */
                int streak = ++hb_fail_streak;
                if (streak == 1 || (streak % 20) == 0) {
                    ESP_LOGW(TAG, "Heartbeat send failed (%d in a row): %s",
                             streak, esp_err_to_name(err));
                }
            }
        }

        if (log_status_now) {
            log_status(&snap);
            last_status_ms = now_ms;
        }

        /* Debounce: during convergence a node can briefly believe it leads. */
        if (cur_coord != pending_coord || memcmp(cur_mac, pending_mac, 6) != 0) {
            pending_coord = cur_coord;
            memcpy(pending_mac, cur_mac, 6);
            pending_since_ms = now_ms;
        }
        if (now_ms - pending_since_ms >= ROLE_SETTLE_MS &&
            (!notified || pending_coord != notified_coord || memcmp(pending_mac, notified_mac, 6) != 0)) {
            notified = true;
            notified_coord = pending_coord;
            memcpy(notified_mac, pending_mac, 6);
            ESP_LOGI(TAG, "[ROLE] %s, coordinator " MACSTR,
                     notified_coord ? "SOUNDER (coordinator)" : "RECEIVER", MAC2STR(notified_mac));
            if (role_cb != NULL) {
                role_cb(notified_coord, notified_mac);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(LOOP_TICK_MS));
    }
}

esp_err_t mesh_register_handler(uint8_t type, mesh_rx_handler_t cb)
{
    if (type == 0 || type == MSG_HEARTBEAT || type >= MSG_TYPE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    handlers[type] = cb;
    return ESP_OK;
}

void mesh_on_role_change(mesh_role_cb_t cb)
{
    role_cb = cb;
}

void mesh_own_mac(uint8_t mac[6])
{
    memcpy(mac, own_mac, 6);
}

int mesh_peer_snapshot(uint8_t macs[][6], int max)
{
    int n = 0;
    xSemaphoreTake(peer_mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_PEERS && n < max; i++) {
        if (peers[i].active) {
            memcpy(macs[n++], peers[i].mac, 6);
        }
    }
    xSemaphoreGive(peer_mutex);
    return n;
}

bool mesh_coordinator(uint8_t mac[6])
{
    xSemaphoreTake(peer_mutex, portMAX_DELAY);
    bool self = is_coordinator;
    memcpy(mac, coord_mac, 6);
    xSemaphoreGive(peer_mutex);
    return self;
}

bool mesh_gateway(uint8_t mac[6])
{
    xSemaphoreTake(peer_mutex, portMAX_DELAY);
    bool known = self_gateway || gateway_known;
    memcpy(mac, self_gateway ? own_mac : gateway_mac, 6);
    xSemaphoreGive(peer_mutex);
    return known;
}

bool mesh_is_gateway(void)
{
    return self_gateway;
}

esp_err_t mesh_send(const uint8_t *dst, const void *data, int len)
{
    if (dst == NULL) {
        return esp_now_send(broadcast_mac, data, len);
    }
    if (memcmp(dst, own_mac, 6) == 0) {
        dispatch(own_mac, data, len, 0);
        return ESP_OK;
    }
    if (!esp_now_is_peer_exist(dst)) {
        esp_now_peer_info_t info = {0};
        memcpy(info.peer_addr, dst, 6);
        info.channel = WIFI_CHANNEL;
        info.ifidx = WIFI_IF_STA;
        info.encrypt = false;
        esp_err_t err = esp_now_add_peer(&info);
        if (err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
            return err;
        }
    }
    return esp_now_send(dst, data, len);
}

esp_err_t mesh_discovery_start(bool is_gateway)
{
    peer_mutex = xSemaphoreCreateMutex();
    if (peer_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memset(peers, 0, sizeof(peers));

    MESH_CHECK(esp_netif_init());
    MESH_CHECK(esp_event_loop_create_default());
#if CONFIG_UPLINK_ENABLE
    if (is_gateway && esp_netif_create_default_wifi_sta() == NULL) {
        return ESP_FAIL;
    }
#endif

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

    /* HT20 MCS0 on every broadcast (sounding and heartbeats), so receivers
     * get HT-LTF CSI with one consistent format. */
    esp_now_rate_config_t rate = {
        .phymode = WIFI_PHY_MODE_HT20,
        .rate = WIFI_PHY_RATE_MCS0_LGI,
        .ersu = false,
        .dcm = false,
    };
    MESH_CHECK(esp_now_set_peer_rate_config(broadcast_mac, &rate));

    self_gateway = is_gateway;

    ESP_LOGI(TAG, "Node initialized. Own MAC: " MACSTR " on Channel %d%s",
             MAC2STR(own_mac), WIFI_CHANNEL, self_gateway ? " (gateway)" : "");

    if (xTaskCreate(network_task, "network_task", 4096, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}
