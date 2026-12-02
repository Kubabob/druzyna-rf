#include "csi_node.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "calib.h"
#include "csi_dsp.h"
#include "csi_frame.h"
#include "mesh_discovery.h"
#include "sounder.h"
#include "store.h"

static const char *TAG = "csi_node";

#define CMD_QUEUE_LEN 16
#define POLL_LAG_US   20000
#define PHASE_RECAL   0xFF

typedef struct {
    csi_frame_hdr_t hdr;
    int8_t iq[CSI_MAX_IQ_LEN];
} csi_slot_t;

typedef enum {
    CMD_ROLE,
    CMD_CTRL,
    CMD_CAL,
} cmd_kind_t;

typedef struct {
    cmd_kind_t kind;
    bool is_coord;
    uint8_t mac[6];
    msg_ctrl_t ctrl;
    msg_cal_ctrl_t cal;
} node_cmd_t;

static QueueHandle_t s_frames;
static QueueHandle_t s_cmds;

/* Shared with the Wi-Fi task (CSI callback). */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_capture;
static uint8_t s_filter[6];
static uint8_t s_own[6];
static volatile uint32_t s_seq;
static volatile uint32_t s_seen;
static volatile uint32_t s_dropped;

/* Owned by the DSP task. */
static dsp_t s_dsp;
static dsp_block_t *s_blocks[2];
static bool s_is_coord = true;
static uint8_t s_tx[6];
static int64_t s_holdoff_until;
static bool s_nonce_valid;
static uint32_t s_last_nonce;
static uint32_t s_result_seq;
static int32_t s_rssi_sum;
static uint32_t s_rssi_n;
static dsp_state_t s_last_state = DSP_STATE_UNCALIBRATED;

/* Round-robin calibration state. */
static dsp_cal_link_t s_links[DSP_CAL_MAX_LINKS];
static bool s_cal_session_active;
static bool s_cal_active;
static uint32_t s_cal_session;
static uint16_t s_cal_slot;
static uint16_t s_cal_last_slot = 0xFFFF;
static dsp_phase_t s_cal_phase;
static uint8_t s_cal_target[6];
static uint8_t s_calib_tx[6];
static bool s_probe_sounding;

static dsp_cal_link_t *cal_link_get(const uint8_t mac[6], bool create)
{
    dsp_cal_link_t *free_slot = NULL;
    for (int i = 0; i < DSP_CAL_MAX_LINKS; i++) {
        if (s_links[i].used && memcmp(s_links[i].tx_mac, mac, 6) == 0) {
            return &s_links[i];
        }
        if (!s_links[i].used && free_slot == NULL) {
            free_slot = &s_links[i];
        }
    }
    if (!create || free_slot == NULL) {
        return NULL;
    }
    dsp_cal_link_clear(free_slot);
    free_slot->used = true;
    memcpy(free_slot->tx_mac, mac, 6);
    return free_slot;
}

static void cal_links_clear(void)
{
    for (int i = 0; i < DSP_CAL_MAX_LINKS; i++) {
        dsp_cal_link_clear(&s_links[i]);
    }
}

static void set_capture(bool on, const uint8_t *filter);
static void cal_send_report(uint8_t event, uint8_t phase, uint8_t status, uint16_t n_windows,
                            const dsp_calib_t *c);
static void cal_stop_local(bool clear_links);

static void csi_cb(void *ctx, wifi_csi_info_t *info)
{
    if (!s_capture || info == NULL || info->buf == NULL || info->len == 0) {
        return;
    }
    uint8_t filter[6];
    portENTER_CRITICAL(&s_mux);
    memcpy(filter, s_filter, 6);
    portEXIT_CRITICAL(&s_mux);
    if (memcmp(info->mac, filter, 6) != 0) {
        return;
    }
    const wifi_pkt_rx_ctrl_t *rc = &info->rx_ctrl;
    if (rc->sig_mode == 0) {
        /* Legacy (non-HT) frames carry no HT-LTF and a different CSI length. */
        return;
    }
    s_seen++;

    csi_slot_t slot;
    uint16_t len = info->len > CSI_MAX_IQ_LEN ? CSI_MAX_IQ_LEN : info->len;
    slot.hdr.magic = CSI_FRAME_MAGIC;
    slot.hdr.version = CSI_FRAME_VERSION;
    slot.hdr.flags = info->first_word_invalid ? CSI_FLAG_FIRST_WORD_INVALID : 0;
    slot.hdr.seq = s_seq++;
    slot.hdr.ts_us = (uint64_t)esp_timer_get_time();
    memcpy(slot.hdr.rx_mac, s_own, 6);
    memcpy(slot.hdr.tx_mac, info->mac, 6);
    slot.hdr.rssi = (int8_t)rc->rssi;
    slot.hdr.noise_floor = (int8_t)rc->noise_floor;
    slot.hdr.channel = rc->channel;
    slot.hdr.sig_mode = rc->sig_mode;
    slot.hdr.mcs = rc->mcs;
    slot.hdr.cwb = rc->cwb;
    slot.hdr.iq_len = len;
    memcpy(slot.iq, info->buf, len);

    if (xQueueSend(s_frames, &slot, 0) != pdTRUE) {
        s_dropped++;
    }
}

static void promisc_cb(void *buf, wifi_promiscuous_pkt_type_t type)
{
}

#if CONFIG_CSI_RAW_DUMP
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

static void raw_dump(const csi_slot_t *slot)
{
    static char line[sizeof(CSI_LINE_PREFIX) + ((sizeof(csi_slot_t) + 2) / 3) * 4 + 2];
    const size_t prefix_len = strlen(CSI_LINE_PREFIX);
    size_t n = sizeof(csi_frame_hdr_t) + slot->hdr.iq_len;
    size_t o = prefix_len;
    memcpy(line, CSI_LINE_PREFIX, prefix_len);
    o += b64_encode((const uint8_t *)slot, n, &line[o]);
    line[o++] = '\n';
    fwrite(line, 1, o, stdout);
    fflush(stdout);
}
#endif

static void send_to_gateway(const void *msg, int len)
{
    uint8_t gw[6];
    if (!mesh_gateway(gw)) {
        return;
    }
    esp_err_t err = mesh_send(gw, msg, len);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "send to gateway failed: %s", esp_err_to_name(err));
    }
}

static void cal_send_report(uint8_t event, uint8_t phase, uint8_t status, uint16_t n_windows,
                            const dsp_calib_t *c)
{
    msg_cal_report_t r = {
        .hdr = {.type = MSG_CAL_REPORT, .version = PROTO_VERSION},
        .session = s_cal_session,
        .slot_id = s_cal_slot,
        .event = event,
        .phase = phase,
        .status = status,
        .n_windows = n_windows,
    };
    memcpy(r.rx_mac, s_own, 6);
    memcpy(r.tx_mac, s_calib_tx, 6);
    if (c != NULL) {
        r.n_active = c->n_active;
        r.p_thr = c->p_thr;
        r.p_lo = c->p_lo;
        r.p_hi = c->p_hi;
        r.m_feat = c->m_feat;
        r.m_use = c->m_use;
        r.m_thr = c->m_thr;
        r.m_auc = c->m_auc;
    }
    esp_err_t err = mesh_send(NULL, &r, sizeof(r));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "calibration report broadcast failed: %s", esp_err_to_name(err));
    }
    calib_on_local_report(&r);
}

/* Legacy single-link path is no longer driven from the console, but keep the
 * helper so the old control handler still compiles. */
static void report(uint8_t event, uint8_t phase, uint8_t status, uint16_t n_windows,
                   const dsp_calib_t *c)
{
    memcpy(s_calib_tx, s_tx, 6);
    s_cal_session = s_last_nonce;
    s_cal_slot = 0;
    cal_send_report(event, phase, status, n_windows, c);
}

static void on_dsp_event(void *ctx, const dsp_event_t *ev)
{
    (void)ctx;
    if (s_is_coord && !s_cal_active) {
        return;
    }
    switch (ev->kind) {
    case DSP_EV_TICK: {
        if (s_cal_active || s_cal_session_active) {
            break;
        }
        msg_result_t r = {
            .hdr = {.type = MSG_RESULT, .version = PROTO_VERSION},
            .seq = s_result_seq++,
            .state = (uint8_t)ev->state,
            .flags = (s_dsp.calibrated ? RESULT_FLAG_CALIBRATED : 0) |
                     (s_dsp.calibrated && s_dsp.calib.m_use ? RESULT_FLAG_MOTION_USE : 0),
            .pr_q8 = proto_q8(ev->pr),
            .mr_q8 = proto_q8(ev->mr),
            .n_frames = ev->n_frames,
            .rssi = s_rssi_n ? (int8_t)(s_rssi_sum / (int32_t)s_rssi_n) : 0,
        };
        memcpy(r.tx_mac, s_tx, 6);
        s_rssi_sum = 0;
        s_rssi_n = 0;
        send_to_gateway(&r, sizeof(r));
        if (ev->state != s_last_state) {
            ESP_LOGI(TAG, "state %s -> %s (pr=%.2f mr=%.2f n=%u)", dsp_state_name(s_last_state),
                     dsp_state_name(ev->state), ev->pr, ev->mr, ev->n_frames);
            s_last_state = ev->state;
        }
        break;
    }
    case DSP_EV_PHASE_DONE:
        if (s_cal_active) {
            dsp_cal_link_t *l = cal_link_get(s_cal_target, true);
            if (l != NULL) {
                dsp_cal_export(&s_dsp, l);
            }
            s_cal_active = false;
            ESP_LOGI(TAG, "cal slot %s " MACSTR " done: status=%d windows=%u", dsp_phase_name(s_cal_phase),
                     MAC2STR(s_cal_target), ev->status, ev->n_windows);
            cal_send_report(CAL_EV_SLOT_DONE, (uint8_t)s_cal_phase, ev->status, ev->n_windows,
                            l != NULL ? &l->work : NULL);
        } else {
            ESP_LOGI(TAG, "calibration phase %s done: status=%d windows=%u", dsp_phase_name(ev->phase),
                     ev->status, ev->n_windows);
            report(CAL_EV_PHASE, ev->phase, ev->status, ev->n_windows, NULL);
        }
        break;
    case DSP_EV_RECAL_DONE:
        ESP_LOGI(TAG, "recalibration done: status=%d", ev->status);
        if (ev->status == DSP_OK) {
            esp_err_t err = store_calib_save(s_tx, &s_dsp.calib);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "saving calibration failed: %s", esp_err_to_name(err));
            }
        }
        report(CAL_EV_RECAL, PHASE_RECAL, ev->status, 0, ev->status == DSP_OK ? &s_dsp.calib : NULL);
        break;
    }
}

static void set_capture(bool on, const uint8_t *filter)
{
    portENTER_CRITICAL(&s_mux);
    if (filter != NULL) {
        memcpy(s_filter, filter, 6);
    }
    s_capture = on;
    portEXIT_CRITICAL(&s_mux);
}

static void cal_stop_local(bool clear_links)
{
    s_cal_active = false;
    s_cal_session_active = false;
    if (s_probe_sounding) {
        sounder_probe_stop();
        s_probe_sounding = false;
    }
    if (s_is_coord) {
        set_capture(false, NULL);
        sounder_set_active(true);
        dsp_reset(&s_dsp, NULL);
    } else {
        sounder_set_active(false);
        dsp_calib_t cal;
        bool have = store_calib_load(s_tx, &cal);
        dsp_reset(&s_dsp, have ? &cal : NULL);
        s_holdoff_until = esp_timer_get_time() + (int64_t)CONFIG_ROLE_HOLDOFF_MS * 1000;
        set_capture(true, s_tx);
    }
    if (clear_links) {
        cal_links_clear();
    }
}

static void cal_start_slot(const msg_cal_ctrl_t *m)
{
    if (memcmp(m->target, s_own, 6) == 0) {
        /* This node is the sounder for the slot. */
        return;
    }
    if (m->slot_id == s_cal_last_slot) {
        return;
    }
    if (s_cal_active) {
        /* A previous slot did not close cleanly; drop it. */
        s_cal_active = false;
    }
    s_cal_last_slot = m->slot_id;
    s_cal_session = m->session;
    s_cal_slot = m->slot_id;
    s_cal_phase = (dsp_phase_t)m->phase;
    memcpy(s_cal_target, m->target, 6);
    memcpy(s_calib_tx, m->target, 6);

    if (m->phase >= DSP_PHASE_COUNT) {
        cal_send_report(CAL_EV_ERROR, m->phase, DSP_ERR_FEW_WINDOWS, 0, NULL);
        return;
    }

    dsp_cal_link_t *l = cal_link_get(m->target, true);
    if (l == NULL) {
        cal_send_report(CAL_EV_ERROR, m->phase, DSP_ERR_NO_FRAMES, 0, NULL);
        return;
    }

    if (s_cal_phase == DSP_PHASE_EMPTY) {
        /* A new empty phase replaces any previous data for this link. */
        dsp_cal_link_clear(l);
        l->used = true;
        memcpy(l->tx_mac, m->target, 6);
        dsp_reset(&s_dsp, NULL);
    } else {
        dsp_cal_import(&s_dsp, l);
    }

    dsp_status_t st = dsp_start_phase(&s_dsp, s_cal_phase, esp_timer_get_time(), m->duration_s);
    if (st != DSP_OK) {
        ESP_LOGW(TAG, "cal slot %s " MACSTR " start failed: %d", dsp_phase_name(s_cal_phase),
                 MAC2STR(s_cal_target), st);
        cal_send_report(CAL_EV_ERROR, m->phase, st, 0, NULL);
        return;
    }

    s_cal_active = true;
    set_capture(true, s_cal_target);
    if (s_is_coord) {
        sounder_set_active(false);
    }
    ESP_LOGI(TAG, "cal slot %s " MACSTR " started for %u s", dsp_phase_name(s_cal_phase),
             MAC2STR(s_cal_target), m->duration_s);
}

static void cal_finalize(const msg_cal_ctrl_t *m)
{
    if (memcmp(m->target, s_own, 6) == 0) {
        return;
    }
    dsp_cal_link_t *l = cal_link_get(m->target, false);
    if (l == NULL) {
        cal_send_report(CAL_EV_ERROR, 0xFF, DSP_ERR_MISSING_PHASE, 0, NULL);
        return;
    }

    s_cal_session = m->session;
    s_cal_slot = 0;
    memcpy(s_calib_tx, m->target, 6);

    uint16_t n_windows = 0;
    for (int p = 0; p < DSP_PHASE_COUNT; p++) {
        n_windows += l->cal_n[p];
    }
    if (l->finalized) {
        /* A retransmitted finalize gets the stored result again. */
        cal_send_report(CAL_EV_LINK, 0xFF, DSP_OK, n_windows, &l->work);
        return;
    }
    dsp_cal_import(&s_dsp, l);

    dsp_calib_t c;
    dsp_status_t st = dsp_compute_calib(&s_dsp, &c);
    if (st == DSP_OK) {
        esp_err_t err = store_calib_save(m->target, &c);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "saving calibration failed: %s", esp_err_to_name(err));
            st = DSP_ERR_NO_FRAMES;
        } else {
            l->work = c;
            l->finalized = true;
            ESP_LOGI(TAG, "calibrated " MACSTR ": presence thr %.4f, motion %s thr %.4f auc %.2f use=%u",
                     MAC2STR(m->target), c.p_thr, dsp_feat_name(c.m_feat), c.m_thr, c.m_auc, c.m_use);
        }
    }
    cal_send_report(CAL_EV_LINK, 0xFF, st, n_windows, st == DSP_OK ? &c : NULL);
}

static void handle_cal_ctrl(const msg_cal_ctrl_t *m)
{
    if (m->cmd == CAL_SESSION_START) {
        if (s_cal_session_active && m->session == s_cal_session) {
            return;
        }
        cal_stop_local(true);
        s_cal_session = m->session;
        s_cal_session_active = true;
        s_cal_active = false;
        s_cal_last_slot = 0xFFFF;
        cal_links_clear();
        ESP_LOGI(TAG, "calibration session %lu started", (unsigned long)m->session);
        return;
    }
    if (!s_cal_session_active) {
        /* A node that missed the session-start broadcast can still join. */
        s_cal_session = m->session;
        s_cal_session_active = true;
        s_cal_last_slot = 0xFFFF;
        cal_links_clear();
    } else if (m->session != s_cal_session) {
        return;
    }

    switch (m->cmd) {
    case CAL_PROBE_START:
        if (memcmp(m->target, s_own, 6) == 0) {
            if (!s_probe_sounding) {
                s_probe_sounding = true;
                sounder_probe_start(m->duration_s);
                set_capture(false, NULL);
            }
            memcpy(s_calib_tx, s_own, 6);
            s_cal_slot = m->slot_id;
            /* Also resend on duplicates: the first broadcast may have been
             * sent while the radio was busy switching to transmit. */
            cal_send_report(CAL_EV_PROBE_START, 0xFF, DSP_OK, 0, NULL);
        } else {
            if (s_probe_sounding) {
                s_probe_sounding = false;
                sounder_probe_stop();
            }
            if (s_is_coord) {
                sounder_set_active(false);
            }
            set_capture(true, m->target);
        }
        break;
    case CAL_SLOT:
        if (memcmp(m->target, s_own, 6) != 0 && s_probe_sounding) {
            s_probe_sounding = false;
            sounder_probe_stop();
        }
        cal_start_slot(m);
        break;
    case CAL_PROBE_STOP:
        if (memcmp(m->target, s_own, 6) == 0) {
            if (!s_probe_sounding) {
                break;
            }
            s_probe_sounding = false;
            sounder_probe_stop();
            set_capture(false, NULL);
            memcpy(s_calib_tx, s_own, 6);
            cal_send_report(CAL_EV_PROBE_STOP, 0xFF, DSP_OK, 0, NULL);
        } else if (!s_is_coord) {
            set_capture(true, s_tx);
        }
        break;
    case CAL_FINALIZE:
        cal_finalize(m);
        break;
    case CAL_SESSION_ABORT:
        if (!s_cal_session_active && !s_cal_active && !s_probe_sounding) {
            break;
        }
        ESP_LOGW(TAG, "calibration session aborted");
        cal_stop_local(true);
        break;
    case CAL_SESSION_DONE:
        if (!s_cal_session_active && !s_cal_active && !s_probe_sounding) {
            break;
        }
        ESP_LOGI(TAG, "calibration session finished");
        cal_stop_local(false);
        break;
    default:
        break;
    }
}

static void handle_role(const node_cmd_t *c)
{
    if (s_cal_session_active || s_cal_active || s_probe_sounding) {
        cal_stop_local(true);
    }
    s_is_coord = c->is_coord;
    memcpy(s_tx, c->mac, 6);
    s_last_state = DSP_STATE_UNCALIBRATED;
    if (s_is_coord) {
        set_capture(false, NULL);
        dsp_reset(&s_dsp, NULL);
        sounder_set_active(true);
        return;
    }
    sounder_set_active(false);
    dsp_calib_t cal;
    bool have = store_calib_load(c->mac, &cal);
    dsp_reset(&s_dsp, have ? &cal : NULL);
    s_holdoff_until = esp_timer_get_time() + (int64_t)CONFIG_ROLE_HOLDOFF_MS * 1000;
    set_capture(true, c->mac);
    if (have) {
        ESP_LOGI(TAG, "receiving from " MACSTR ", calibration loaded (%u subcarriers, presence thr %.4f, "
                 "motion %s thr %.4f%s)", MAC2STR(c->mac), cal.n_active, cal.p_thr,
                 dsp_feat_name(cal.m_feat), cal.m_thr, cal.m_use ? "" : " unused");
    } else {
        ESP_LOGW(TAG, "receiving from " MACSTR ", no calibration for this transmitter", MAC2STR(c->mac));
    }
}

static void handle_ctrl(const msg_ctrl_t *m)
{
    if (s_nonce_valid && m->nonce == s_last_nonce) {
        return;
    }
    s_nonce_valid = true;
    s_last_nonce = m->nonce;
    if (s_is_coord) {
        ESP_LOGI(TAG, "control command %u ignored: this node is the sounder", m->cmd);
        return;
    }

    int64_t now = esp_timer_get_time();
    dsp_status_t st;
    switch (m->cmd) {
    case CTRL_CAL_PHASE:
        st = dsp_start_phase(&s_dsp, (dsp_phase_t)m->phase, now, m->duration_s);
        ESP_LOGI(TAG, "calibration phase %s for %u s: status=%d", dsp_phase_name(m->phase), m->duration_s, st);
        report(CAL_EV_START, m->phase, st, 0, NULL);
        break;
    case CTRL_CAL_FINISH: {
        dsp_calib_t c;
        st = dsp_finish(&s_dsp, &c);
        if (st == DSP_OK) {
            esp_err_t err = store_calib_save(s_tx, &c);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "saving calibration failed: %s", esp_err_to_name(err));
            }
            ESP_LOGI(TAG, "calibrated: presence thr %.4f (empty p95 %.4f, occupied p5 %.4f), motion %s thr %.4f "
                     "auc %.2f use=%u", c.p_thr, c.p_lo, c.p_hi, dsp_feat_name(c.m_feat), c.m_thr, c.m_auc,
                     c.m_use);
        } else {
            ESP_LOGW(TAG, "calibration finish failed: status=%d", st);
        }
        report(CAL_EV_FINISH, 0, st, 0, st == DSP_OK ? &c : NULL);
        break;
    }
    case CTRL_CAL_ABORT:
        dsp_abort(&s_dsp);
        report(CAL_EV_PHASE, s_dsp.phase, DSP_ERR_ABORTED, 0, NULL);
        break;
    case CTRL_RECAL:
        st = dsp_start_recal(&s_dsp, now, m->duration_s);
        ESP_LOGI(TAG, "recalibration for %u s: status=%d", m->duration_s, st);
        report(CAL_EV_START, PHASE_RECAL, st, 0, NULL);
        break;
    case CTRL_CAL_CLEAR:
        store_calib_erase(s_tx);
        dsp_reset(&s_dsp, NULL);
        ESP_LOGI(TAG, "calibration for " MACSTR " erased", MAC2STR(s_tx));
        report(CAL_EV_CLEAR, 0, DSP_OK, 0, NULL);
        break;
    default:
        break;
    }
}

static void dsp_task(void *arg)
{
    static csi_slot_t slot;
    int64_t last_stats = esp_timer_get_time();
    uint32_t last_seen = 0;

    for (;;) {
        TickType_t wait = pdMS_TO_TICKS(50);
        while (xQueueReceive(s_frames, &slot, wait) == pdTRUE) {
            wait = 0;
#if CONFIG_CSI_RAW_DUMP
            raw_dump(&slot);
#endif
            if (s_cal_active) {
                if (memcmp(slot.hdr.tx_mac, s_cal_target, 6) == 0) {
                    dsp_push(&s_dsp, (int64_t)slot.hdr.ts_us, slot.iq, slot.hdr.iq_len);
                }
                continue;
            }
            if (s_is_coord || (int64_t)slot.hdr.ts_us < s_holdoff_until ||
                memcmp(slot.hdr.tx_mac, s_tx, 6) != 0) {
                continue;
            }
            s_rssi_sum += slot.hdr.rssi;
            s_rssi_n++;
            dsp_push(&s_dsp, (int64_t)slot.hdr.ts_us, slot.iq, slot.hdr.iq_len);
        }

        node_cmd_t c;
        while (xQueueReceive(s_cmds, &c, 0) == pdTRUE) {
            if (c.kind == CMD_ROLE) {
                handle_role(&c);
            } else if (c.kind == CMD_CAL) {
                handle_cal_ctrl(&c.cal);
            } else {
                handle_ctrl(&c.ctrl);
            }
        }

        int64_t now = esp_timer_get_time();
        if (!s_is_coord || s_cal_active) {
            dsp_poll(&s_dsp, now - POLL_LAG_US);
        }

        if (now - last_stats >= (int64_t)CONFIG_CSI_STATS_INTERVAL_S * 1000000) {
            uint32_t seen = s_seen;
            if (!s_is_coord) {
                ESP_LOGI(TAG, "csi=%.1f/s dropped=%lu over_cap=%lu mode=%d state=%s heap=%u",
                         (seen - last_seen) * 1e6f / (float)(now - last_stats), (unsigned long)s_dropped,
                         (unsigned long)s_dsp.over_cap, s_dsp.mode, dsp_state_name(s_last_state),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
            }
            last_seen = seen;
            last_stats = now;
        }
    }
}

static void on_role(bool is_coordinator, const uint8_t coord_mac[6])
{
    node_cmd_t c = {.kind = CMD_ROLE, .is_coord = is_coordinator};
    memcpy(c.mac, coord_mac, 6);
    if (xQueueSend(s_cmds, &c, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGE(TAG, "command queue full, role change lost");
    }
}

void csi_node_ctrl(const msg_ctrl_t *ctrl)
{
    node_cmd_t c = {.kind = CMD_CTRL, .ctrl = *ctrl};
    xQueueSend(s_cmds, &c, 0);
}

static void on_ctrl(const uint8_t src[6], const uint8_t *data, int len, int8_t rssi)
{
    if (len != sizeof(msg_ctrl_t)) {
        return;
    }
    msg_ctrl_t m;
    memcpy(&m, data, sizeof(m));
    csi_node_ctrl(&m);
}

static void on_cal_ctrl(const uint8_t src[6], const uint8_t *data, int len, int8_t rssi)
{
    if (len != sizeof(msg_cal_ctrl_t)) {
        return;
    }
    node_cmd_t c = {.kind = CMD_CAL};
    memcpy(&c.cal, data, sizeof(c.cal));
    if (xQueueSend(s_cmds, &c, 0) != pdTRUE) {
        ESP_LOGW(TAG, "calibration command queue full, dropping cmd %u", c.cal.cmd);
    }
}

esp_err_t csi_node_init(void)
{
    s_frames = xQueueCreate(CONFIG_CSI_RX_QUEUE_LEN, sizeof(csi_slot_t));
    s_cmds = xQueueCreate(CMD_QUEUE_LEN, sizeof(node_cmd_t));
    s_blocks[0] = heap_caps_malloc(sizeof(dsp_block_t), MALLOC_CAP_8BIT);
    s_blocks[1] = heap_caps_malloc(sizeof(dsp_block_t), MALLOC_CAP_8BIT);
    if (s_frames == NULL || s_cmds == NULL || s_blocks[0] == NULL || s_blocks[1] == NULL) {
        ESP_LOGE(TAG, "out of memory (DSP blocks need 2 x %u bytes)", (unsigned)sizeof(dsp_block_t));
        return ESP_ERR_NO_MEM;
    }
    dsp_params_t p;
    dsp_params_default(&p);
    p.smooth = CONFIG_DETECT_SMOOTH;
    p.hyst_exit = CONFIG_DETECT_HYST_EXIT_PCT / 100.0f;
    p.motion_margin = CONFIG_CAL_MOTION_MARGIN_PCT / 100.0f;
    dsp_init(&s_dsp, &p, s_blocks[0], s_blocks[1], on_dsp_event, NULL);

    esp_err_t err = mesh_register_handler(MSG_CTRL, on_ctrl);
    if (err != ESP_OK) {
        return err;
    }
    err = mesh_register_handler(MSG_CAL_CTRL, on_cal_ctrl);
    if (err != ESP_OK) {
        return err;
    }
    mesh_on_role_change(on_role);
    return ESP_OK;
}

void csi_node_cal_status(void)
{
    int used = 0;
    for (int i = 0; i < DSP_CAL_MAX_LINKS; i++) {
        if (s_links[i].used) {
            used++;
        }
    }
    printf("cal links: %d cached\n", used);
    for (int i = 0; i < DSP_CAL_MAX_LINKS; i++) {
        const dsp_cal_link_t *l = &s_links[i];
        if (!l->used) {
            continue;
        }
        printf("  " MACSTR " empty=%u still=%u walk=%u finalized=%u windows=%u\n",
               MAC2STR(l->tx_mac), l->cal_done[DSP_PHASE_EMPTY], l->cal_done[DSP_PHASE_STILL],
               l->cal_done[DSP_PHASE_WALK], l->finalized,
               (unsigned)(l->cal_n[DSP_PHASE_EMPTY] + l->cal_n[DSP_PHASE_STILL] +
                          l->cal_n[DSP_PHASE_WALK]));
    }
    int nvs = store_calib_list();
    if (used == 0 && nvs > 0) {
        printf("  (the RAM session cache is empty after reboot; NVS links are loaded on demand)\n");
    }
    fflush(stdout);
}

esp_err_t csi_node_start(void)
{
    mesh_own_mac(s_own);

#if CONFIG_CSI_PROMISCUOUS
    wifi_promiscuous_filter_t filt = {.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT};
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_filter(&filt));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous_rx_cb(promisc_cb));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous(true));
#endif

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

    if (xTaskCreatePinnedToCore(dsp_task, "csi_dsp", 6144, NULL, 5, NULL, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_CSI_RAW_DUMP
    ESP_LOGI(TAG, "CSI capture ready, raw '%s' dump on", CSI_LINE_PREFIX);
#else
    ESP_LOGI(TAG, "CSI capture ready");
#endif
    return ESP_OK;
}
