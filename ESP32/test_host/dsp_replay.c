#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csi_dsp.h"

#define HDR_SIZE 36

typedef struct {
    int64_t ts_us;
    uint16_t len;
    int8_t iq[384];
} frame_t;

static frame_t *frames;
static int n_frames;

static int parse_mac(const char *s, uint8_t out[6])
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return 0;
    }
    for (int i = 0; i < 6; i++) {
        out[i] = (uint8_t)v[i];
    }
    return 1;
}

static int load(const char *path, const uint8_t rx[6])
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(1);
    }
    n_frames = 0;
    for (;;) {
        double ts;
        uint16_t n;
        uint8_t raw[HDR_SIZE + 384];
        if (fread(&ts, 8, 1, f) != 1 || fread(&n, 2, 1, f) != 1) {
            break;
        }
        if (n > sizeof(raw) || fread(raw, 1, n, f) != n) {
            break;
        }
        uint16_t magic = raw[0] | raw[1] << 8;
        uint16_t iq_len = raw[34] | raw[35] << 8;
        if (magic != 0xC5A1 || n != HDR_SIZE + iq_len || memcmp(raw + 16, rx, 6) != 0) {
            continue;
        }
        frame_t *fr = &frames[n_frames++];
        fr->ts_us = llround(ts * 1e6);
        fr->len = iq_len;
        memcpy(fr->iq, raw + HDR_SIZE, iq_len);
    }
    fclose(f);
    return n_frames;
}

static void on_event(void *ctx, const dsp_event_t *ev)
{
    (void)ctx;
    switch (ev->kind) {
    case DSP_EV_PHASE_DONE:
        printf("PHASE %s status=%d windows=%u\n", dsp_phase_name(ev->phase), ev->status, ev->n_windows);
        break;
    case DSP_EV_RECAL_DONE:
        printf("RECAL status=%d\n", ev->status);
        break;
    case DSP_EV_TICK:
        if (ev->state == DSP_STATE_CALIBRATING && ev->has_feat) {
            printf("WIN %.6f %.6f %.6f %u\n", ev->feat.v[DSP_FEAT_REF_DIST], ev->feat.v[DSP_FEAT_NORM_STD],
                   ev->feat.v[DSP_FEAT_DPHASE_STD], ev->feat.n_frames);
        } else if (ev->state != DSP_STATE_CALIBRATING) {
            printf("TICK %s pr=%.6f mr=%.6f n=%u\n", dsp_state_name(ev->state), ev->pr, ev->mr, ev->n_frames);
        }
        break;
    }
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s DIR RX_MAC [DURATION_S]\n", argv[0]);
        return 2;
    }
    uint8_t rx[6];
    if (!parse_mac(argv[2], rx)) {
        fprintf(stderr, "bad mac\n");
        return 2;
    }
    bool link_mode = argc > 3 && strcmp(argv[3], "--link") == 0;
    uint32_t dur = (argc > 3 && !link_mode) ? (uint32_t)atoi(argv[3]) : 60;
    frames = malloc(sizeof(frame_t) * 20000);
    static dsp_block_t blocks[2];
    static dsp_t d;
    static dsp_cal_link_t link;
    dsp_params_t p;
    dsp_params_default(&p);
    dsp_init(&d, &p, &blocks[0], &blocks[1], on_event, NULL);

    const char *names[] = {"empty", "still", "walk"};
    char path[1024];
    int64_t end = 0;
    for (int ph = 0; ph < 3; ph++) {
        snprintf(path, sizeof(path), "%s/%s.csilog", argv[1], names[ph]);
        load(path, rx);
        int64_t t0 = frames[0].ts_us;
        printf("# %s frames=%d\n", names[ph], n_frames);
        if (link_mode) {
            if (ph == 0) {
                dsp_cal_link_clear(&link);
                link.used = true;
                memcpy(link.tx_mac, (uint8_t[6]){0}, 6);
                dsp_reset(&d, NULL);
            } else {
                dsp_cal_import(&d, &link);
            }
        }
        int st = dsp_start_phase(&d, ph, t0, dur);
        if (st != DSP_OK) {
            printf("start failed %d\n", st);
            return 1;
        }
        for (int i = 0; i < n_frames; i++) {
            dsp_push(&d, frames[i].ts_us, frames[i].iq, frames[i].len);
        }
        end = t0 + (int64_t)(dur + 1) * 1000000;
        dsp_poll(&d, end);
        if (link_mode) {
            dsp_cal_export(&d, &link);
        }
    }
    dsp_calib_t c;
    int st;
    if (link_mode) {
        dsp_cal_import(&d, &link);
        st = dsp_compute_calib(&d, &c);
        dsp_reset(&d, &c);
    } else {
        st = dsp_finish(&d, &c);
    }
    printf("FINISH status=%d n_sc=%u n_active=%u p_thr=%.6f p_lo=%.6f p_hi=%.6f m_feat=%s m_thr=%.6f m_auc=%.4f use=%u\n",
           st, c.n_sc, c.n_active, c.p_thr, c.p_lo, c.p_hi, dsp_feat_name(c.m_feat), c.m_thr, c.m_auc, c.m_use);
    if (st != DSP_OK) {
        return 1;
    }

    for (int ph = 0; ph < 3; ph++) {
        snprintf(path, sizeof(path), "%s/%s.csilog", argv[1], names[ph]);
        load(path, rx);
        printf("# live %s\n", names[ph]);
        dsp_reset(&d, &c);
        for (int i = 0; i < n_frames; i++) {
            dsp_push(&d, frames[i].ts_us, frames[i].iq, frames[i].len);
        }
        dsp_poll(&d, frames[n_frames - 1].ts_us + 1);
    }
    printf("over_cap=%u\n", d.over_cap);
    return 0;
}
