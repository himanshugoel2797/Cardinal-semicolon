// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT
//
// NVMe (NVM Express) PCIe block-storage controller definitions and internal
// driver API. C port of the June Lisp NVMe driver (lisp/drivers/nvme.clp).

#ifndef CARDINAL_DRIVERS_NVME_H
#define CARDINAL_DRIVERS_NVME_H

#include <stdint.h>
#include <stddef.h>
#include <types.h>

// ============================================================================
// Controller register layout (BAR0).
// ============================================================================
#define NVME_REG_CAP 0x00u
#define NVME_REG_VS 0x08u
#define NVME_REG_INTMS 0x0Cu
#define NVME_REG_INTMC 0x10u
#define NVME_REG_CC 0x14u
#define NVME_REG_CSTS 0x1Cu
#define NVME_REG_AQA 0x24u
#define NVME_REG_ASQ 0x28u
#define NVME_REG_ACQ 0x30u
#define NVME_DOORBELL_BASE 0x1000u

#define NVME_CC_EN (1u << 0)
#define NVME_CC_IOSQES_SHIFT 16u
#define NVME_CC_IOCQES_SHIFT 20u
#define NVME_CC_IOSQES_64B (6u << NVME_CC_IOSQES_SHIFT)
#define NVME_CC_IOCQES_16B (4u << NVME_CC_IOCQES_SHIFT)
#define NVME_CSTS_RDY (1u << 0)

// ============================================================================
// Command opcodes.
// ============================================================================
#define NVME_AOP_CREATE_SQ 0x01u
#define NVME_AOP_CREATE_CQ 0x05u
#define NVME_AOP_IDENTIFY 0x06u
#define NVME_OP_WRITE 0x01u
#define NVME_OP_READ 0x02u

// Identify CNS values (CDW10 bits 7:0).
#define NVME_ID_CNS_NAMESPACE 0x00u
#define NVME_ID_CNS_CONTROLLER 0x01u

// ============================================================================
// Queue / transfer geometry.
// ============================================================================
#define NVME_SQE_SIZE 64u
#define NVME_CQE_SIZE 16u
#define NVME_QUEUE_DEPTH 4u

#define NVME_PAGE_SIZE 4096u
#define NVME_MAX_TRANSFER (2u * NVME_PAGE_SIZE) // PRP1 + PRP2 cover 2 pages
#define NVME_MAX_NAMESPACES 32u

// Identify data structure field offsets.
#define NVME_ID_CTRL_NN_OFFSET 516u // Number of Namespaces (u32)
#define NVME_ID_NS_NSZE_OFFSET 0u   // Namespace Size in logical blocks (u64)
#define NVME_ID_NS_NLBAF_OFFSET 25u // Number of LBA Formats (0-based, u8)
#define NVME_ID_NS_FLBAS_OFFSET 26u // Formatted LBA Size (u8)
#define NVME_ID_NS_LBAF_OFFSET 128u // LBA Format list (u32 each)

// ============================================================================
// MMIO helpers.
// ============================================================================
static inline uint32_t nvme_mmio_rd32(volatile uint8_t *base, uint32_t off)
{
    return *(volatile uint32_t *)(base + off);
}

static inline void nvme_mmio_wr32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(base + off) = val;
}

// Write a 64-bit register as two 32-bit halves (low then high); some NVMe
// controllers require/are happiest with 32-bit accesses to the 64-bit regs.
static inline void nvme_mmio_wr64(volatile uint8_t *base, uint32_t off, uint64_t val)
{
    nvme_mmio_wr32(base, off, (uint32_t)(val & 0xFFFFFFFFu));
    nvme_mmio_wr32(base, off + 4u, (uint32_t)(val >> 32));
}

// ============================================================================
// Submission / Completion Queue Entries (NVMe 1.x common command format).
// ============================================================================
typedef struct PACKED
{
    uint32_t cdw0; // opcode 7:0, fuse 9:8, psdt 15:14, cid 31:16
    uint32_t nsid;
    uint32_t cdw2;
    uint32_t cdw3;
    uint64_t mptr; // metadata pointer (unused)
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} nvme_sqe_t;

typedef struct PACKED
{
    uint32_t result; // command-specific
    uint32_t rsvd;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status; // bit0 = phase, bits 15:1 = status field (0 = success)
} nvme_cqe_t;

// One queue pair (SQ + CQ) in host memory.
typedef struct
{
    volatile uint8_t *sq;
    uint64_t sq_phys;
    volatile uint8_t *cq;
    uint64_t cq_phys;
    uint16_t qid;
    uint16_t depth;
    uint16_t tail;
    uint16_t head;
    uint16_t phase; // expected CQ phase; starts at 1 (CQ memory is zeroed)
} nvme_queue_t;

// Controller state. A single SQ entry is in flight at a time; io_rw()
// serialises through `lock`.
typedef struct
{
    volatile uint8_t *mmio;
    uint32_t dstrd;
    uint16_t next_cid;
    nvme_queue_t admin;
    nvme_queue_t io;
    uint8_t *dma_virt; // shared bounce buffer, 2 pages, page-aligned
    uint64_t dma_phys;
    size_t dma_size;
    int failed; // set on command timeout; controller refuses further commands
    int lock;
} nvme_ctrl_t;

// ============================================================================
// Controller / command API (nvme.c).
// ============================================================================
// Reset, program admin queues, enable, IDENTIFY controller, create the I/O
// queue pair. Returns 0 on success and writes the controller's NN to *nn_out.
// On failure all queues/buffers are released and the controller is disabled.
int nvme_ctrl_init(nvme_ctrl_t *c, volatile uint8_t *mmio, uint32_t *nn_out);

// Disable the controller and release all queues and DMA buffers owned by `c`.
void nvme_ctrl_free(nvme_ctrl_t *c);

// IDENTIFY NAMESPACE for `nsid`; returns NSZE and the selected block size.
int nvme_ctrl_identify_ns(nvme_ctrl_t *c, uint32_t nsid, uint64_t *nsze_out,
                          uint32_t *block_size_out);

// Chunked read/write through the I/O queue pair using the shared bounce buffer
// and PRP1/PRP2 (up to 2 pages per command). Serialised by c->lock.
int nvme_io_rw(nvme_ctrl_t *c, uint32_t nsid, int write, uint64_t lba,
               uint32_t count, uint32_t block_size, void *buf);

#endif
