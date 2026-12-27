// Copyright (c) 2018 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_SEMI_VIRTIO_NET_H
#define CARDINAL_SEMI_VIRTIO_NET_H

#include "virtio.h"

#define VIRTIO_NET_QUEUE_CNT 2
#define VIRTIO_NET_QUEUE_LEN 256

#define VIRTIO_NET_F_CSUM (1 << 0)
#define VIRTIO_NET_F_MAC (1 << 5)
#define VIRTIO_NET_F_STATUS (1 << 16)

#define VIRTIO_NET_Q_RX 0
#define VIRTIO_NET_Q_TX 1

#define VIRTIO_NET_S_LINK_UP 1
typedef struct {
    uint8_t mac[6];
    uint16_t status;
    uint16_t virtq_pairs;
} virtio_net_cfg_t;

typedef struct {
#define VIRTIO_NET_HDR_F_NEEDS_CSUM 1
    uint8_t flags;
#define VIRTIO_NET_GSO_NONE 0
#define VIRTIO_NET_GSO_TCPV4 1
#define VIRTIO_NET_GSO_UDP 3
#define VIRTIO_NET_GSO_TCPV6 4
#define VIRTIO_NET_GSO_ECN 0x80
    uint8_t gso_type;
    uint16_t hdr_len;
    uint16_t gso_sz;
    uint16_t csum_start;
    uint16_t csum_offset;
    // Present whenever VIRTIO_F_VERSION_1 (modern) or VIRTIO_NET_F_MRG_RXBUF is
    // negotiated -- which virtio_common always does for a modern device (1af4:1041,
    // QEMU's virtio-net-pci). Without this field the header is 10 bytes instead of
    // 12, so the device consumes the first 2 bytes of every tx frame as header
    // (and the driver mis-locates the rx frame by 2 bytes). Confirmed via packet
    // capture: tx frames arrived shifted left by 2 bytes.
    uint16_t num_buffers;
} PACKED virtio_net_cmd_hdr_t;

typedef struct {
    virtio_state_t *common_state;
    virtio_net_cfg_t *cfg;

    void *handle;

    virtio_virtq_cmd_state_t *qstate[VIRTIO_NET_QUEUE_CNT];
    int avail_idx[VIRTIO_NET_QUEUE_CNT];
    int used_idx[VIRTIO_NET_QUEUE_CNT];
    bool checksum_offload;
    bool status_feature;
    bool ready;

    uint16_t rx_qlen;
    uint16_t tx_qlen;
    virtq_desc_t *rx_desc;
    virtq_avail_t *rx_avail;
    virtq_avail_t *tx_avail;

    int tx_lock;

    uintptr_t rx_buf_phys;
    size_t rx_buf_size;
    uint8_t *rx_buf_virt;

    uintptr_t tx_buf_phys;
    size_t tx_buf_size;
    uint8_t *tx_buf_virt;
} virtio_net_driver_state_t;

#endif
