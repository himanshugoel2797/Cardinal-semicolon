/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 * NVMe controller core: queue allocation, admin/I/O command submission with
 * CQ phase-bit polling, IDENTIFY, and PRP-based block read/write.
 *
 * Completion is detected by polling the CQ phase bit (no MSI required), the
 * same "poll is truth" discipline the AHCI driver uses for PxCI. Every wait is
 * bounded by timer_timeout_t; nothing spins unbounded.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <types.h>
#include <cardinal/local_spinlock.h>

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysTimer/timer.h"

#include "nvme.h"

// Allocate a zeroed, page-aligned, physically contiguous DMA region. physmem
// ignores the zero flag today (it discards all flags), so explicitly memset the
// mapped view: the CQ phase-bit protocol REQUIRES every completion slot to start
// at phase 0, otherwise the first poll mistakes stale DMA garbage (phase 1 by
// chance) for a real completion.
static int nvme_dma_alloc(size_t size, uint64_t *phys_out, void **virt_out)
{
    size = ALIGN_UP(size, NVME_PAGE_SIZE);

    uintptr_t phys = physmem_alloc(0, 0,
                                   physmem_alloc_flags_data |
                                       physmem_alloc_flags_zero |
                                       physmem_alloc_flags_32bit,
                                   size);
    if (phys == PHYSMEM_NO_ALLOC)
        return -1;

    void *virt = (void *)vmem_phystovirt((intptr_t)phys, size,
                                         vmem_flags_uncached |
                                             vmem_flags_kernel |
                                             vmem_flags_rw);
    if (virt == NULL)
    {
        physmem_free(phys, size);
        return -1;
    }
    memset(virt, 0, size);

    *phys_out = (uint64_t)phys;
    *virt_out = virt;
    return 0;
}

// Allocate one queue pair (SQ + CQ). Both rings are zeroed; the expected CQ
// phase starts at 1 because the device flips the phase bit to 1 for the first
// completion written into a zeroed CQ.
static int nvme_queue_alloc(nvme_queue_t *q, uint16_t qid, uint16_t depth)
{
    memset(q, 0, sizeof(*q));

    size_t sq_sz = (size_t)depth * NVME_SQE_SIZE;
    size_t cq_sz = (size_t)depth * NVME_CQE_SIZE;

    uint64_t sq_phys = 0, cq_phys = 0;
    void *sq_virt = NULL, *cq_virt = NULL;

    if (nvme_dma_alloc(sq_sz, &sq_phys, &sq_virt) != 0)
        return -1;
    if (nvme_dma_alloc(cq_sz, &cq_phys, &cq_virt) != 0)
    {
        physmem_free((uintptr_t)sq_phys, ALIGN_UP(sq_sz, NVME_PAGE_SIZE));
        return -1;
    }

    q->sq = (volatile uint8_t *)sq_virt;
    q->sq_phys = sq_phys;
    q->cq = (volatile uint8_t *)cq_virt;
    q->cq_phys = cq_phys;
    q->qid = qid;
    q->depth = depth;
    q->tail = 0;
    q->head = 0;
    q->phase = 1;
    return 0;
}

static uint32_t nvme_sq_doorbell(const nvme_ctrl_t *c, uint16_t qid)
{
    uint32_t stride = 4u << c->dstrd;
    return NVME_DOORBELL_BASE + (uint32_t)(2u * qid) * stride;
}

static uint32_t nvme_cq_doorbell(const nvme_ctrl_t *c, uint16_t qid)
{
    uint32_t stride = 4u << c->dstrd;
    return NVME_DOORBELL_BASE + (uint32_t)(2u * qid + 1u) * stride;
}

static int nvme_wait_csts(nvme_ctrl_t *c, int ready, uint64_t timeout_ns)
{
    uint32_t want = ready ? NVME_CSTS_RDY : 0u;
    timer_timeout_t to;
    timer_timeout_start(&to, timeout_ns);

    while ((nvme_mmio_rd32(c->mmio, NVME_REG_CSTS) & NVME_CSTS_RDY) != want)
    {
        if (timer_timeout_expired(&to))
            return -1;
    }
    return 0;
}

static void nvme_queue_free(nvme_queue_t *q)
{
    if (q->sq_phys != 0)
    {
        size_t sq_sz = ALIGN_UP((size_t)q->depth * NVME_SQE_SIZE, NVME_PAGE_SIZE);
        physmem_free((uintptr_t)q->sq_phys, sq_sz);
    }
    if (q->cq_phys != 0)
    {
        size_t cq_sz = ALIGN_UP((size_t)q->depth * NVME_CQE_SIZE, NVME_PAGE_SIZE);
        physmem_free((uintptr_t)q->cq_phys, cq_sz);
    }
    memset(q, 0, sizeof(*q));
}

void nvme_ctrl_free(nvme_ctrl_t *c)
{
    if (c == NULL)
        return;

    if (c->mmio != NULL &&
        (c->admin.sq_phys != 0 || c->io.sq_phys != 0 || c->dma_phys != 0))
    {
        // Stop the controller before releasing rings it may be DMA-ing from.
        uint32_t cc = nvme_mmio_rd32(c->mmio, NVME_REG_CC);
        if (cc & NVME_CC_EN)
        {
            nvme_mmio_wr32(c->mmio, NVME_REG_CC, cc & ~NVME_CC_EN);
            (void)nvme_wait_csts(c, 0, SEC(1));
        }
        nvme_mmio_wr32(c->mmio, NVME_REG_INTMS, 0xFFFFFFFFu);
    }

    nvme_queue_free(&c->admin);
    nvme_queue_free(&c->io);

    if (c->dma_phys != 0)
    {
        size_t dma_sz = ALIGN_UP(c->dma_size, NVME_PAGE_SIZE);
        physmem_free((uintptr_t)c->dma_phys, dma_sz);
        c->dma_phys = 0;
    }
    c->dma_virt = NULL;
    c->dma_size = 0;
    c->failed = 1;
}

// Submit one command on `q`, ring its SQ tail doorbell, then poll the CQ slot
// at head for the expected phase bit, advance/ring the CQ head, and return the
// command status (0 = success).
static int nvme_submit(nvme_ctrl_t *c, nvme_queue_t *q, uint32_t opc,
                       uint32_t nsid, uint64_t prp1, uint64_t prp2,
                       const uint32_t cdw[6])
{
    if (c->failed)
        return -1;

    uint16_t cid = c->next_cid++;
    uint16_t tail = q->tail;

    nvme_sqe_t *sqe = (nvme_sqe_t *)(q->sq + (size_t)tail * NVME_SQE_SIZE);
    memset(sqe, 0, sizeof(*sqe));
    sqe->cdw0 = (opc & 0xFFu) | ((uint32_t)cid << 16);
    sqe->nsid = nsid;
    sqe->prp1 = prp1;
    sqe->prp2 = prp2;
    sqe->cdw10 = cdw[0];
    sqe->cdw11 = cdw[1];
    sqe->cdw12 = cdw[2];
    sqe->cdw13 = cdw[3];
    sqe->cdw14 = cdw[4];
    sqe->cdw15 = cdw[5];
    __sync_synchronize();

    uint16_t next_tail = (uint16_t)((tail + 1u) % q->depth);
    q->tail = next_tail;
    nvme_mmio_wr32(c->mmio, nvme_sq_doorbell(c, q->qid), next_tail);

    volatile nvme_cqe_t *cqe =
        (volatile nvme_cqe_t *)(q->cq + (size_t)q->head * NVME_CQE_SIZE);

    timer_timeout_t to;
    timer_timeout_start(&to, SEC(5));
    while ((cqe->status & 1u) != q->phase)
    {
        if (timer_timeout_expired(&to))
        {
            // The SQ tail has already been advanced and the command is still
            // outstanding; the CQ head/phase can no longer be trusted. Refuse
            // all subsequent commands rather than desync the queues.
            c->failed = 1;
            DEBUG_PRINT("[NVMe] command completion timeout; controller failed\r\n");
            return -1;
        }
    }
    __sync_synchronize();

    uint16_t status = cqe->status;
    uint16_t cid_ret = cqe->cid;

    uint16_t next_head = (uint16_t)((q->head + 1u) % q->depth);
    q->head = next_head;
    if (next_head == 0)
        q->phase ^= 1u;
    nvme_mmio_wr32(c->mmio, nvme_cq_doorbell(c, q->qid), next_head);

    if (cid_ret != cid)
        return -2;
    if ((status >> 1) != 0)
        return -2;
    return 0;
}

static int nvme_admin_cmd_locked(nvme_ctrl_t *c, uint32_t opc, uint32_t nsid,
                                 uint64_t prp1, uint64_t prp2,
                                 const uint32_t cdw[6])
{
    return nvme_submit(c, &c->admin, opc, nsid, prp1, prp2, cdw);
}

static int nvme_admin_cmd(nvme_ctrl_t *c, uint32_t opc, uint32_t nsid,
                          uint64_t prp1, uint64_t prp2, const uint32_t cdw[6])
{
    // Admin and I/O submissions share the rolling CID and controller state;
    // serialize them on the same lock. Callers of nvme_io_cmd already hold it.
    local_spinlock_lock(&c->lock);
    int st = nvme_admin_cmd_locked(c, opc, nsid, prp1, prp2, cdw);
    local_spinlock_unlock(&c->lock);
    return st;
}

static int nvme_io_cmd(nvme_ctrl_t *c, uint32_t opc, uint32_t nsid,
                       uint64_t prp1, uint64_t prp2, const uint32_t cdw[6])
{
    return nvme_submit(c, &c->io, opc, nsid, prp1, prp2, cdw);
}

// CREATE I/O CQ (qid 1), then CREATE I/O SQ (qid 1) pointed at it. PC=1
// (physically contiguous); IEN=0 (poll).
static int nvme_create_io_queues(nvme_ctrl_t *c, uint16_t qid)
{
    uint32_t cdw[6];
    memset(cdw, 0, sizeof(cdw));

    cdw[0] = ((uint32_t)(c->io.depth - 1u) << 16) | (uint32_t)qid;
    cdw[1] = 0x1u; // PC=1, IEN=0
    int st = nvme_admin_cmd(c, NVME_AOP_CREATE_CQ, 0, c->io.cq_phys, 0, cdw);
    if (st != 0)
    {
        DEBUG_PRINT("[NVMe] CREATE IO CQ failed\r\n");
        return st;
    }

    memset(cdw, 0, sizeof(cdw));
    cdw[0] = ((uint32_t)(c->io.depth - 1u) << 16) | (uint32_t)qid;
    cdw[1] = 0x1u | ((uint32_t)qid << 16); // PC=1, CQID=qid
    st = nvme_admin_cmd(c, NVME_AOP_CREATE_SQ, 0, c->io.sq_phys, 0, cdw);
    if (st != 0)
    {
        DEBUG_PRINT("[NVMe] CREATE IO SQ failed\r\n");
        return st;
    }
    return 0;
}

int nvme_ctrl_init(nvme_ctrl_t *c, volatile uint8_t *mmio, uint32_t *nn_out)
{
    if (c == NULL || mmio == NULL || nn_out == NULL)
        return -1;

    memset(c, 0, sizeof(*c));
    c->mmio = mmio;
    c->lock = 0;

    uint32_t cap_lo = nvme_mmio_rd32(mmio, NVME_REG_CAP);
    uint32_t cap_hi = nvme_mmio_rd32(mmio, NVME_REG_CAP + 4u);
    if (cap_lo == 0xFFFFFFFFu || cap_hi == 0xFFFFFFFFu)
    {
        DEBUG_PRINT("[NVMe] controller not responding (CAP all-ones)\r\n");
        return -1;
    }

    uint32_t mqes = cap_lo & 0xFFFFu; // max queue entries supported - 1
    c->dstrd = cap_hi & 0xFu;         // doorbell stride: 4 << DSTRD

    // The driver uses 4 KiB pages (MPS=0 in CC). Reject controllers whose
    // minimum supported memory page size is larger than that.
    uint32_t mpsmin = (cap_hi >> 16) & 0xFu;
    uint32_t mpsmax = (cap_hi >> 20) & 0xFu;
    if (mpsmin > 0u || mpsmin > mpsmax)
    {
        DEBUG_PRINT("[NVMe] unsupported minimum memory page size\r\n");
        return -1;
    }

    // Polling driver: mask all interrupt vectors at the controller so it can
    // never raise an INTx/MSI storm.
    nvme_mmio_wr32(mmio, NVME_REG_INTMS, 0xFFFFFFFFu);

    uint32_t depth = NVME_QUEUE_DEPTH;
    uint32_t max_entries = mqes + 1u;
    if (depth > max_entries)
        depth = max_entries;
    if (depth < 2u)
    {
        DEBUG_PRINT("[NVMe] unsupported queue depth\r\n");
        return -1;
    }

    if (nvme_queue_alloc(&c->admin, 0, (uint16_t)depth) != 0)
    {
        DEBUG_PRINT("[NVMe] out of memory allocating admin queues\r\n");
        goto fail;
    }
    if (nvme_queue_alloc(&c->io, 1, (uint16_t)depth) != 0)
    {
        DEBUG_PRINT("[NVMe] out of memory allocating I/O queues\r\n");
        goto fail;
    }

    c->dma_size = NVME_MAX_TRANSFER;
    if (nvme_dma_alloc(c->dma_size, &c->dma_phys, (void **)&c->dma_virt) != 0)
    {
        DEBUG_PRINT("[NVMe] out of memory allocating DMA buffer\r\n");
        goto fail;
    }

    // Disable the controller (CC.EN = 0) and wait for CSTS.RDY to clear.
    uint32_t cc = nvme_mmio_rd32(mmio, NVME_REG_CC);
    nvme_mmio_wr32(mmio, NVME_REG_CC, cc & ~NVME_CC_EN);
    if (nvme_wait_csts(c, 0, SEC(2)) != 0)
    {
        DEBUG_PRINT("[NVMe] controller disable timeout\r\n");
        goto fail;
    }

    // Program the admin queue attributes and base addresses while disabled.
    uint32_t aq_mask = (uint32_t)(depth - 1u) & 0xFFFu;
    nvme_mmio_wr32(mmio, NVME_REG_AQA, aq_mask | (aq_mask << 16));
    nvme_mmio_wr64(mmio, NVME_REG_ASQ, c->admin.sq_phys);
    nvme_mmio_wr64(mmio, NVME_REG_ACQ, c->admin.cq_phys);
    __sync_synchronize();

    // Enable: CSS=0 (NVM), MPS=0 (4 KiB pages), IOSQES=6 (64 B SQE),
    // IOCQES=4 (16 B CQE), EN=1.
    cc = NVME_CC_EN | NVME_CC_IOSQES_64B | NVME_CC_IOCQES_16B;
    nvme_mmio_wr32(mmio, NVME_REG_CC, cc);
    if (nvme_wait_csts(c, 1, SEC(5)) != 0)
    {
        DEBUG_PRINT("[NVMe] controller enable (RDY) timeout\r\n");
        goto fail;
    }

    // IDENTIFY CONTROLLER (CNS=1, NSID=0) to learn the namespace count.
    memset(c->dma_virt, 0, NVME_PAGE_SIZE);
    uint32_t cdw[6];
    memset(cdw, 0, sizeof(cdw));
    cdw[0] = NVME_ID_CNS_CONTROLLER;
    int st = nvme_admin_cmd(c, NVME_AOP_IDENTIFY, 0, c->dma_phys, 0, cdw);
    if (st != 0)
    {
        DEBUG_PRINT("[NVMe] IDENTIFY controller failed\r\n");
        goto fail;
    }

    uint32_t nn = 0;
    memcpy(&nn, c->dma_virt + NVME_ID_CTRL_NN_OFFSET, sizeof(nn));

    // Create the I/O queue pair if there is anything to talk to.
    if (nn != 0)
    {
        st = nvme_create_io_queues(c, 1);
        if (st != 0)
            goto fail;
    }

    *nn_out = nn;
    return 0;

fail:
    nvme_ctrl_free(c);
    return -1;
}

int nvme_ctrl_identify_ns(nvme_ctrl_t *c, uint32_t nsid, uint64_t *nsze_out,
                          uint32_t *block_size_out)
{
    if (c == NULL || nsze_out == NULL || block_size_out == NULL)
        return -1;

    // The shared DMA bounce buffer is also used by I/O commands; hold c->lock
    // across the entire identify (submission + parsing) so a concurrent read or
    // write cannot clobber it between the command completing and us reading it.
    local_spinlock_lock(&c->lock);
    if (c->dma_virt == NULL || c->failed)
    {
        local_spinlock_unlock(&c->lock);
        return -1;
    }

    memset(c->dma_virt, 0, NVME_PAGE_SIZE);
    uint32_t cdw[6];
    memset(cdw, 0, sizeof(cdw));
    cdw[0] = NVME_ID_CNS_NAMESPACE;

    int st = nvme_admin_cmd_locked(c, NVME_AOP_IDENTIFY, nsid, c->dma_phys, 0,
                                   cdw);
    if (st != 0)
    {
        local_spinlock_unlock(&c->lock);
        return st;
    }

    uint64_t nsze = 0;
    memcpy(&nsze, c->dma_virt + NVME_ID_NS_NSZE_OFFSET, sizeof(nsze));
    if (nsze == 0)
    {
        // Inactive namespace (e.g. probing nsid 2..NN when only nsid 1 exists).
        *nsze_out = 0;
        *block_size_out = 512u;
        local_spinlock_unlock(&c->lock);
        return 0;
    }

    uint8_t nlbaf = c->dma_virt[NVME_ID_NS_NLBAF_OFFSET];
    uint8_t flbas = c->dma_virt[NVME_ID_NS_FLBAS_OFFSET] & 0x0Fu;
    if (flbas > nlbaf)
    {
        DEBUG_PRINT("[NVMe] namespace FLBAS out of range\r\n");
        local_spinlock_unlock(&c->lock);
        return -1;
    }

    uint32_t lbaf = 0;
    memcpy(&lbaf, c->dma_virt + NVME_ID_NS_LBAF_OFFSET + (uint32_t)flbas * 4u,
           sizeof(lbaf));
    uint32_t lbads = (lbaf >> 16) & 0xFFu;
    if (lbads < 9u || lbads > 16u)
    {
        DEBUG_PRINT("[NVMe] namespace LBA size unsupported\r\n");
        local_spinlock_unlock(&c->lock);
        return -1;
    }

    *nsze_out = nsze;
    *block_size_out = 1u << lbads;
    local_spinlock_unlock(&c->lock);
    return 0;
}

int nvme_io_rw(nvme_ctrl_t *c, uint32_t nsid, int write, uint64_t lba,
               uint32_t count, uint32_t block_size, void *buf)
{
    if (c == NULL || buf == NULL)
        return -1;
    if (count == 0)
        return 0;
    if (block_size < 512u || block_size > NVME_MAX_TRANSFER)
        return -1;

    uint32_t max_sectors = NVME_MAX_TRANSFER / block_size;
    if (max_sectors == 0)
        return -1;

    uint8_t *ptr = (uint8_t *)buf;
    int ret = 0;

    local_spinlock_lock(&c->lock);
    if (c->failed || c->dma_virt == NULL)
    {
        local_spinlock_unlock(&c->lock);
        return -1;
    }
    while (count > 0)
    {
        uint32_t chunk = count > max_sectors ? max_sectors : count;
        size_t len = (size_t)chunk * block_size;

        if (write)
            memcpy(c->dma_virt, ptr, len);

        // Shared bounce buffer is page-aligned, so PRP1 is the first page and
        // PRP2 (if the transfer spans into a second page) is the next page.
        uint64_t prp1 = c->dma_phys;
        uint64_t prp2 = (len > NVME_PAGE_SIZE) ? (c->dma_phys + NVME_PAGE_SIZE) : 0;

        uint32_t cdw[6];
        memset(cdw, 0, sizeof(cdw));
        cdw[0] = (uint32_t)(lba & 0xFFFFFFFFu);         // SLBA low
        cdw[1] = (uint32_t)((lba >> 32) & 0xFFFFFFFFu); // SLBA high
        cdw[2] = (chunk - 1u) & 0xFFFFu;                // NLB (0-based)

        int st = nvme_io_cmd(c, write ? NVME_OP_WRITE : NVME_OP_READ, nsid,
                             prp1, prp2, cdw);
        if (st != 0)
        {
            ret = -1;
            break;
        }

        if (!write)
            memcpy(ptr, c->dma_virt, len);

        lba += chunk;
        count -= chunk;
        ptr += len;
    }
    local_spinlock_unlock(&c->lock);

    return ret;
}
