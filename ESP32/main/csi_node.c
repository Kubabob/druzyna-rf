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

#include "csi_dsp.h"
#include "csi_frame.h"
#include "mesh_discovery.h"
#include "sounder.h"
#include "store.h"

static const char *TAG = "csi_node";

#define CMD_QUEUE_LEN 8
#define POLL_LAG_US   20000
#define PHASE_RECAL   0xFF

typedef struct {
    csi_frame_hdr_t hdr;
    int8_t iq[CSI_MAX_IQ_LEN];
} csi_slot_t;

typedef enum {
    CMD_ROLE,
    CMD_CTRL,
} cmd_kind_t;

typedef struct {
    cmd_kind_t kind;
    bool is_coord;
    uint8_t mac[6];
    msg_ctrl_t ctrl;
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

static void report(uint8_t event, uint8_t phase, uint8_t status, uint16_t n_windows,
                   const dsp_calib_t *c)
{
    msg_cal_report_t r = {
        .hdr = {.type = MSG_CAL_REPORT, .version = PROTO_VERSION},
        .nonce = s_last_nonce,
        .event = event,
        .phase = phase,
        .status = status,
        .n_windows = n_windows,
    };
    memcpy(r.tx_mac, s_tx, 6);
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
    send_to_gateway(&r, sizeof(r));
}

static void on_dsp_event(void *ctx, const dsp_event_t *ev)
{
    if (s_is_coord) {
        return;
    }
    switch (ev->kind) {
    case DSP_EV_TICK: {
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
        ESP_LOGI(TAG, "calibration phase %s done: status=%d windows=%u", dsp_phase_name(ev->phase),
                 ev->status, ev->n_windows);
        report(CAL_EV_PHASE, ev->phase, ev->status, ev->n_windows, NULL);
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

static void handle_role(const node_cmd_t *c)
{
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
            } else {
                handle_ctrl(&c.ctrl);
            }
        }

        int64_t now = esp_timer_get_time();
        if (!s_is_coord) {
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
    mesh_on_role_change(on_role);
    return ESP_OK;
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
