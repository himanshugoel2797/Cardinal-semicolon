/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 * virtio-blk: block-storage driver on top of the shared virtio transport.
 * Ported from the June Lisp driver (lisp/drivers/virtio-blk.clp).
 *
 * A single request virtqueue with a fixed 3-descriptor chain
 * (header -> data -> status). Requests are issued synchronously and the used
 * ring is polled with a bounded timeout, so no poll task is required. The
 * block device is registered with CoreStorage.
 */

#include <stdlib.h>
#include <string.h>
#include <types.h>
#include <cardinal/local_spinlock.h>

#include "virtio.h"
#include "virtio_blk.h"

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysTimer/timer.h"

#include "CoreStorage/storage.h"

static virtio_blk_device_t device;

static void u64_to_dec(uint64_t v, char *out)
{
    char tmp[21];
    int n = 0;
    if (v == 0)
    {
        out[0] = '0';
        out[1] = '\0';
        return;
    }
    while (v != 0)
    {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    int i = 0;
    while (n > 0)
        out[i++] = tmp[--n];
    out[i] = '\0';
}

static void blk_intr_handler(int idx)
{
    (void)idx;
    // We poll the used ring; reading the ISR acknowledges/clears the interrupt
    // so the device can raise a future one.
    if (device.vstate != NULL && device.vstate->isr_cfg != NULL)
        (void)*device.vstate->isr_cfg;
}

// Issue one request (1..VIRTIO_BLK_MAX_SECTORS sectors). Caller holds
// device.lock and has prepared/consumed the data buffer as appropriate.
static int blk_request(uint32_t type, uint64_t lba, uint32_t count)
{
    if (device.failed)
        return -1;
    if (count == 0 || count > VIRTIO_BLK_MAX_SECTORS)
        return -1;
    if (lba + count < lba || lba + count > device.capacity)
        return -1;

    uint8_t *dma = (uint8_t *)device.dma_virt;
    volatile virtio_blk_req_hdr_t *hdr = (volatile virtio_blk_req_hdr_t *)(dma + VIRTIO_BLK_DMA_HDR_OFF);
    volatile uint8_t *status = (volatile uint8_t *)(dma + VIRTIO_BLK_DMA_STAT_OFF);

    hdr->type = type;
    hdr->reserved = 0;
    hdr->sector = lba;
    *status = 0xFF;  // poison; device overwrites with 0/1/2

    uintptr_t hdr_phys = device.dma_phys + VIRTIO_BLK_DMA_HDR_OFF;
    uintptr_t data_phys = device.dma_phys + VIRTIO_BLK_DMA_DATA_OFF;
    uintptr_t stat_phys = device.dma_phys + VIRTIO_BLK_DMA_STAT_OFF;

    virtq_desc_t *descs = device.descs;
    descs[0].addr = hdr_phys;
    descs[0].len = VIRTIO_BLK_HDR_LEN;
    descs[0].flags = VIRTQ_DESC_F_NEXT;
    descs[0].next = 1;

    descs[1].addr = data_phys;
    descs[1].len = count * VIRTIO_BLK_SECTOR_SIZE;
    descs[1].flags = VIRTQ_DESC_F_NEXT | ((type == VIRTIO_BLK_T_IN) ? VIRTQ_DESC_F_WRITE : 0);
    descs[1].next = 2;

    descs[2].addr = stat_phys;
    descs[2].len = 1;
    descs[2].flags = VIRTQ_DESC_F_WRITE;
    descs[2].next = 0;

    __sync_synchronize();

    virtq_avail_t *avail = device.avail;
    uint16_t aidx = avail->idx;
    avail->ring[aidx % device.q_len] = 0;
    __sync_synchronize();
    avail->idx = (uint16_t)(aidx + 1);
    __sync_synchronize();

    virtio_notify(device.vstate, 0);

    virtq_used_t *used = device.used;
    uint16_t last = device.last_used_idx;
    timer_timeout_t to;
    timer_timeout_start(&to, SEC(2));
    while (used->idx == last)
    {
        if (timer_timeout_expired(&to))
        {
            device.failed = true;
            DEBUG_PRINT("[VirtioBlk] request timed out\r\n");
            return -1;
        }
        __asm__ volatile("pause");
    }

    __sync_synchronize();
    device.last_used_idx = used->idx;

    if (device.vstate->isr_cfg != NULL)
        (void)*device.vstate->isr_cfg;

    return (*status == VIRTIO_BLK_S_OK) ? 0 : -1;
}

static int vblk_read(void *state, uint64_t lba, uint32_t count, void *buf)
{
    virtio_blk_device_t *dev = (virtio_blk_device_t *)state;
    if (dev == NULL || (buf == NULL && count != 0))
        return -1;
    if (count == 0)
        return 0;
    if (lba + count < lba || lba + count > dev->capacity)
        return -1;

    uint8_t *out = (uint8_t *)buf;
    int ret = 0;

    local_spinlock_lock(&dev->lock);
    while (count > 0)
    {
        uint32_t chunk = count > VIRTIO_BLK_MAX_SECTORS ? VIRTIO_BLK_MAX_SECTORS : count;
        if (blk_request(VIRTIO_BLK_T_IN, lba, chunk) != 0)
        {
            ret = -1;
            break;
        }
        __sync_synchronize();
        memcpy(out, (uint8_t *)dev->dma_virt + VIRTIO_BLK_DMA_DATA_OFF,
               (size_t)chunk * VIRTIO_BLK_SECTOR_SIZE);
        out += (size_t)chunk * VIRTIO_BLK_SECTOR_SIZE;
        lba += chunk;
        count -= chunk;
    }
    local_spinlock_unlock(&dev->lock);
    return ret;
}

static int vblk_write(void *state, uint64_t lba, uint32_t count, const void *buf)
{
    virtio_blk_device_t *dev = (virtio_blk_device_t *)state;
    if (dev == NULL || (buf == NULL && count != 0))
        return -1;
    if (count == 0)
        return 0;
    if (lba + count < lba || lba + count > dev->capacity)
        return -1;

    const uint8_t *in = (const uint8_t *)buf;
    int ret = 0;

    local_spinlock_lock(&dev->lock);
    while (count > 0)
    {
        uint32_t chunk = count > VIRTIO_BLK_MAX_SECTORS ? VIRTIO_BLK_MAX_SECTORS : count;
        memcpy((uint8_t *)dev->dma_virt + VIRTIO_BLK_DMA_DATA_OFF, in,
               (size_t)chunk * VIRTIO_BLK_SECTOR_SIZE);
        __sync_synchronize();
        if (blk_request(VIRTIO_BLK_T_OUT, lba, chunk) != 0)
        {
            ret = -1;
            break;
        }
        in += (size_t)chunk * VIRTIO_BLK_SECTOR_SIZE;
        lba += chunk;
        count -= chunk;
    }
    local_spinlock_unlock(&dev->lock);
    return ret;
}

int module_init(void *ecam_addr)
{
    memset(&device, 0, sizeof(device));
    device.lock = 0;
    device.block_size = VIRTIO_BLK_SECTOR_SIZE;

    if (ecam_addr == NULL)
    {
        DEBUG_PRINT("[VirtioBlk] no device present\r\n");
        return 0;
    }

    device.qstate[0] = NULL;
    device.avail_idx[0] = 0;
    device.used_idx[0] = 0;

    device.vstate = virtio_initialize(ecam_addr, blk_intr_handler,
                                      device.qstate, device.avail_idx, device.used_idx);
    if (device.vstate == NULL)
    {
        DEBUG_PRINT("[VirtioBlk] virtio transport initialization failed\r\n");
        return 0;
    }

    // Negotiate VIRTIO_F_VERSION_1 (high feature word bit 0) if the device
    // offers it; leave the low feature word at zero.
    uint32_t features_hi = virtio_getfeatures(device.vstate, 1);
    bool version_1 = (features_hi & VIRTIO_BLK_F_VERSION_1_HI) != 0;
    virtio_setfeatures(device.vstate, 1, version_1 ? VIRTIO_BLK_F_VERSION_1_HI : 0);
    virtio_setfeatures(device.vstate, 0, 0);

    if (!virtio_features_ok(device.vstate))
    {
        DEBUG_PRINT("[VirtioBlk] device rejected FEATURES_OK\r\n");
        return 0;
    }

    // Set up the single request queue.
    device.q_len = VIRTIO_BLK_QUEUE_LEN;
    void *queue = virtio_setupqueue(device.vstate, 0, VIRTIO_BLK_QUEUE_LEN);
    if (queue == NULL)
    {
        DEBUG_PRINT("[VirtioBlk] no request queue\r\n");
        return 0;
    }

    uint8_t *qbase = (uint8_t *)queue;
    size_t qlen = VIRTIO_BLK_QUEUE_LEN;
    device.descs = (virtq_desc_t *)qbase;
    device.avail = (virtq_avail_t *)(qbase + 16 * qlen);
    device.used = (virtq_used_t *)(qbase + 16 * qlen + 6 + 2 * qlen);
    device.last_used_idx = 0;

    // Capacity is a u64 sector count at device-config offset 0.
    volatile uint8_t *devcfg = (volatile uint8_t *)device.vstate->dev_cfg;
    if (devcfg == NULL)
    {
        DEBUG_PRINT("[VirtioBlk] missing device config\r\n");
        return 0;
    }
    uint32_t cap_lo = (uint32_t)devcfg[0] | ((uint32_t)devcfg[1] << 8) |
                      ((uint32_t)devcfg[2] << 16) | ((uint32_t)devcfg[3] << 24);
    uint32_t cap_hi = (uint32_t)devcfg[4] | ((uint32_t)devcfg[5] << 8) |
                      ((uint32_t)devcfg[6] << 16) | ((uint32_t)devcfg[7] << 24);
    device.capacity = ((uint64_t)cap_hi << 32) | (uint64_t)cap_lo;

    if (device.capacity == 0)
    {
        DEBUG_PRINT("[VirtioBlk] no usable capacity; not registering\r\n");
        return 0;
    }

    char capbuf[24];
    u64_to_dec(device.capacity, capbuf);
    DEBUG_PRINT("[VirtioBlk] capacity: ");
    DEBUG_PRINT(capbuf);
    DEBUG_PRINT(" sectors\r\n");

    // One shared 32-bit DMA region for header, data and status.
    uintptr_t dma_phys = physmem_alloc(0, 0,
                                       physmem_alloc_flags_32bit |
                                           physmem_alloc_flags_zero |
                                           physmem_alloc_flags_data,
                                       VIRTIO_BLK_DMA_SIZE);
    if (dma_phys == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[VirtioBlk] out of memory allocating DMA buffer\r\n");
        return 0;
    }
    device.dma_phys = dma_phys;
    device.dma_virt = (void *)vmem_phystovirt((intptr_t)dma_phys, VIRTIO_BLK_DMA_SIZE,
                                               vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (device.dma_virt == NULL)
    {
        DEBUG_PRINT("[VirtioBlk] failed to map DMA buffer\r\n");
        return 0;
    }
    memset(device.dma_virt, 0, VIRTIO_BLK_DMA_SIZE);

    virtio_driver_ok(device.vstate);

    storage_blockdev_t bd;
    memset(&bd, 0, sizeof(bd));
    memcpy(bd.name, "vblk0", sizeof("vblk0"));
    bd.state = &device;
    bd.block_size = VIRTIO_BLK_SECTOR_SIZE;
    bd.block_count = device.capacity;
    bd.read = vblk_read;
    bd.write = vblk_write;

    if (storage_register_blockdev(&bd, &device.storage_handle) != 0)
    {
        DEBUG_PRINT("[VirtioBlk] failed to register with CoreStorage\r\n");
        return 0;
    }

    DEBUG_PRINT("[VirtioBlk] registered vblk0 with CoreStorage\r\n");
    return 0;
}
