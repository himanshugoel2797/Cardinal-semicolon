// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cardinal/local_spinlock.h>

#include "virtio.h"
#include "rng.h"

#include "SysPhysicalMemory/phys_mem.h"
#include "SysTimer/timer.h"
#include "SysVirtualMemory/vmem.h"

#define VIRTIO_RNG_TIMEOUT_NS MS(100)

typedef struct
{
    virtio_state_t *common;
    volatile virtq_desc_t *desc;
    volatile virtq_avail_t *avail;
    volatile virtq_used_t *used;
    int qlen;

    uintptr_t buf_phys;
    uint8_t *buf_virt;

    uint8_t pool[VIRTIO_RNG_CHUNK_SIZE];
    size_t pool_len;
    size_t pool_used;

    bool ready;
} virtio_rng_state_t;

static virtio_rng_state_t rng_dev;
static int rng_lock = 0;
static virtio_virtq_cmd_state_t rng_cmds[VIRTIO_RNG_QUEUE_LEN];
static virtio_virtq_cmd_state_t *rng_cmd_ptrs[1] = {rng_cmds};
static int rng_avail_idx[1];
static int rng_used_idx[1];

static void rng_intr_handler(int idx)
{
    (void)idx;
    if (rng_dev.common != NULL && rng_dev.common->isr_cfg != NULL)
        (void)*rng_dev.common->isr_cfg;
}

// Post the single device-writable descriptor, kick queue 0, and wait for a
// bounded used-ring advance. Returns the number of bytes the device wrote, or
// -1 on timeout/error. On timeout the descriptor is still owned by the device,
// so the queue is marked not-ready rather than risking a split-ring desync.
static int rng_pull(void)
{
    if (!rng_dev.ready)
        return -1;

    uint16_t before = rng_dev.used->idx;

    rng_dev.desc[0].addr = (uint64_t)rng_dev.buf_phys;
    rng_dev.desc[0].len = VIRTIO_RNG_CHUNK_SIZE;
    rng_dev.desc[0].flags = VIRTQ_DESC_F_WRITE;
    rng_dev.desc[0].next = 0;

    uint16_t aidx = rng_dev.avail->idx;
    rng_dev.avail->ring[aidx % rng_dev.qlen] = 0;
    __sync_synchronize();
    rng_dev.avail->idx = (uint16_t)(aidx + 1);
    __sync_synchronize();
    virtio_notify(rng_dev.common, 0);

    timer_timeout_t to;
    timer_timeout_start(&to, VIRTIO_RNG_TIMEOUT_NS);
    while (rng_dev.used->idx == before)
    {
        if (timer_timeout_expired(&to))
        {
            DEBUG_PRINT("[VirtioRng] request timeout\r\n");
            rng_dev.ready = false;
            return -1;
        }
        __asm__ volatile("pause");
    }

    __sync_synchronize();
    uint16_t slot = (uint16_t)(before % rng_dev.qlen);
    uint32_t id = rng_dev.used->ring[slot].id;
    uint32_t len = rng_dev.used->ring[slot].len;
    if (id != 0 || len == 0)
    {
        rng_dev.ready = false;
        return -1;
    }
    if (len > VIRTIO_RNG_CHUNK_SIZE)
        len = VIRTIO_RNG_CHUNK_SIZE;

    // The device wrote the entropy into the DMA buffer; copy it into the
    // driver-owned pool that virtio_rng_bytes() drains.
    memcpy(rng_dev.pool, rng_dev.buf_virt, (size_t)len);
    return (int)len;
}

int virtio_rng_bytes(uint8_t *out, size_t n)
{
    local_spinlock_lock(&rng_lock);
    if (!rng_dev.ready)
    {
        local_spinlock_unlock(&rng_lock);
        return -1;
    }
    if (n == 0)
    {
        local_spinlock_unlock(&rng_lock);
        return 0;
    }
    if (out == NULL)
    {
        local_spinlock_unlock(&rng_lock);
        return -1;
    }

    size_t off = 0;
    while (off < n)
    {
        if (rng_dev.pool_used >= rng_dev.pool_len)
        {
            int got = rng_pull();
            if (got <= 0)
            {
                local_spinlock_unlock(&rng_lock);
                return -1;
            }
            rng_dev.pool_len = (size_t)got;
            rng_dev.pool_used = 0;
        }

        size_t avail = rng_dev.pool_len - rng_dev.pool_used;
        size_t want = n - off;
        size_t take = (want < avail) ? want : avail;
        memcpy(out + off, rng_dev.pool + rng_dev.pool_used, take);
        rng_dev.pool_used += take;
        off += take;
    }
    local_spinlock_unlock(&rng_lock);
    return 0;
}

int module_init(void *ecam_addr)
{
    memset(&rng_dev, 0, sizeof(rng_dev));
    memset(rng_cmds, 0, sizeof(rng_cmds));
    rng_lock = 0;
    rng_avail_idx[0] = 0;
    rng_used_idx[0] = 0;

    if (ecam_addr == NULL)
    {
        DEBUG_PRINT("[VirtioRng] no device present\r\n");
        return 0;
    }

    virtio_state_t *common = virtio_initialize(ecam_addr, rng_intr_handler,
                                               rng_cmd_ptrs, rng_avail_idx,
                                               rng_used_idx);
    if (common == NULL)
    {
        DEBUG_PRINT("[VirtioRng] initialize failed\r\n");
        return 0;
    }
    rng_dev.common = common;

    // Only VERSION_1 is useful for virtio-rng; never negotiate anything else.
    uint32_t features1 = virtio_getfeatures(common, 1);
    if ((features1 & 1u) == 0)
    {
        DEBUG_PRINT("[VirtioRng] VIRTIO_F_VERSION_1 not offered\r\n");
        return 0;
    }
    virtio_setfeatures(common, 1, 1u);
    virtio_setfeatures(common, 0, 0);
    if (!virtio_features_ok(common))
    {
        DEBUG_PRINT("[VirtioRng] FEATURES_OK rejected\r\n");
        return 0;
    }

    // Query the device's maximum queue size before configuring the queue.
    // virtio-rng devices typically advertise a tiny queue (QEMU uses 8), and
    // writing a larger queue_size makes the device reject the queue / mark
    // itself broken, so never post more than the device can hold.
    common->common_cfg->queue_select = 0;
    uint16_t max_qlen = common->common_cfg->queue_size;
    if (max_qlen == 0)
    {
        DEBUG_PRINT("[VirtioRng] no request queue\r\n");
        return 0;
    }
    uint16_t qlen = VIRTIO_RNG_QUEUE_LEN;
    if (qlen > max_qlen)
        qlen = max_qlen;
    while (qlen & (uint16_t)(qlen - 1)) // round down to a power of two
        qlen &= (uint16_t)(qlen - 1);
    if (qlen == 0)
    {
        DEBUG_PRINT("[VirtioRng] invalid queue size\r\n");
        return 0;
    }

    void *qbase = virtio_setupqueue(common, 0, qlen);
    if (qbase == NULL)
    {
        DEBUG_PRINT("[VirtioRng] queue setup failed\r\n");
        return 0;
    }

    common->common_cfg->queue_select = 0;
    uint16_t actual_qlen = common->common_cfg->queue_size;
    if (actual_qlen == 0)
    {
        DEBUG_PRINT("[VirtioRng] invalid queue size\r\n");
        return 0;
    }

    uint8_t *base = (uint8_t *)qbase;
    rng_dev.qlen = actual_qlen;
    rng_dev.desc = (volatile virtq_desc_t *)base;
    rng_dev.avail = (volatile virtq_avail_t *)(base +
                                               virtio_queue_avail_offset(actual_qlen));
    rng_dev.used = (volatile virtq_used_t *)(base +
                                             virtio_queue_used_offset(actual_qlen));

    rng_dev.buf_phys = physmem_alloc(0, 0,
                                     physmem_alloc_flags_data |
                                         physmem_alloc_flags_zero,
                                     VIRTIO_RNG_CHUNK_SIZE);
    if (rng_dev.buf_phys == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[VirtioRng] out of memory allocating buffer\r\n");
        return 0;
    }
    rng_dev.buf_virt = (uint8_t *)vmem_phystovirt(
        (intptr_t)rng_dev.buf_phys, VIRTIO_RNG_CHUNK_SIZE,
        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (rng_dev.buf_virt == NULL)
    {
        DEBUG_PRINT("[VirtioRng] failed to map buffer\r\n");
        return 0;
    }
    memset(rng_dev.buf_virt, 0, VIRTIO_RNG_CHUNK_SIZE);

    virtio_driver_ok(common);

    rng_dev.ready = true;
    uint8_t sample[16];
    int rc = virtio_rng_bytes(sample, sizeof(sample));
    if (rc != 0)
    {
        DEBUG_PRINT("[VirtioRng] bring-up read failed\r\n");
        rng_dev.ready = false;
        return 0;
    }

    char nbuf[16];
    DEBUG_PRINT("[VirtioRng] up; read ");
    DEBUG_PRINT(itoa((int)sizeof(sample), nbuf, 10));
    DEBUG_PRINT(" bytes\r\n");
    return 0;
}
