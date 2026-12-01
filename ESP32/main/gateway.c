#include "gateway.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "csi_dsp.h"
#include "csi_node.h"
#include "mesh_discovery.h"
#include "proto.h"
#include "store.h"

static const char *TAG = "gateway";

#define MAX_NODES       8
#define CTRL_REPEATS    3
#define CTRL_GAP_MS     30
#define CMD_LINE_MAX        96
#define JSON_PREFIX     "#J:"
#define UART_NUM        CONFIG_ESP_CONSOLE_UART_NUM

typedef struct {
    bool used;
    uint8_t mac[6];
    int64_t seen_ms;
    msg_result_t r;
} node_entry_t;

typedef struct {
    uint8_t src[6];
    msg_cal_report_t r;
} report_item_t;

static bool s_gateway;
static node_entry_t s_nodes[MAX_NODES];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static QueueHandle_t s_reports;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void on_result(const uint8_t src[6], const uint8_t *data, int len, int8_t rssi)
{
    if (len != sizeof(msg_result_t)) {
        return;
    }
    int64_t t = now_ms();
    portENTER_CRITICAL(&s_mux);
    int slot = -1;
    for (int i = 0; i < MAX_NODES; i++) {
        if (s_nodes[i].used && memcmp(s_nodes[i].mac, src, 6) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < MAX_NODES; i++) {
            if (!s_nodes[i].used || t - s_nodes[i].seen_ms > CONFIG_GATEWAY_STALE_MS) {
                slot = i;
                break;
            }
        }
    }
    if (slot >= 0) {
        s_nodes[slot].used = true;
        memcpy(s_nodes[slot].mac, src, 6);
        s_nodes[slot].seen_ms = t;
        memcpy(&s_nodes[slot].r, data, sizeof(msg_result_t));
    }
    portEXIT_CRITICAL(&s_mux);
}

static void on_report(const uint8_t src[6], const uint8_t *data, int len, int8_t rssi)
{
    if (len != sizeof(msg_cal_report_t)) {
        return;
    }
    report_item_t it;
    memcpy(it.src, src, 6);
    memcpy(&it.r, data, sizeof(it.r));
    xQueueSend(s_reports, &it, 0);
}

static const char *status_name(uint8_t st)
{
    switch (st) {
    case DSP_OK:                return "ok";
    case DSP_ERR_NO_FRAMES:     return "no_frames";
    case DSP_ERR_NO_EMPTY:      return "need_empty_first";
    case DSP_ERR_FEW_WINDOWS:   return "few_windows";
    case DSP_ERR_MISSING_PHASE: return "missing_phase";
    case DSP_ERR_BUSY:          return "busy";
    case DSP_ERR_UNCALIBRATED:  return "uncalibrated";
    case DSP_ERR_ABORTED:       return "aborted";
    }
    return "?";
}

static const char *event_name(uint8_t ev)
{
    switch (ev) {
    case CAL_EV_PHASE:  return "phase_done";
    case CAL_EV_FINISH: return "finish";
    case CAL_EV_RECAL:  return "recal_done";
    case CAL_EV_CLEAR:  return "clear";
    case CAL_EV_START:  return "start";
    }
    return "?";
}

static void print_report(const report_item_t *it)
{
    const msg_cal_report_t *r = &it->r;
    printf(JSON_PREFIX "{\"t\":%lld,\"ev\":\"cal\",\"rx\":\"" MACSTR "\",\"tx\":\"" MACSTR "\","
           "\"event\":\"%s\",\"phase\":\"%s\",\"status\":\"%s\",\"windows\":%u",
           (long long)now_ms(), MAC2STR(it->src), MAC2STR(r->tx_mac), event_name(r->event),
           r->phase == 0xFF ? "recal" : dsp_phase_name((dsp_phase_t)r->phase), status_name(r->status),
           r->n_windows);
    if ((r->event == CAL_EV_FINISH || r->event == CAL_EV_RECAL) && r->status == DSP_OK) {
        printf(",\"n_active\":%u,\"p_thr\":%.5f,\"p_lo\":%.5f,\"p_hi\":%.5f,\"m_feat\":\"%s\","
               "\"m_thr\":%.5f,\"m_auc\":%.3f,\"m_use\":%u",
               r->n_active, r->p_thr, r->p_lo, r->p_hi, dsp_feat_name((dsp_feat_id_t)r->m_feat), r->m_thr,
               r->m_auc, r->m_use);
    }
    printf("}\n");
}

const char *gateway_room_name(gw_room_t r)
{
    switch (r) {
    case GW_ROOM_EMPTY:       return "EMPTY";
    case GW_ROOM_STILL:       return "STILL";
    case GW_ROOM_MOVING:      return "MOVING";
    case GW_ROOM_CALIBRATING: return "CALIBRATING";
    default:                  return "UNKNOWN";
    }
}

/* Copies the node table and merges it into one room state. Stale entries come
 * back with used == false. Priority: CALIBRATING > UNKNOWN > MOVING > STILL > EMPTY. */
static gw_room_t snapshot_state(node_entry_t nodes[MAX_NODES], uint8_t tx[6])
{
    int64_t t = now_ms();
    portENTER_CRITICAL(&s_mux);
    memcpy(nodes, s_nodes, sizeof(node_entry_t) * MAX_NODES);
    portEXIT_CRITICAL(&s_mux);

    mesh_coordinator(tx);

    bool any_live = false, any_cal = false, present = false, moving = false;
    for (int i = 0; i < MAX_NODES; i++) {
        if (!nodes[i].used || t - nodes[i].seen_ms > CONFIG_GATEWAY_STALE_MS) {
            nodes[i].used = false;
            continue;
        }
        const msg_result_t *r = &nodes[i].r;
        switch (r->state) {
        case DSP_STATE_EMPTY:
            any_live = true;
            break;
        case DSP_STATE_STILL:
            any_live = present = true;
            break;
        case DSP_STATE_MOVING:
            any_live = present = moving = true;
            break;
        case DSP_STATE_CALIBRATING:
            any_cal = true;
            break;
        default:
            break;
        }
    }
    return any_cal ? GW_ROOM_CALIBRATING
           : !any_live ? GW_ROOM_UNKNOWN
           : moving ? GW_ROOM_MOVING
           : present ? GW_ROOM_STILL : GW_ROOM_EMPTY;
}

gw_room_t gateway_room_state(void)
{
    node_entry_t nodes[MAX_NODES];
    uint8_t tx[6];
    return snapshot_state(nodes, tx);
}

int gateway_state_json(char *buf, size_t len)
{
    node_entry_t nodes[MAX_NODES];
    uint8_t tx[6];
    gw_room_t room = snapshot_state(nodes, tx);

    int n = snprintf(buf, len, "{\"t\":%lld,\"ev\":\"state\",\"tx\":\"" MACSTR "\",\"state\":\"%s\",\"nodes\":[",
                     (long long)now_ms(), MAC2STR(tx), gateway_room_name(room));
    bool first = true;
    for (int i = 0; i < MAX_NODES; i++) {
        if (!nodes[i].used) {
            continue;
        }
        if (n < 0 || (size_t)n >= len) {
            return -1;
        }
        const msg_result_t *r = &nodes[i].r;
        n += snprintf(buf + n, len - n,
                      "%s{\"rx\":\"" MACSTR "\",\"tx\":\"" MACSTR "\",\"state\":\"%s\",\"pr\":%.2f,\"mr\":%.2f,"
                      "\"n\":%u,\"rssi\":%d,\"cal\":%d,\"mu\":%d}",
                      first ? "" : ",", MAC2STR(nodes[i].mac), MAC2STR(r->tx_mac),
                      dsp_state_name((dsp_state_t)r->state), r->pr_q8 / 256.0f, r->mr_q8 / 256.0f, r->n_frames,
                      r->rssi, !!(r->flags & RESULT_FLAG_CALIBRATED), !!(r->flags & RESULT_FLAG_MOTION_USE));
        first = false;
    }
    if (n < 0 || (size_t)n >= len) {
        return -1;
    }
    n += snprintf(buf + n, len - n, "]}");
    return ((size_t)n >= len) ? -1 : n;
}

static void print_state(void)
{
    node_entry_t nodes[MAX_NODES];
    uint8_t tx[6];
    int64_t t = now_ms();
    const char *room = gateway_room_name(snapshot_state(nodes, tx));

    printf(JSON_PREFIX "{\"t\":%lld,\"ev\":\"state\",\"tx\":\"" MACSTR "\",\"state\":\"%s\",\"nodes\":[",
           (long long)t, MAC2STR(tx), room);
    bool first = true;
    for (int i = 0; i < MAX_NODES; i++) {
        if (!nodes[i].used) {
            continue;
        }
        const msg_result_t *r = &nodes[i].r;
        printf("%s{\"rx\":\"" MACSTR "\",\"tx\":\"" MACSTR "\",\"state\":\"%s\",\"pr\":%.2f,\"mr\":%.2f,"
               "\"n\":%u,\"rssi\":%d,\"cal\":%d,\"mu\":%d}",
               first ? "" : ",", MAC2STR(nodes[i].mac), MAC2STR(r->tx_mac),
               dsp_state_name((dsp_state_t)r->state), r->pr_q8 / 256.0f, r->mr_q8 / 256.0f, r->n_frames,
               r->rssi, !!(r->flags & RESULT_FLAG_CALIBRATED), !!(r->flags & RESULT_FLAG_MOTION_USE));
        first = false;
    }
    printf("]}\n");
}

static void output_task(void *arg)
{
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        report_item_t it;
        while (xQueueReceive(s_reports, &it, 0) == pdTRUE) {
            print_report(&it);
        }
        print_state();
        fflush(stdout);
        TickType_t next = wake + pdMS_TO_TICKS(1000);
        while ((int32_t)(next - xTaskGetTickCount()) > 0) {
            if (xQueueReceive(s_reports, &it, next - xTaskGetTickCount()) == pdTRUE) {
                print_report(&it);
                fflush(stdout);
            }
        }
        wake = next;
    }
}

static void send_ctrl(uint8_t cmd, uint8_t phase, uint16_t duration_s)
{
    msg_ctrl_t m = {
        .hdr = {.type = MSG_CTRL, .version = PROTO_VERSION},
        .cmd = cmd,
        .phase = phase,
        .duration_s = duration_s,
        .nonce = esp_random(),
    };
    csi_node_ctrl(&m);
    for (int i = 0; i < CTRL_REPEATS; i++) {
        esp_err_t err = mesh_send(NULL, &m, sizeof(m));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "control broadcast failed: %s", esp_err_to_name(err));
        }
        vTaskDelay(pdMS_TO_TICKS(CTRL_GAP_MS));
    }
    printf(JSON_PREFIX "{\"t\":%lld,\"ev\":\"cmd\",\"cmd\":%u,\"phase\":%u,\"duration\":%u,\"nonce\":%lu}\n",
           (long long)now_ms(), cmd, phase, duration_s, (unsigned long)m.nonce);
}

static void help(void)
{
    printf("commands:\n"
           "  calib empty|still|walk [s]  record one calibration phase (default %d s)\n"
           "  calib finish                compute and store thresholds\n"
           "  calib abort | calib clear   stop a phase | erase stored calibration\n"
           "  recal [s]                   refresh the empty-room reference (room must be empty)\n"
           "  status                      print mesh role and room state\n"
           "  gw on|off                   make this node the gateway (reboots)\n",
           CONFIG_CAL_DEFAULT_S);
}

static int parse_secs(const char *s)
{
    if (s == NULL) {
        return CONFIG_CAL_DEFAULT_S;
    }
    int v = atoi(s);
    return v < 1 ? -1 : (v > 600 ? 600 : v);
}

static void handle_line(char *line)
{
    char *argv[4] = {0};
    int argc = 0;
    for (char *tok = strtok(line, " \t"); tok && argc < 4; tok = strtok(NULL, " \t")) {
        argv[argc++] = tok;
    }
    if (argc == 0) {
        return;
    }

    if (strcmp(argv[0], "gw") == 0 && argc == 2 && (!strcmp(argv[1], "on") || !strcmp(argv[1], "off"))) {
        bool on = strcmp(argv[1], "on") == 0;
        esp_err_t err = store_gateway_set(on);
        printf("gateway %s: %s, rebooting\n", on ? "on" : "off", esp_err_to_name(err));
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    }
    if (strcmp(argv[0], "status") == 0) {
        uint8_t own[6], coord[6], gw[6];
        mesh_own_mac(own);
        bool self = mesh_coordinator(coord);
        bool has_gw = mesh_gateway(gw);
        printf("self " MACSTR " role %s, coordinator " MACSTR ", gateway ", MAC2STR(own),
               self ? "SOUNDER" : "RECEIVER", MAC2STR(coord));
        if (has_gw) {
            printf(MACSTR "%s\n", MAC2STR(gw), s_gateway ? " (self)" : "");
        } else {
            printf("unknown\n");
        }
        if (s_gateway) {
            print_state();
        }
        return;
    }
    if (strcmp(argv[0], "help") == 0) {
        help();
        return;
    }
    if (!s_gateway) {
        printf("not the gateway; only 'status' and 'gw on|off' work here\n");
        return;
    }

    if (strcmp(argv[0], "calib") == 0 && argc >= 2) {
        static const char *phases[] = {"empty", "still", "walk"};
        for (int p = 0; p < DSP_PHASE_COUNT; p++) {
            if (strcmp(argv[1], phases[p]) == 0) {
                int s = parse_secs(argv[2]);
                if (s < 4) {
                    printf("duration must be at least 4 s\n");
                    return;
                }
                send_ctrl(CTRL_CAL_PHASE, (uint8_t)p, (uint16_t)s);
                return;
            }
        }
        if (strcmp(argv[1], "finish") == 0) {
            send_ctrl(CTRL_CAL_FINISH, 0, 0);
            return;
        }
        if (strcmp(argv[1], "abort") == 0) {
            send_ctrl(CTRL_CAL_ABORT, 0, 0);
            return;
        }
        if (strcmp(argv[1], "clear") == 0) {
            send_ctrl(CTRL_CAL_CLEAR, 0, 0);
            return;
        }
    }
    if (strcmp(argv[0], "recal") == 0) {
        int s = parse_secs(argv[1]);
        if (s < 1) {
            printf("bad duration\n");
            return;
        }
        send_ctrl(CTRL_RECAL, 0, (uint16_t)s);
        return;
    }
    printf("unknown command, try 'help'\n");
}

static void console_task(void *arg)
{
    char line[CMD_LINE_MAX];
    int n = 0;
    for (;;) {
        uint8_t ch;
        if (uart_read_bytes(UART_NUM, &ch, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (n > 0) {
                line[n] = '\0';
                handle_line(line);
                fflush(stdout);
                n = 0;
            }
        } else if (n < CMD_LINE_MAX - 1) {
            line[n++] = (char)ch;
        }
    }
}

esp_err_t gateway_init(bool is_gateway)
{
    s_gateway = is_gateway;
    if (!is_gateway) {
        return ESP_OK;
    }
    s_reports = xQueueCreate(16, sizeof(report_item_t));
    if (s_reports == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = mesh_register_handler(MSG_RESULT, on_result);
    if (err == ESP_OK) {
        err = mesh_register_handler(MSG_CAL_REPORT, on_report);
    }
    return err;
}

esp_err_t gateway_start(void)
{
    esp_err_t err = uart_driver_install(UART_NUM, 512, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        return err;
    }
    uart_vfs_dev_use_driver(UART_NUM);

    if (xTaskCreate(console_task, "console", 4096, NULL, 3, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (s_gateway && xTaskCreate(output_task, "gw_out", 4096, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "console ready%s, type 'help'", s_gateway ? " (gateway)" : "");
    return ESP_OK;
}
