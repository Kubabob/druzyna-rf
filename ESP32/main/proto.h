#pragma once

#include <stdint.h>

/* All ESP-NOW payloads start with proto_hdr_t. Bump PROTO_VERSION on any
 * wire change: nodes drop packets from other versions, so the whole mesh
 * must be reflashed together. */
#define PROTO_VERSION 3

enum {
    MSG_HEARTBEAT  = 0x01,
    MSG_SOUND      = 0x02,
    MSG_CTRL       = 0x03,
    MSG_RESULT     = 0x04,
    MSG_CAL_REPORT = 0x05,
    MSG_CAL_CTRL   = 0x06,
    MSG_TYPE_MAX,
};

#define HB_FLAG_GATEWAY 0x01

typedef struct __attribute__((packed)) {
    uint8_t type;
    uint8_t version;
} proto_hdr_t;

typedef struct __attribute__((packed)) {
    proto_hdr_t hdr;
    uint8_t flags;
    uint8_t coord_mac[6];
    uint32_t epoch;
} msg_heartbeat_t;

/* Sounding frame from the coordinator; receivers only use its CSI. */
typedef struct __attribute__((packed)) {
    proto_hdr_t hdr;
    uint32_t seq;
    int64_t ts_us;
} msg_sound_t;

enum {
    CTRL_CAL_PHASE  = 1,
    CTRL_CAL_FINISH = 2,
    CTRL_CAL_ABORT  = 3,
    CTRL_RECAL      = 4,
    CTRL_CAL_CLEAR  = 5,
};

typedef struct __attribute__((packed)) {
    proto_hdr_t hdr;
    uint8_t cmd;
    uint8_t phase;
    uint16_t duration_s;
    uint32_t nonce;
} msg_ctrl_t;

/* Round-robin calibration control, sent by the coordinator. */
enum {
    CAL_SESSION_START = 1,   /* reset per-link buffers, adopt session id      */
    CAL_SESSION_ABORT = 2,   /* abort and restore normal role                */
    CAL_SESSION_DONE  = 3,   /* finalize finished, restore normal role       */
    CAL_SLOT          = 4,   /* collect one phase for one target             */
    CAL_FINALIZE      = 5,   /* compute and store the calibration for target */
    CAL_PROBE_START   = 6,   /* target starts sounding, others capture it    */
    CAL_PROBE_STOP    = 7,   /* target stops sounding, others restore        */
};

typedef struct __attribute__((packed)) {
    proto_hdr_t hdr;
    uint8_t cmd;
    uint8_t phase;
    uint16_t duration_s;
    uint16_t slot_id;
    uint32_t session;
    uint8_t initiator[6];
    uint8_t target[6];
} msg_cal_ctrl_t;

#define RESULT_FLAG_CALIBRATED 0x01
#define RESULT_FLAG_MOTION_USE 0x02

typedef struct __attribute__((packed)) {
    proto_hdr_t hdr;
    uint8_t tx_mac[6];
    uint32_t seq;
    uint8_t state;
    uint8_t flags;
    uint16_t pr_q8;
    uint16_t mr_q8;
    uint16_t n_frames;
    int8_t rssi;
} msg_result_t;

enum {
    CAL_EV_PHASE       = 1,
    CAL_EV_FINISH      = 2,
    CAL_EV_RECAL       = 3,
    CAL_EV_CLEAR       = 4,
    CAL_EV_START       = 5,
    CAL_EV_SLOT_DONE   = 6,
    CAL_EV_LINK        = 7,
    CAL_EV_PROBE_START = 8,
    CAL_EV_PROBE_STOP  = 9,
    CAL_EV_ERROR       = 10,
};

typedef struct __attribute__((packed)) {
    proto_hdr_t hdr;
    uint8_t rx_mac[6];
    uint8_t tx_mac[6];      /* target/sounder */
    uint32_t session;
    uint16_t slot_id;
    uint8_t event;
    uint8_t phase;
    uint8_t status;
    uint16_t n_windows;
    uint16_t n_active;
    float p_thr;
    float p_lo;
    float p_hi;
    uint8_t m_feat;
    uint8_t m_use;
    float m_thr;
    float m_auc;
} msg_cal_report_t;

_Static_assert(sizeof(msg_heartbeat_t) == 13, "heartbeat layout");
_Static_assert(sizeof(msg_cal_ctrl_t) <= 250, "ESP-NOW payload limit");
_Static_assert(sizeof(msg_cal_report_t) <= 250, "ESP-NOW payload limit");

static inline uint16_t proto_q8(float x)
{
    if (x <= 0.0f) {
        return 0;
    }
    if (x >= 255.99f) {
        return 0xFFFF;
    }
    return (uint16_t)(x * 256.0f + 0.5f);
}
