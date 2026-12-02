#include "csi_dsp.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DPHI_SCALE      (32767.0f / (float)M_PI)
#define DSP_GAP_RESET   (10 * (int64_t)DSP_BLOCK_US)

void dsp_params_default(dsp_params_t *p)
{
    p->smooth = 3;
    p->hyst_exit = 0.85f;
    p->motion_margin = 1.3f;
}

const char *dsp_state_name(dsp_state_t s)
{
    switch (s) {
    case DSP_STATE_UNCALIBRATED: return "UNCALIBRATED";
    case DSP_STATE_NO_DATA:      return "NO_DATA";
    case DSP_STATE_EMPTY:        return "EMPTY";
    case DSP_STATE_STILL:        return "STILL";
    case DSP_STATE_MOVING:       return "MOVING";
    case DSP_STATE_CALIBRATING:  return "CALIBRATING";
    }
    return "?";
}

const char *dsp_phase_name(dsp_phase_t p)
{
    switch (p) {
    case DSP_PHASE_EMPTY: return "empty";
    case DSP_PHASE_STILL: return "still";
    case DSP_PHASE_WALK:  return "walk";
    default:              return "?";
    }
}

const char *dsp_feat_name(dsp_feat_id_t f)
{
    switch (f) {
    case DSP_FEAT_REF_DIST:   return "ref_dist";
    case DSP_FEAT_NORM_STD:   return "norm_std";
    case DSP_FEAT_DPHASE_STD: return "dphase_std";
    default:                  return "?";
    }
}

bool dsp_calib_valid(const dsp_calib_t *c)
{
    return c != NULL && c->version == DSP_CALIB_VERSION && c->n_sc >= 2 && c->n_sc <= DSP_MAX_SC &&
           c->n_active >= 2 && c->n_active <= DSP_MAX_ACTIVE && c->p_thr > 0.0f && c->m_thr > 0.0f &&
           c->m_feat < DSP_FEAT_COUNT;
}

static bool mask_get(const uint8_t *mask, int k)
{
    return (mask[k >> 3] >> (k & 7)) & 1;
}

static void mask_set(uint8_t *mask, int k)
{
    mask[k >> 3] |= (uint8_t)(1u << (k & 7));
}

static void load_active(dsp_t *d, const dsp_calib_t *prof)
{
    d->n_active = 0;
    for (int k = 0; k < prof->n_sc && d->n_active < DSP_MAX_ACTIVE; k++) {
        if (mask_get(prof->mask, k)) {
            d->active_idx[d->n_active++] = (uint8_t)k;
        }
    }
}

static void block_clear(dsp_block_t *b)
{
    b->n = 0;
    memset(b->sum_an, 0, sizeof(b->sum_an));
    memset(b->sum_an2, 0, sizeof(b->sum_an2));
}

static void blocks_restart(dsp_t *d, int64_t start_us)
{
    block_clear(d->cur);
    block_clear(d->prev);
    d->block_start_us = start_us;
    d->block_started = true;
    d->block_seq = 0;
    d->prev_valid = false;
}

static void live_clear(dsp_t *d)
{
    d->hist_n = 0;
    d->hist_pos = 0;
    d->present = false;
    d->moving = false;
}

static dsp_mode_t rest_mode(dsp_t *d)
{
    return d->calibrated ? DSP_MODE_LIVE : DSP_MODE_IDLE;
}

static void enter_rest(dsp_t *d)
{
    d->mode = rest_mode(d);
    if (d->calibrated) {
        d->n_sc = d->calib.n_sc;
        load_active(d, &d->calib);
    }
    live_clear(d);
    if (d->block_started) {
        blocks_restart(d, d->block_start_us);
    }
}

static void emit(dsp_t *d, const dsp_event_t *ev)
{
    if (d->cb) {
        d->cb(d->cb_ctx, ev);
    }
}

void dsp_init(dsp_t *d, const dsp_params_t *p, dsp_block_t *b0, dsp_block_t *b1, dsp_event_cb_t cb,
              void *ctx)
{
    memset(d, 0, sizeof(*d));
    d->params = *p;
    if (d->params.smooth < 1) {
        d->params.smooth = 1;
    }
    if (d->params.smooth > DSP_SMOOTH_MAX) {
        d->params.smooth = DSP_SMOOTH_MAX;
    }
    d->cb = cb;
    d->cb_ctx = ctx;
    d->cur = b0;
    d->prev = b1;
    dsp_reset(d, NULL);
}

void dsp_reset(dsp_t *d, const dsp_calib_t *calib)
{
    d->calibrated = dsp_calib_valid(calib);
    if (d->calibrated) {
        d->calib = *calib;
    } else {
        memset(&d->calib, 0, sizeof(d->calib));
    }
    d->n_sc = d->calibrated ? d->calib.n_sc : 0;
    d->n_active = 0;
    d->work_has_empty = false;
    memset(d->cal_done, 0, sizeof(d->cal_done));
    memset(d->cal_n, 0, sizeof(d->cal_n));
    d->block_started = false;
    d->over_cap = 0;
    enter_rest(d);
}

/* ---- statistics (match numpy defaults used by csi_host/csi.py) ---- */

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a;
    float y = *(const float *)b;
    return (x > y) - (x < y);
}

static float percentile_sorted(const float *s, int n, float p)
{
    if (n <= 0) {
        return 0.0f;
    }
    double pos = (double)p / 100.0 * (double)(n - 1);
    int lo = (int)floor(pos);
    if (lo >= n - 1) {
        return s[n - 1];
    }
    double frac = pos - lo;
    return (float)(s[lo] + (s[lo + 1] - s[lo]) * frac);
}

float dsp_percentile(const float *x, int n, float p)
{
    float tmp[3 * DSP_MAX_WINDOWS];
    if (n > (int)(sizeof(tmp) / sizeof(tmp[0]))) {
        n = sizeof(tmp) / sizeof(tmp[0]);
    }
    memcpy(tmp, x, (size_t)n * sizeof(float));
    qsort(tmp, (size_t)n, sizeof(float), cmp_float);
    return percentile_sorted(tmp, n, p);
}

typedef struct {
    float v;
    uint8_t pos;
} rank_item_t;

static int cmp_rank(const void *a, const void *b)
{
    return cmp_float(&((const rank_item_t *)a)->v, &((const rank_item_t *)b)->v);
}

float dsp_auc(const float *neg, int nn, const float *pos, int np)
{
    rank_item_t items[2 * DSP_MAX_WINDOWS];
    if (nn <= 0 || np <= 0 || nn + np > (int)(sizeof(items) / sizeof(items[0]))) {
        return 0.0f;
    }
    for (int i = 0; i < nn; i++) {
        items[i] = (rank_item_t){neg[i], 0};
    }
    for (int i = 0; i < np; i++) {
        items[nn + i] = (rank_item_t){pos[i], 1};
    }
    qsort(items, (size_t)(nn + np), sizeof(rank_item_t), cmp_rank);
    double rank_sum = 0.0;
    for (int i = 0; i < nn + np; i++) {
        if (items[i].pos) {
            rank_sum += i + 1;
        }
    }
    return (float)((rank_sum - np * (np + 1) / 2.0) / ((double)nn * np));
}

float dsp_split_threshold(const float *neg, int nn, const float *pos, int np, float *lo, float *hi)
{
    float l = dsp_percentile(neg, nn, 95.0f);
    float h = dsp_percentile(pos, np, 5.0f);
    if (lo) {
        *lo = l;
    }
    if (hi) {
        *hi = h;
    }
    if (l < h) {
        return sqrtf(fmaxf(l, 1e-9f) * h);
    }
    return (dsp_percentile(neg, nn, 50.0f) + dsp_percentile(pos, np, 50.0f)) / 2.0f;
}

/* ---- per-frame processing ---- */

static void frame_amp(const dsp_t *d, const int8_t *iq, float *an)
{
    float sum = 0.0f;
    for (int j = 0; j < d->n_active; j++) {
        int k = d->active_idx[j];
        float im = iq[2 * k];
        float re = iq[2 * k + 1];
        an[j] = sqrtf(re * re + im * im);
        sum += an[j];
    }
    float m = sum / (float)d->n_active + 1e-6f;
    for (int j = 0; j < d->n_active; j++) {
        an[j] /= m;
    }
}

static void block_add(dsp_t *d, const int8_t *iq)
{
    dsp_block_t *b = d->cur;
    if (b->n >= DSP_BLOCK_FRAMES) {
        d->over_cap++;
        return;
    }
    float an[DSP_MAX_ACTIVE];
    frame_amp(d, iq, an);
    for (int j = 0; j < d->n_active; j++) {
        b->sum_an[j] += an[j];
        b->sum_an2[j] += (double)an[j] * an[j];
    }
    int16_t *row = b->dphi[b->n];
    for (int j = 0; j + 1 < d->n_active; j++) {
        int k0 = d->active_idx[j];
        int k1 = d->active_idx[j + 1];
        int32_t i0 = iq[2 * k0], r0 = iq[2 * k0 + 1];
        int32_t i1 = iq[2 * k1], r1 = iq[2 * k1 + 1];
        float re = (float)(r1 * r0 + i1 * i0);
        float im = (float)(i1 * r0 - r1 * i0);
        row[j] = (int16_t)lrintf(atan2f(im, re) * DPHI_SCALE);
    }
    b->n++;
}

static float wrap_abs(float x)
{
    const float two_pi = 2.0f * (float)M_PI;
    x = fmodf(x + (float)M_PI, two_pi);
    if (x < 0.0f) {
        x += two_pi;
    }
    return fabsf(x - (float)M_PI);
}

static bool window_features(const dsp_t *d, const float *ref, dsp_feat_t *f)
{
    const dsp_block_t *a = d->prev;
    const dsp_block_t *b = d->cur;
    int n = a->n + b->n;
    f->n_frames = (uint16_t)n;
    if (n < DSP_MIN_FRAMES || d->n_active < 2) {
        return false;
    }

    double std_sum = 0.0, diff2 = 0.0, ref2 = 0.0;
    for (int j = 0; j < d->n_active; j++) {
        double mean = (a->sum_an[j] + b->sum_an[j]) / n;
        double var = (a->sum_an2[j] + b->sum_an2[j]) / n - mean * mean;
        std_sum += sqrt(var > 0.0 ? var : 0.0);
        double dd = mean - ref[j];
        diff2 += dd * dd;
        ref2 += (double)ref[j] * ref[j];
    }
    f->v[DSP_FEAT_NORM_STD] = (float)(std_sum / d->n_active);
    f->v[DSP_FEAT_REF_DIST] = (float)(sqrt(diff2) / (sqrt(ref2) + 1e-12));

    const float inv = 1.0f / DPHI_SCALE;
    double dev = 0.0;
    int nd = d->n_active - 1;
    for (int j = 0; j < nd; j++) {
        int32_t s = 0;
        for (int t = 0; t < a->n; t++) {
            s += a->dphi[t][j];
        }
        for (int t = 0; t < b->n; t++) {
            s += b->dphi[t][j];
        }
        float mean = (float)s / (float)n * inv;
        for (int t = 0; t < a->n; t++) {
            dev += wrap_abs(a->dphi[t][j] * inv - mean);
        }
        for (int t = 0; t < b->n; t++) {
            dev += wrap_abs(b->dphi[t][j] * inv - mean);
        }
    }
    f->v[DSP_FEAT_DPHASE_STD] = (float)(dev / ((double)n * nd));
    return true;
}

/* ---- block clock ---- */

static void live_tick(dsp_t *d, dsp_event_t *ev)
{
    dsp_feat_t f;
    if (!d->prev_valid || !window_features(d, d->calib.ref, &f)) {
        ev->state = DSP_STATE_NO_DATA;
        ev->n_frames = (uint16_t)(d->prev->n + d->cur->n);
        return;
    }
    ev->has_feat = true;
    ev->feat = f;
    ev->n_frames = f.n_frames;

    d->hist[d->hist_pos] = f;
    d->hist_pos = (d->hist_pos + 1) % d->params.smooth;
    if (d->hist_n < d->params.smooth) {
        d->hist_n++;
    }
    float avg[DSP_FEAT_COUNT] = {0};
    for (int i = 0; i < d->hist_n; i++) {
        for (int k = 0; k < DSP_FEAT_COUNT; k++) {
            avg[k] += d->hist[i].v[k];
        }
    }
    for (int k = 0; k < DSP_FEAT_COUNT; k++) {
        avg[k] /= (float)d->hist_n;
    }

    ev->pr = avg[DSP_FEAT_REF_DIST] / d->calib.p_thr;
    ev->mr = avg[d->calib.m_feat] / d->calib.m_thr;

    if (!d->present && ev->pr > 1.0f) {
        d->present = true;
    } else if (d->present && ev->pr < d->params.hyst_exit) {
        d->present = false;
    }
    if (!d->calib.m_use || !d->present) {
        d->moving = false;
    } else if (!d->moving && ev->mr > 1.0f) {
        d->moving = true;
    } else if (d->moving && ev->mr < d->params.hyst_exit) {
        d->moving = false;
    }
    ev->state = !d->present ? DSP_STATE_EMPTY : (d->moving ? DSP_STATE_MOVING : DSP_STATE_STILL);
}

static void finish_collect(dsp_t *d)
{
    dsp_event_t ev = {.kind = DSP_EV_PHASE_DONE, .phase = d->phase};
    ev.n_windows = d->cal_n[d->phase];
    if (ev.n_windows < 2) {
        ev.status = DSP_ERR_FEW_WINDOWS;
    } else {
        ev.status = DSP_OK;
        d->cal_done[d->phase] = true;
        if (d->phase == DSP_PHASE_EMPTY) {
            d->work_has_empty = true;
        }
    }
    enter_rest(d);
    emit(d, &ev);
}

static void close_block(dsp_t *d)
{
    dsp_event_t ev = {.kind = DSP_EV_TICK};
    bool phase_over = false;

    switch (d->mode) {
    case DSP_MODE_LIVE:
        live_tick(d, &ev);
        break;
    case DSP_MODE_IDLE:
        ev.state = DSP_STATE_UNCALIBRATED;
        ev.n_frames = (uint16_t)d->cur->n;
        break;
    case DSP_MODE_CAL_COLLECT:
        ev.state = DSP_STATE_CALIBRATING;
        ev.n_frames = (uint16_t)d->cur->n;
        if (d->block_seq % DSP_WIN_BLOCKS == DSP_WIN_BLOCKS - 1) {
            dsp_feat_t f;
            if (window_features(d, d->work.ref, &f) && d->cal_n[d->phase] < DSP_MAX_WINDOWS) {
                uint16_t i = d->cal_n[d->phase]++;
                for (int k = 0; k < DSP_FEAT_COUNT; k++) {
                    d->cal[d->phase][k][i] = f.v[k];
                }
                ev.has_feat = true;
                ev.feat = f;
            }
        }
        break;
    default:
        ev.state = DSP_STATE_CALIBRATING;
        ev.n_frames = (uint16_t)d->cur->n;
        break;
    }

    dsp_block_t *t = d->prev;
    d->prev = d->cur;
    d->cur = t;
    block_clear(d->cur);
    if (d->mode == DSP_MODE_CAL_COLLECT && d->block_seq % DSP_WIN_BLOCKS == DSP_WIN_BLOCKS - 1) {
        /* Calibration windows do not overlap (csi.windows). */
        block_clear(d->prev);
    }
    d->prev_valid = true;
    d->block_seq++;
    d->block_start_us += DSP_BLOCK_US;

    if (d->mode == DSP_MODE_CAL_COLLECT && d->block_seq % DSP_WIN_BLOCKS == 0 &&
        d->block_start_us + DSP_WIN_BLOCKS * (int64_t)DSP_BLOCK_US > d->phase_end_us) {
        phase_over = true;
    }

    emit(d, &ev);
    if (phase_over) {
        finish_collect(d);
    }
}

static void fail_phase(dsp_t *d, dsp_status_t st)
{
    dsp_event_t ev = {.kind = DSP_EV_PHASE_DONE, .phase = d->phase, .status = st};
    enter_rest(d);
    emit(d, &ev);
}

static void end_mask(dsp_t *d)
{
    dsp_calib_t *w = &d->work;
    memset(w, 0, sizeof(*w));
    w->version = DSP_CALIB_VERSION;
    w->n_sc = (uint16_t)d->n_sc;
    if (d->acc_n == 0 || d->n_sc == 0) {
        fail_phase(d, DSP_ERR_NO_FRAMES);
        return;
    }
    for (int k = 0; k < d->n_sc && w->n_active < DSP_MAX_ACTIVE; k++) {
        if (d->acc[k] / d->acc_n > DSP_MIN_AMP) {
            mask_set(w->mask, k);
            w->n_active++;
        }
    }
    if (w->n_active < 2) {
        fail_phase(d, DSP_ERR_NO_FRAMES);
        return;
    }
    load_active(d, w);
    memset(d->acc, 0, sizeof(d->acc));
    d->acc_n = 0;
    d->mode = DSP_MODE_CAL_REF;
}

static bool mean_ref(dsp_t *d, float *ref)
{
    if (d->acc_n == 0) {
        return false;
    }
    for (int j = 0; j < d->n_active; j++) {
        ref[j] = (float)(d->acc[j] / d->acc_n);
    }
    return true;
}

static void end_ref(dsp_t *d)
{
    if (!mean_ref(d, d->work.ref)) {
        fail_phase(d, DSP_ERR_NO_FRAMES);
        return;
    }
    d->mode = DSP_MODE_CAL_COLLECT;
    blocks_restart(d, d->ref_end_us);
}

static void end_recal(dsp_t *d)
{
    dsp_event_t ev = {.kind = DSP_EV_RECAL_DONE};
    ev.status = mean_ref(d, d->calib.ref) ? DSP_OK : DSP_ERR_NO_FRAMES;
    enter_rest(d);
    emit(d, &ev);
}

static void advance(dsp_t *d, int64_t now_us)
{
    if (d->block_started && now_us - d->block_start_us > DSP_GAP_RESET) {
        blocks_restart(d, now_us);
        live_clear(d);
    }
    for (;;) {
        if (d->mode == DSP_MODE_CAL_MASK && now_us >= d->mask_end_us) {
            end_mask(d);
            continue;
        }
        if (d->mode == DSP_MODE_CAL_REF && now_us >= d->ref_end_us) {
            end_ref(d);
            continue;
        }
        if (d->mode == DSP_MODE_RECAL && now_us >= d->phase_end_us) {
            end_recal(d);
            continue;
        }
        if (d->block_started && now_us >= d->block_start_us + DSP_BLOCK_US) {
            close_block(d);
            continue;
        }
        break;
    }
}

void dsp_poll(dsp_t *d, int64_t now_us)
{
    if (!d->block_started) {
        /* Keep ticking (and reporting NO_DATA / UNCALIBRATED) even before any frame arrives. */
        blocks_restart(d, now_us);
    }
    advance(d, now_us);
}

void dsp_push(dsp_t *d, int64_t ts_us, const int8_t *iq, int len)
{
    if (!d->block_started) {
        blocks_restart(d, ts_us);
    }
    advance(d, ts_us);

    int n = len / 2;
    if (d->n_sc == 0 && n >= 2 && n <= DSP_MAX_SC &&
        (d->mode == DSP_MODE_CAL_MASK || d->mode == DSP_MODE_IDLE)) {
        d->n_sc = n;
    }
    if (n != d->n_sc) {
        return;
    }

    switch (d->mode) {
    case DSP_MODE_IDLE:
        d->cur->n++;
        break;
    case DSP_MODE_CAL_MASK:
        if (ts_us >= d->phase_start_us) {
            for (int k = 0; k < n; k++) {
                float im = iq[2 * k], re = iq[2 * k + 1];
                d->acc[k] += sqrtf(re * re + im * im);
            }
            d->acc_n++;
        }
        d->cur->n++;
        break;
    case DSP_MODE_CAL_REF:
    case DSP_MODE_RECAL: {
        float an[DSP_MAX_ACTIVE];
        frame_amp(d, iq, an);
        for (int j = 0; j < d->n_active; j++) {
            d->acc[j] += an[j];
        }
        d->acc_n++;
        d->cur->n++;
        break;
    }
    case DSP_MODE_CAL_COLLECT:
    case DSP_MODE_LIVE:
        block_add(d, iq);
        break;
    }
}

dsp_status_t dsp_start_phase(dsp_t *d, dsp_phase_t phase, int64_t now_us, uint32_t duration_s)
{
    if (phase >= DSP_PHASE_COUNT || duration_s < 4) {
        return DSP_ERR_FEW_WINDOWS;
    }
    if (phase != DSP_PHASE_EMPTY && !d->work_has_empty) {
        return DSP_ERR_NO_EMPTY;
    }
    if (!d->block_started) {
        blocks_restart(d, now_us);
    }
    d->phase = phase;
    d->phase_start_us = now_us;
    d->phase_end_us = now_us + (int64_t)duration_s * DSP_BLOCK_US;
    d->cal_n[phase] = 0;
    d->cal_done[phase] = false;
    memset(d->acc, 0, sizeof(d->acc));
    d->acc_n = 0;
    live_clear(d);

    if (phase == DSP_PHASE_EMPTY) {
        /* Single pass: mask from the first quarter, reference from the
         * second quarter, empty-room windows from the second half. */
        d->work_has_empty = false;
        d->cal_done[DSP_PHASE_STILL] = false;
        d->cal_done[DSP_PHASE_WALK] = false;
        d->mask_end_us = now_us + (int64_t)(duration_s / 4) * DSP_BLOCK_US;
        d->ref_end_us = now_us + (int64_t)(duration_s / 2) * DSP_BLOCK_US;
        d->n_sc = 0;
        d->n_active = 0;
        d->mode = DSP_MODE_CAL_MASK;
    } else {
        d->n_sc = d->work.n_sc;
        load_active(d, &d->work);
        d->mode = DSP_MODE_CAL_COLLECT;
        blocks_restart(d, now_us);
    }
    return DSP_OK;
}

dsp_status_t dsp_start_recal(dsp_t *d, int64_t now_us, uint32_t duration_s)
{
    if (!d->calibrated) {
        return DSP_ERR_UNCALIBRATED;
    }
    if (duration_s < 1) {
        duration_s = 1;
    }
    enter_rest(d);
    if (!d->block_started) {
        blocks_restart(d, now_us);
    }
    memset(d->acc, 0, sizeof(d->acc));
    d->acc_n = 0;
    d->phase_start_us = now_us;
    d->phase_end_us = now_us + (int64_t)duration_s * DSP_BLOCK_US;
    d->mode = DSP_MODE_RECAL;
    return DSP_OK;
}

void dsp_abort(dsp_t *d)
{
    enter_rest(d);
}

dsp_status_t dsp_compute_calib(const dsp_t *d, dsp_calib_t *out)
{
    for (int p = 0; p < DSP_PHASE_COUNT; p++) {
        if (!d->cal_done[p]) {
            return DSP_ERR_MISSING_PHASE;
        }
    }
    const int ne = d->cal_n[DSP_PHASE_EMPTY];
    const int ns = d->cal_n[DSP_PHASE_STILL];
    const int nw = d->cal_n[DSP_PHASE_WALK];
    float occ[2 * DSP_MAX_WINDOWS];
    memcpy(occ, d->cal[DSP_PHASE_STILL][DSP_FEAT_REF_DIST], ns * sizeof(float));
    memcpy(occ + ns, d->cal[DSP_PHASE_WALK][DSP_FEAT_REF_DIST], nw * sizeof(float));

    dsp_calib_t c = d->work;
    c.version = DSP_CALIB_VERSION;
    c.p_thr = dsp_split_threshold(d->cal[DSP_PHASE_EMPTY][DSP_FEAT_REF_DIST], ne, occ, ns + nw,
                                  &c.p_lo, &c.p_hi);

    /* Same order as detector.MOTION_FEATURES: the first one wins a tie. */
    static const dsp_feat_id_t cand[] = {DSP_FEAT_DPHASE_STD, DSP_FEAT_NORM_STD};
    float best_auc = -1.0f;
    dsp_feat_id_t mk = cand[0];
    for (size_t i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
        float a = dsp_auc(d->cal[DSP_PHASE_STILL][cand[i]], ns, d->cal[DSP_PHASE_WALK][cand[i]], nw);
        if (a > best_auc) {
            best_auc = a;
            mk = cand[i];
        }
    }
    float mthr = dsp_split_threshold(d->cal[DSP_PHASE_STILL][mk], ns, d->cal[DSP_PHASE_WALK][mk], nw,
                                     NULL, NULL);
    float floor_thr = dsp_percentile(d->cal[DSP_PHASE_EMPTY][mk], ne, 95.0f) * d->params.motion_margin;
    c.m_feat = (uint8_t)mk;
    c.m_thr = fmaxf(mthr, floor_thr);
    c.m_auc = best_auc;
    c.m_use = best_auc >= DSP_AUC_MIN;

    if (!dsp_calib_valid(&c)) {
        return DSP_ERR_FEW_WINDOWS;
    }
    if (out) {
        *out = c;
    }
    return DSP_OK;
}

dsp_status_t dsp_finish(dsp_t *d, dsp_calib_t *out)
{
    dsp_calib_t c;
    dsp_status_t st = dsp_compute_calib(d, &c);
    if (st != DSP_OK) {
        return st;
    }
    d->calib = c;
    d->calibrated = true;
    memset(d->cal_done, 0, sizeof(d->cal_done));
    d->work_has_empty = false;
    enter_rest(d);
    if (out) {
        *out = c;
    }
    return DSP_OK;
}

/* ---- round-robin link state ------------------------------------------- */

void dsp_cal_link_clear(dsp_cal_link_t *l)
{
    memset(l, 0, sizeof(*l));
}

void dsp_cal_import(dsp_t *d, const dsp_cal_link_t *l)
{
    d->work = l->work;
    memcpy(d->cal, l->cal, sizeof(d->cal));
    memcpy(d->cal_n, l->cal_n, sizeof(d->cal_n));
    memcpy(d->cal_done, l->cal_done, sizeof(d->cal_done));
    d->work_has_empty = l->have_empty;
    d->n_sc = l->work.n_sc;
    load_active(d, &d->work);
}

void dsp_cal_export(const dsp_t *d, dsp_cal_link_t *l)
{
    l->used = true;
    l->have_empty = d->work_has_empty;
    l->work = d->work;
    memcpy(l->cal, d->cal, sizeof(l->cal));
    memcpy(l->cal_n, d->cal_n, sizeof(l->cal_n));
    memcpy(l->cal_done, d->cal_done, sizeof(l->cal_done));
}
