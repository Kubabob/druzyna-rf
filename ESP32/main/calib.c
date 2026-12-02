#include "calib.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "csi_dsp.h"
#include "csi_node.h"
#include "mesh_discovery.h"
#include "sounder.h"

static const char *TAG = "calib";

#define CAL_CMD_QUEUE_LEN    8
#define CAL_REPORT_QUEUE_LEN 64
#define CAL_MAX_TARGETS      DSP_CAL_MAX_LINKS
#define CAL_SETTLE_MS        300
#define CAL_REPORT_MS        1200

typedef enum {
    CAL_CMD_START = 1,
    CAL_CMD_PHASE,
    CAL_CMD_FINALIZE,
    CAL_CMD_ABORT,
} cal_cmd_kind_t;

typedef struct {
    cal_cmd_kind_t kind;
    uint32_t duration_s;
    uint8_t phase;
} cal_cmd_t;

static QueueHandle_t s_cmd_q;
static QueueHandle_t s_report_q;

static bool     s_active;
static volatile bool s_abort;
static uint32_t s_session;
static uint8_t  s_targets[CAL_MAX_TARGETS][6];
static int      s_n_targets;
static uint32_t s_duration_s = 20;
static uint16_t s_slot;
static uint8_t  s_phase;
static uint8_t  s_own[6];

static bool still_coordinator(void);

static const char *status_name(uint8_t st)
{
    switch (st) {
    case DSP_OK:                return "ok";
    case DSP_ERR_NO_FRAMES:     return "no_frames";
    case DSP_ERR_NO_EMPTY:      return "no_empty";
    case DSP_ERR_FEW_WINDOWS:   return "few_windows";
    case DSP_ERR_MISSING_PHASE: return "missing_phase";
    case DSP_ERR_BUSY:          return "busy";
    case DSP_ERR_UNCALIBRATED:  return "uncalibrated";
    case DSP_ERR_ABORTED:       return "aborted";
    default:                    return "?";
    }
}

static const char *event_name(uint8_t ev)
{
    switch (ev) {
    case CAL_EV_SLOT_DONE:   return "slot_done";
    case CAL_EV_LINK:        return "link";
    case CAL_EV_PROBE_START: return "probe_start";
    case CAL_EV_PROBE_STOP:  return "probe_stop";
    case CAL_EV_ERROR:       return "error";
    case CAL_EV_PHASE:       return "phase";
    case CAL_EV_FINISH:      return "finish";
    case CAL_EV_RECAL:       return "recal";
    case CAL_EV_CLEAR:       return "clear";
    case CAL_EV_START:       return "start";
    default:                 return "?";
    }
}

static const char *phase_name(uint8_t phase)
{
    if (phase <= DSP_PHASE_WALK) {
        return dsp_phase_name((dsp_phase_t)phase);
    }
    return "-";
}

static void print_report(const msg_cal_report_t *r)
{
    /* Built first and printed with one call, so no other output lands mid-line. */
    char extra[200] = "";
    if (r->event == CAL_EV_LINK && r->status == DSP_OK) {
        snprintf(extra, sizeof(extra),
                 ",\"n_active\":%u,\"p_thr\":%.5f,\"p_lo\":%.5f,\"p_hi\":%.5f,"
                 "\"m_feat\":\"%s\",\"m_thr\":%.5f,\"m_auc\":%.3f,\"m_use\":%u",
                 r->n_active, r->p_thr, r->p_lo, r->p_hi, dsp_feat_name((dsp_feat_id_t)r->m_feat),
                 r->m_thr, r->m_auc, r->m_use);
    }
    printf("#J:{\"t\":%lld,\"ev\":\"cal\",\"session\":%lu,\"slot\":%u,\"event\":\"%s\","
           "\"phase\":\"%s\",\"rx\":\"" MACSTR "\",\"tx\":\"" MACSTR "\",\"status\":\"%s\","
           "\"windows\":%u%s}\n",
           (long long)esp_timer_get_time() / 1000, (unsigned long)r->session, r->slot_id,
           event_name(r->event), phase_name(r->phase), MAC2STR(r->rx_mac), MAC2STR(r->tx_mac),
           status_name(r->status), r->n_windows, extra);
    fflush(stdout);
}

static void report_enqueue(const msg_cal_report_t *r)
{
    print_report(r);
    if (s_report_q != NULL) {
        xQueueSend(s_report_q, r, 0);
    }
}

void calib_on_local_report(const msg_cal_report_t *r)
{
    report_enqueue(r);
}

static void on_report(const uint8_t src[6], const uint8_t *data, int len, int8_t rssi)
{
    if (len != sizeof(msg_cal_report_t)) {
        return;
    }
    msg_cal_report_t r;
    memcpy(&r, data, sizeof(r));
    report_enqueue(&r);
}

static void sleep_ms(uint32_t ms)
{
    while (ms > 0 && !s_abort) {
        uint32_t step = ms > 100 ? 100 : ms;
        vTaskDelay(pdMS_TO_TICKS(step));
        ms -= step;
    }
}

static int target_index(const uint8_t mac[6])
{
    for (int i = 0; i < s_n_targets; i++) {
        if (memcmp(s_targets[i], mac, 6) == 0) {
            return i;
        }
    }
    return -1;
}

static void send_ctrl(uint8_t cmd, uint8_t phase, const uint8_t target[6], uint16_t slot)
{
    msg_cal_ctrl_t m = {
        .hdr = {.type = MSG_CAL_CTRL, .version = PROTO_VERSION},
        .cmd = cmd,
        .phase = phase,
        .duration_s = (uint16_t)s_duration_s,
        .slot_id = slot,
        .session = s_session,
    };
    memcpy(m.initiator, s_own, 6);
    memcpy(m.target, target, 6);
    /* Apply locally first: for PROBE_START this pauses the coordinator before
     * the target can start transmitting. ESP-NOW does not loop broadcasts. */
    esp_err_t err = mesh_send(s_own, &m, sizeof(m));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "cal ctrl %u local apply failed: %s", cmd, esp_err_to_name(err));
    }
    for (int i = 0; i < 3; i++) {
        err = mesh_send(NULL, &m, sizeof(m));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "cal ctrl %u broadcast failed: %s", cmd, esp_err_to_name(err));
        }
    }
}

static int wait_reports(uint8_t event, uint16_t slot, const uint8_t target[6], uint32_t timeout_ms)
{
    const int expected = s_n_targets - 1;
    int got = 0;
    uint32_t seen = 0;
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);

    while (got < expected && !s_abort) {
        TickType_t left = deadline - xTaskGetTickCount();
        if ((int32_t)left <= 0) {
            break;
        }
        msg_cal_report_t r;
        if (xQueueReceive(s_report_q, &r, left) != pdTRUE) {
            break;
        }
        if (r.session != s_session || r.event != event) {
            continue;
        }
        if (memcmp(r.tx_mac, target, 6) != 0) {
            continue;
        }
        if (event == CAL_EV_SLOT_DONE && r.slot_id != slot) {
            continue;
        }
        int idx = target_index(r.rx_mac);
        if (idx < 0 || memcmp(r.rx_mac, target, 6) == 0) {
            continue;
        }
        uint32_t bit = 1u << idx;
        if (seen & bit) {
            continue;
        }
        seen |= bit;
        got++;
    }
    return got;
}

static int wait_probe(const uint8_t target[6], uint32_t timeout_ms)
{
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (!s_abort) {
        TickType_t left = deadline - xTaskGetTickCount();
        if ((int32_t)left <= 0) {
            return 0;
        }
        msg_cal_report_t r;
        if (xQueueReceive(s_report_q, &r, left) != pdTRUE) {
            return 0;
        }
        if (r.session == s_session && r.event == CAL_EV_PROBE_START &&
            memcmp(r.rx_mac, target, 6) == 0) {
            return 1;
        }
    }
    return 0;
}

static bool run_target_phase(int idx)
{
    if (!still_coordinator()) {
        s_abort = true;
        return false;
    }
    const uint8_t *target = s_targets[idx];
    const bool is_self = memcmp(target, s_own, 6) == 0;
    uint16_t slot = ++s_slot;
    int got;

    if (is_self) {
        sounder_set_active(true);
        sleep_ms(CAL_SETTLE_MS);
    } else {
        int acked = 0;
        for (int attempt = 0; attempt < 3 && !acked && !s_abort; attempt++) {
            send_ctrl(CAL_PROBE_START, 0xFF, target, slot);
            acked = wait_probe(target, 1200);
        }
        if (!acked) {
            ESP_LOGW(TAG, "probe start " MACSTR " not acknowledged", MAC2STR(target));
            return false;
        }
        sleep_ms(CAL_SETTLE_MS);
    }

    send_ctrl(CAL_SLOT, s_phase, target, slot);

    if (is_self) {
        /* The coordinator is sounding during this slot. Stop at the end so
         * the other receivers' reports are heard. */
        sleep_ms(s_duration_s * 1000);
        sounder_set_active(false);
        sleep_ms(CAL_REPORT_MS);
        got = wait_reports(CAL_EV_SLOT_DONE, slot, target, CAL_REPORT_MS);
    } else {
        sleep_ms(s_duration_s * 1000 + CAL_REPORT_MS);
        got = wait_reports(CAL_EV_SLOT_DONE, slot, target, CAL_REPORT_MS);
        send_ctrl(CAL_PROBE_STOP, 0xFF, target, slot);
        sleep_ms(CAL_SETTLE_MS);
    }

    ESP_LOGI(TAG, "phase %s target " MACSTR ": %d/%d reports", phase_name(s_phase),
             MAC2STR(target), got, s_n_targets - 1);
    return got == s_n_targets - 1;
}

static void run_phase(uint8_t phase)
{
    s_phase = phase;
    int ok = 0;
    printf("#J:{\"t\":%lld,\"ev\":\"cal\",\"session\":%lu,\"event\":\"phase_start\",\"phase\":\"%s\"}\n",
           (long long)esp_timer_get_time() / 1000, (unsigned long)s_session, phase_name(phase));
    fflush(stdout);
    for (int i = 0; i < s_n_targets && !s_abort; i++) {
        if (run_target_phase(i)) {
            ok++;
        }
    }
    if (s_abort) {
        send_ctrl(CAL_SESSION_ABORT, 0xFF, s_own, 0);
        s_active = false;
        printf("#J:{\"t\":%lld,\"ev\":\"cal\",\"session\":%lu,\"event\":\"aborted\"}\n",
               (long long)esp_timer_get_time() / 1000, (unsigned long)s_session);
        fflush(stdout);
        return;
    }
    printf("#J:{\"t\":%lld,\"ev\":\"cal\",\"session\":%lu,\"event\":\"phase_done\",\"phase\":\"%s\","
           "\"ok\":%d,\"targets\":%d}\n",
           (long long)esp_timer_get_time() / 1000, (unsigned long)s_session, phase_name(phase), ok,
           s_n_targets);
    fflush(stdout);
}

static void run_finalize(void)
{
    int ok = 0;
    for (int i = 0; i < s_n_targets && !s_abort; i++) {
        uint16_t slot = ++s_slot;
        send_ctrl(CAL_FINALIZE, 0xFF, s_targets[i], slot);
        int got = wait_reports(CAL_EV_LINK, 0, s_targets[i], CAL_REPORT_MS);
        if (got == s_n_targets - 1) {
            ok++;
        } else {
            ESP_LOGW(TAG, "finalize " MACSTR ": %d/%d reports", MAC2STR(s_targets[i]), got,
                     s_n_targets - 1);
        }
    }
    if (s_abort) {
        send_ctrl(CAL_SESSION_ABORT, 0xFF, s_own, 0);
        s_active = false;
        return;
    }
    send_ctrl(CAL_SESSION_DONE, 0xFF, s_own, 0);
    printf("#J:{\"t\":%lld,\"ev\":\"cal\",\"session\":%lu,\"event\":\"done\",\"links\":%d,"
           "\"targets\":%d}\n",
           (long long)esp_timer_get_time() / 1000, (unsigned long)s_session, ok, s_n_targets);
    fflush(stdout);
    s_active = false;
}

static void calib_start(uint32_t duration_s)
{
    uint8_t coord[6];
    mesh_own_mac(s_own);
    if (!mesh_coordinator(coord)) {
        printf("calibration: only the coordinator can orchestrate (coordinator " MACSTR ")\n",
               MAC2STR(coord));
        fflush(stdout);
        return;
    }
    if (s_active) {
        printf("calibration already active\n");
        fflush(stdout);
        return;
    }

    s_duration_s = duration_s < 4 ? 20 : duration_s;
    s_session = esp_random();
    if (s_session == 0) {
        s_session = 1;
    }
    s_slot = 0;
    s_abort = false;
    memcpy(s_targets[0], s_own, 6);
    s_n_targets = 1 + mesh_peer_snapshot(&s_targets[1], CAL_MAX_TARGETS - 1);
    if (s_n_targets < 2) {
        printf("calibration: no peers; nothing to calibrate against\n");
        fflush(stdout);
        return;
    }
    s_active = true;
    send_ctrl(CAL_SESSION_START, 0xFF, s_own, 0);

    printf("#J:{\"t\":%lld,\"ev\":\"cal\",\"session\":%lu,\"event\":\"start\",\"targets\":%d,"
           "\"duration\":%lu}\n",
           (long long)esp_timer_get_time() / 1000, (unsigned long)s_session, s_n_targets,
           (unsigned long)s_duration_s);
    printf("calibration: %d target(s). Leave the room, then run 'calib phase empty'\n", s_n_targets);
    fflush(stdout);
}

static bool still_coordinator(void)
{
    uint8_t coord[6];
    return mesh_coordinator(coord);
}

static void calib_task(void *arg)
{
    (void)arg;
    cal_cmd_t cmd;
    for (;;) {
        if (xQueueReceive(s_cmd_q, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (s_active && !still_coordinator()) {
            printf("calibration: coordinator changed, session aborted\n");
            fflush(stdout);
            s_active = false;
            s_abort = true;
        }
        switch (cmd.kind) {
        case CAL_CMD_START:
            calib_start(cmd.duration_s);
            break;
        case CAL_CMD_PHASE:
            if (!s_active) {
                printf("calibration: run 'calib start' first\n");
                fflush(stdout);
                break;
            }
            s_abort = false;
            run_phase(cmd.phase);
            break;
        case CAL_CMD_FINALIZE:
            if (!s_active) {
                printf("calibration: no active session\n");
                fflush(stdout);
                break;
            }
            s_abort = false;
            run_finalize();
            break;
        case CAL_CMD_ABORT:
            s_abort = true;
            send_ctrl(CAL_SESSION_ABORT, 0xFF, s_own, 0);
            s_active = false;
            printf("#J:{\"t\":%lld,\"ev\":\"cal\",\"session\":%lu,\"event\":\"aborted\"}\n",
                   (long long)esp_timer_get_time() / 1000, (unsigned long)s_session);
            fflush(stdout);
            break;
        }
    }
}

static void cmd_send(cal_cmd_kind_t kind, uint32_t duration_s, uint8_t phase)
{
    cal_cmd_t cmd = {.kind = kind, .duration_s = duration_s, .phase = phase};
    if (xQueueSend(s_cmd_q, &cmd, 0) != pdTRUE) {
        printf("calibration command queue full\n");
        fflush(stdout);
    }
}

void calib_cmd_start(uint32_t duration_s)
{
    cmd_send(CAL_CMD_START, duration_s, 0);
}

void calib_cmd_phase(uint8_t phase)
{
    if (phase > DSP_PHASE_WALK) {
        printf("calibration: phase must be empty, still or walk\n");
        fflush(stdout);
        return;
    }
    cmd_send(CAL_CMD_PHASE, 0, phase);
}

void calib_cmd_finalize(void)
{
    cmd_send(CAL_CMD_FINALIZE, 0, 0);
}

void calib_cmd_abort(void)
{
    s_abort = true;
    cmd_send(CAL_CMD_ABORT, 0, 0);
}

void calib_status(void)
{
    printf("calibration: %s session=%lu targets=%d duration=%lu phase=%s slot=%u\n",
           s_active ? "active" : "idle", (unsigned long)s_session, s_n_targets,
           (unsigned long)s_duration_s, phase_name(s_phase), s_slot);
    for (int i = 0; i < s_n_targets; i++) {
        printf("  target[%d] " MACSTR "%s\n", i, MAC2STR(s_targets[i]),
               i == 0 ? " (self)" : "");
    }
    csi_node_cal_status();
    fflush(stdout);
}

esp_err_t calib_init(void)
{
    s_cmd_q = xQueueCreate(CAL_CMD_QUEUE_LEN, sizeof(cal_cmd_t));
    s_report_q = xQueueCreate(CAL_REPORT_QUEUE_LEN, sizeof(msg_cal_report_t));
    if (s_cmd_q == NULL || s_report_q == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = mesh_register_handler(MSG_CAL_REPORT, on_report);
    if (err != ESP_OK) {
        return err;
    }
    if (xTaskCreate(calib_task, "calib", 4096, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
