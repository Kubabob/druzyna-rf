#pragma once

#include <stdint.h>

#define CSI_FRAME_MAGIC   0xC5A1
#define CSI_FRAME_VERSION 1
#define CSI_MAX_IQ_LEN    384

#define CSI_FLAG_FIRST_WORD_INVALID 0x01

#define CSI_LINE_PREFIX "#C:"

typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint8_t  version;
    uint8_t  flags;
    uint32_t seq;
    uint64_t ts_us;
    uint8_t  rx_mac[6];
    uint8_t  tx_mac[6];
    int8_t   rssi;
    int8_t   noise_floor;
    uint8_t  channel;
    uint8_t  sig_mode;
    uint8_t  mcs;
    uint8_t  cwb;
    uint16_t iq_len;
} csi_frame_hdr_t;

_Static_assert(sizeof(csi_frame_hdr_t) == 36, "csi_frame_hdr_t layout changed");

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq;
    int64_t  ts_us;
} csi_tx_payload_t;

#define CSI_TX_PAYLOAD_MAGIC 0x54495343u
