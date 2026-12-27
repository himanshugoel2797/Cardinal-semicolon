// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_SEMI_VIRTIO_BLK_H
#define CARDINAL_SEMI_VIRTIO_BLK_H

#include <stdint.h>
#include <stdbool.h>

#include "virtio.h"

// Single request virtqueue. A request is a 3-descriptor chain (header/data/status)
// and is completed synchronously before the next one is submitted, so a small
// queue is plenty.
#define VIRTIO_BLK_QUEUE_LEN 16

// Request types (virtio-blk spec).
#define VIRTIO_BLK_T_IN 0   // read from device
#define VIRTIO_BLK_T_OUT 1  // write to device

// Device-written status byte values.
#define VIRTIO_BLK_S_OK 0
#define VIRTIO_BLK_S_IOERR 1
#define VIRTIO_BLK_S_UNSUPP 2

#define VIRTIO_BLK_SECTOR_SIZE 512
#define VIRTIO_BLK_HDR_LEN 16
#define VIRTIO_BLK_MAX_SECTORS 8

// High feature word (feature select 1) bit 0: VIRTIO_F_VERSION_1.
#define VIRTIO_BLK_F_VERSION_1_HI (1u << 0)

// On-the-wire request header (little-endian fields).
typedef struct PACKED
{
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} virtio_blk_req_hdr_t;

// DMA buffer layout: [16-byte header][8*512 data][status byte + padding].
#define VIRTIO_BLK_DMA_HDR_OFF 0
#define VIRTIO_BLK_DMA_DATA_OFF VIRTIO_BLK_HDR_LEN
#define VIRTIO_BLK_DMA_STAT_OFF (VIRTIO_BLK_DMA_DATA_OFF + VIRTIO_BLK_MAX_SECTORS * VIRTIO_BLK_SECTOR_SIZE)
#define VIRTIO_BLK_DMA_SIZE (VIRTIO_BLK_DMA_STAT_OFF + 16)

typedef struct
{
    virtio_state_t *vstate;

    // Request queue (queue 0) rings, carved out of the buffer returned by
    // virtio_setupqueue().
    uint16_t q_len;
    virtq_desc_t *descs;
    virtq_avail_t *avail;
    virtq_used_t *used;
    uint16_t last_used_idx;

    // State arrays handed to virtio_initialize(); unused by this driver's
    // direct descriptor path but required by the common transport signature.
    virtio_virtq_cmd_state_t *qstate[1];
    int avail_idx[1];
    int used_idx[1];

    // Shared DMA region (32-bit physical) for header, data and status.
    void *dma_virt;
    uintptr_t dma_phys;

    uint64_t capacity;  // in 512-byte sectors
    uint32_t block_size;

    int lock;  // serialises the single request queue / DMA buffer
    bool failed;
    void *storage_handle;
} virtio_blk_device_t;

#endif
