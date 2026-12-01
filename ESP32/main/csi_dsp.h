#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Pure C (no ESP-IDF headers): also builds on the host for test_host/. */

#define DSP_MAX_SC          192
#define DSP_MAX_ACTIVE      128
#define DSP_BLOCK_FRAMES    128
#define DSP_BLOCK_US        1000000
#define DSP_WIN_BLOCKS      2
#define DSP_MIN_FRAMES      20
#define DSP_MAX_WINDOWS     32
#define DSP_CAL_MAX_LINKS   8
#define DSP_SMOOTH_MAX      10
#define DSP_MIN_AMP         2.0f
#define DSP_AUC_MIN         0.9f
#define DSP_CALIB_VERSION   1

typedef enum {
    DSP_FEAT_REF_DIST = 0,
    DSP_FEAT_NORM_STD,
    DSP_FEAT_DPHASE_STD,
    DSP_FEAT_COUNT,
} dsp_feat_id_t;

typedef enum {
    DSP_PHASE_EMPTY = 0,
    DSP_PHASE_STILL,
    DSP_PHASE_WALK,
    DSP_PHASE_COUNT,
} dsp_phase_t;

typedef enum {
    DSP_STATE_UNCALIBRATED = 0,
    DSP_STATE_NO_DATA,
    DSP_STATE_EMPTY,
    DSP_STATE_STILL,
    DSP_STATE_MOVING,
    DSP_STATE_CALIBRATING,
} dsp_state_t;

typedef enum {
    DSP_OK = 0,
    DSP_ERR_NO_FRAMES,
    DSP_ERR_NO_EMPTY,
    DSP_ERR_FEW_WINDOWS,
    DSP_ERR_MISSING_PHASE,
    DSP_ERR_BUSY,
    DSP_ERR_UNCALIBRATED,
    DSP_ERR_ABORTED,
} dsp_status_t;

typedef struct {
    float v[DSP_FEAT_COUNT];
    uint16_t n_frames;
} dsp_feat_t;

/* Stored per transmitter. Flat, fixed layout: written to NVS as a blob. */
typedef struct {
    uint16_t version;
    uint16_t n_sc;
    uint16_t n_active;
    uint8_t  mask[DSP_MAX_SC / 8];
    float    ref[DSP_MAX_ACTIVE];
    float    p_thr;
    float    p_lo;
    float    p_hi;
    uint8_t  m_feat;
    uint8_t  m_use;
    float    m_thr;
    float    m_auc;
} dsp_calib_t;

/* Per-link calibration state kept while a round-robin session visits
 * several transmitters. One entry per possible sounder. */
typedef struct {
    bool     used;
    bool     finalized;
    uint8_t  tx_mac[6];
    bool     have_empty;
    dsp_calib_t work;
    uint16_t cal_n[DSP_PHASE_COUNT];
    bool     cal_done[DSP_PHASE_COUNT];
    float    cal[DSP_PHASE_COUNT][DSP_FEAT_COUNT][DSP_MAX_WINDOWS];
} dsp_cal_link_t;

typedef struct {
    int n;
    double sum_an[DSP_MAX_ACTIVE];
    double sum_an2[DSP_MAX_ACTIVE];
    int16_t dphi[DSP_BLOCK_FRAMES][DSP_MAX_ACTIVE - 1];
} dsp_block_t;

typedef enum {
    DSP_MODE_IDLE = 0,
    DSP_MODE_CAL_MASK,
    DSP_MODE_CAL_REF,
    DSP_MODE_CAL_COLLECT,
    DSP_MODE_RECAL,
    DSP_MODE_LIVE,
} dsp_mode_t;

typedef enum {
    DSP_EV_PHASE_DONE = 0,
    DSP_EV_RECAL_DONE,
    DSP_EV_TICK,
} dsp_event_kind_t;

typedef struct {
    dsp_event_kind_t kind;
    dsp_status_t status;
    dsp_phase_t phase;
    uint16_t n_windows;
    dsp_state_t state;
    float pr;
    float mr;
    uint16_t n_frames;
    bool has_feat;
    dsp_feat_t feat;
} dsp_event_t;

typedef struct {
    uint8_t smooth;
    float hyst_exit;
    float motion_margin;
} dsp_params_t;

typedef void (*dsp_event_cb_t)(void *ctx, const dsp_event_t *ev);

typedef struct {
    dsp_params_t params;
    dsp_event_cb_t cb;
    void *cb_ctx;
    dsp_mode_t mode;

    dsp_calib_t calib;
    bool calibrated;

    int n_sc;
    uint8_t active_idx[DSP_MAX_ACTIVE];
    int n_active;

    dsp_block_t *cur;
    dsp_block_t *prev;
    int64_t block_start_us;
    int block_seq;
    bool block_started;
    bool prev_valid;
    uint32_t over_cap;

    int64_t phase_start_us;
    int64_t phase_end_us;
    int64_t mask_end_us;
    int64_t ref_end_us;
    dsp_phase_t phase;

    double acc[DSP_MAX_SC];
    uint32_t acc_n;

    dsp_calib_t work;
    bool work_has_empty;
    float cal[DSP_PHASE_COUNT][DSP_FEAT_COUNT][DSP_MAX_WINDOWS];
    uint16_t cal_n[DSP_PHASE_COUNT];
    bool cal_done[DSP_PHASE_COUNT];

    dsp_feat_t hist[DSP_SMOOTH_MAX];
    int hist_n;
    int hist_pos;
    bool present;
    bool moving;
} dsp_t;

void dsp_params_default(dsp_params_t *p);

/* b0 and b1 are caller-owned (heap on the device, ~35 KB each). Events are
 * delivered synchronously through cb from dsp_push() / dsp_poll(). */
void dsp_init(dsp_t *d, const dsp_params_t *p, dsp_block_t *b0, dsp_block_t *b1, dsp_event_cb_t cb,
              void *ctx);

/* Transmitter changed: drop all buffered data and any calibration in progress. */
void dsp_reset(dsp_t *d, const dsp_calib_t *calib);

bool dsp_calib_valid(const dsp_calib_t *c);
const char *dsp_state_name(dsp_state_t s);
const char *dsp_phase_name(dsp_phase_t p);
const char *dsp_feat_name(dsp_feat_id_t f);

dsp_status_t dsp_start_phase(dsp_t *d, dsp_phase_t phase, int64_t now_us, uint32_t duration_s);
dsp_status_t dsp_start_recal(dsp_t *d, int64_t now_us, uint32_t duration_s);
dsp_status_t dsp_finish(dsp_t *d, dsp_calib_t *out);
void dsp_abort(dsp_t *d);

/* Round-robin calibration helpers. The link buffer is caller-owned; the
 * functions copy state in and out of a dsp_t so one pair of blocks can be
 * reused for every transmitter. */
void dsp_cal_link_clear(dsp_cal_link_t *l);
void dsp_cal_import(dsp_t *d, const dsp_cal_link_t *l);
void dsp_cal_export(const dsp_t *d, dsp_cal_link_t *l);

/* Pure threshold computation: does not touch d->calib or the live mode. */
dsp_status_t dsp_compute_calib(const dsp_t *d, dsp_calib_t *out);

/* Feed one CSI frame (iq: int8 imag, real pairs as delivered by the radio). */
void dsp_push(dsp_t *d, int64_t ts_us, const int8_t *iq, int len);

/* Advance time without a frame, so blocks and phases still close when frames stop. */
void dsp_poll(dsp_t *d, int64_t now_us);

/* Exposed for tests. */
float dsp_percentile(const float *x, int n, float p);
float dsp_auc(const float *neg, int nn, const float *pos, int np);
float dsp_split_threshold(const float *neg, int nn, const float *pos, int np, float *lo, float *hi);
