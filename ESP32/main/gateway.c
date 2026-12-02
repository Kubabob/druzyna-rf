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
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "calib.h"
#include "csi_dsp.h"
#include "csi_node.h"
#include "mesh_discovery.h"
#include "proto.h"
#include "store.h"

static const char *TAG = "gateway";

#define MAX_NODES       8
#define CMD_LINE_MAX    96
#define JSON_PREFIX     "#J:"
#define UART_NUM        CONFIG_ESP_CONSOLE_UART_NUM

typedef struct {
    bool used;
    uint8_t mac[6];
    int64_t seen_ms;
    msg_result_t r;
} node_entry_t;

static bool s_gateway;
static node_entry_t s_nodes[MAX_NODES];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_cmd_lock;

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
    (void)arg;
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        print_state();
        fflush(stdout);
        wake += pdMS_TO_TICKS(1000);
        TickType_t left = wake - xTaskGetTickCount();
        if ((int32_t)left > 0) {
            vTaskDelay(left);
        } else {
            wake = xTaskGetTickCount();
        }
    }
}

static void help(void)
{
    printf("commands:\n"
           "  calib start [s]             start a round-robin session (default 20 s/phase)\n"
           "  calib phase empty|still|walk  run one phase for every target\n"
           "  calib finalize              compute and store every link\n"
           "  calib abort                 abort the session and restore roles\n"
           "  calib status                print the current session\n"
           "  status                      print mesh role and room state\n"
           "  gw on|off                   make this node the gateway (reboots)\n");
}

static int parse_secs(const char *s)
{
    if (s == NULL) {
        return CONFIG_CAL_DEFAULT_S;
    }
    int v = atoi(s);
    return v < 4 ? -1 : (v > 600 ? 600 : v);
}

static void handle_line(char *line)
{
    char *argv[4] = {0};
    int argc = 0;
    char *save = NULL;
    for (char *tok = strtok_r(line, " \t", &save); tok && argc < 4; tok = strtok_r(NULL, " \t", &save)) {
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
        calib_status();
        return;
    }
    if (strcmp(argv[0], "help") == 0) {
        help();
        return;
    }

    if (strcmp(argv[0], "calib") == 0 && argc >= 2) {
        static const char *phases[] = {"empty", "still", "walk"};
        if (strcmp(argv[1], "start") == 0) {
            int s = parse_secs(argc >= 3 ? argv[2] : NULL);
            if (s < 4) {
                printf("duration must be at least 4 s\n");
                return;
            }
            calib_cmd_start((uint32_t)s);
            return;
        }
        if (strcmp(argv[1], "phase") == 0 && argc >= 3) {
            for (int p = 0; p < DSP_PHASE_COUNT; p++) {
                if (strcmp(argv[2], phases[p]) == 0) {
                    calib_cmd_phase((uint8_t)p);
                    return;
                }
            }
            printf("phase must be empty, still or walk\n");
            return;
        }
        /* Keep the short form too: 'calib empty' == 'calib phase empty'. */
        for (int p = 0; p < DSP_PHASE_COUNT; p++) {
            if (strcmp(argv[1], phases[p]) == 0) {
                calib_cmd_phase((uint8_t)p);
                return;
            }
        }
        if (strcmp(argv[1], "finalize") == 0) {
            calib_cmd_finalize();
            return;
        }
        if (strcmp(argv[1], "abort") == 0) {
            calib_cmd_abort();
            return;
        }
        if (strcmp(argv[1], "status") == 0) {
            calib_status();
            return;
        }
    }
    printf("unknown command, try 'help'\n");
}

void gateway_exec_line(const char *line)
{
    char buf[CMD_LINE_MAX];
    strlcpy(buf, line, sizeof(buf));
    xSemaphoreTake(s_cmd_lock, portMAX_DELAY);
    handle_line(buf);
    fflush(stdout);
    xSemaphoreGive(s_cmd_lock);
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
                gateway_exec_line(line);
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
    return mesh_register_handler(MSG_RESULT, on_result);
}

esp_err_t gateway_start(void)
{
    esp_err_t err = uart_driver_install(UART_NUM, 512, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        return err;
    }
    uart_vfs_dev_use_driver(UART_NUM);

    s_cmd_lock = xSemaphoreCreateMutex();
    if (s_cmd_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(console_task, "console", 4096, NULL, 3, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (s_gateway && xTaskCreate(output_task, "gw_out", 4096, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "console ready%s, type 'help'", s_gateway ? " (gateway)" : "");
    return ESP_OK;
}
