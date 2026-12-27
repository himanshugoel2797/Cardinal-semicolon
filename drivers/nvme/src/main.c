/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 * NVMe PCIe block-storage driver entry point: PCI setup, controller bring-up,
 * namespace enumeration, and CoreStorage block-device registration.
 */

#include <types.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <cardinal/local_spinlock.h>

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysTimer/timer.h"
#include "pci/pci.h"
#include "pci/pci_alloc.h"
#include "CoreStorage/storage.h"

#include "nvme.h"

#define NVME_MMIO_SIZE KiB(16)

// One namespace as exposed to CoreStorage.
typedef struct
{
    nvme_ctrl_t *ctrl;
    uint32_t nsid;
    uint32_t block_size;
    uint64_t block_count;
    uint32_t max_sectors;
    char name[32];
    void *storage_handle;
} nvme_namespace_t;

// Scratch buffer for the block-0 smoke read (kept out of the shared DMA
// bounce buffer so memcpy never aliases).
static uint8_t smoke_buf[NVME_MAX_TRANSFER];

// Bring the device to PCI power state D0. An NVMe controller firmware left in
// D3hot has dead BARs until the PMCSR PowerState bits are cleared. Walk the
// capability list to the Power-Management capability (ID 0x01) and clear the
// low two bits; spec requires up to 10ms to settle.
static void power_on_d0(pci_config_t *device)
{
    uint8_t ptr = device->capabilitiesPtr;
    int guard = 0;
    while (ptr != 0 && guard++ < 48)
    {
        pci_cap_header_t *cap = (pci_cap_header_t *)((uint8_t *)device + ptr);
        if (cap->capID == pci_cap_pwm)
        {
            volatile uint16_t *pmcsr =
                (volatile uint16_t *)((uint8_t *)device + ptr + 4);
            uint16_t v = *pmcsr;
            if (v & 0x3u)
            {
                DEBUG_PRINT("[NVMe] waking device D3->D0\r\n");
                *pmcsr = (uint16_t)(v & ~0x3u);
                timer_busywait_ns(MS(10));
            }
            return;
        }
        ptr = cap->nextPtr;
    }
}

static void append_str(char *dst, size_t cap, const char *src)
{
    size_t len = strlen(dst);
    if (len + 1 >= cap)
        return;
    strncat(dst, src, cap - len - 1);
}

static void build_ns_name(char *dst, size_t cap, uint32_t ctrl_idx, uint32_t nsid)
{
    char num[16];
    dst[0] = 0;
    append_str(dst, cap, "nvme");
    append_str(dst, cap, itoa((int)ctrl_idx, num, 10));
    append_str(dst, cap, "n");
    append_str(dst, cap, itoa((int)nsid, num, 10));
}

static void log_u64(const char *label, uint64_t val)
{
    char tmp[24];
    DEBUG_PRINT("[NVMe] ");
    DEBUG_PRINT(label);
    DEBUG_PRINT(ltoa((long long)val, tmp, 10));
    DEBUG_PRINT("\r\n");
}

static int nvme_ns_read(void *state, uint64_t lba, uint32_t count, void *buf)
{
    nvme_namespace_t *ns = (nvme_namespace_t *)state;
    if (ns == NULL || ns->ctrl == NULL)
        return -1;
    if (count == 0)
        return 0;
    if (lba > ns->block_count || count > ns->block_count - lba)
        return -1;
    return nvme_io_rw(ns->ctrl, ns->nsid, 0, lba, count, ns->block_size, buf);
}

static int nvme_ns_write(void *state, uint64_t lba, uint32_t count, const void *buf)
{
    nvme_namespace_t *ns = (nvme_namespace_t *)state;
    if (ns == NULL || ns->ctrl == NULL)
        return -1;
    if (count == 0)
        return 0;
    if (lba > ns->block_count || count > ns->block_count - lba)
        return -1;
    return nvme_io_rw(ns->ctrl, ns->nsid, 1, lba, count, ns->block_size,
                      (void *)buf);
}

int module_init(void *ecam_addr)
{
    // Map the device's ECAM config space.
    pci_config_t *device = (pci_config_t *)vmem_phystovirt(
        (intptr_t)ecam_addr, KiB(4),
        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);

    // Enable memory-space decode AND bus-mastering before any BAR/MMIO access.
    // The driver polls CQ phase bits, so keep PCI interrupts disabled too.
    device->command.mem_space = 1;
    device->command.busmaster = 1;
    device->command.int_disable = 1;

    // Wake the controller to D0 before touching its BARs.
    power_on_d0(device);

    uint64_t bar = pci_first_mmio_bar(device);
    if (bar == 0)
    {
        DEBUG_PRINT("[NVMe] BAR0 unassigned; self-assigning\r\n");
        bar = pci_assign_bars(device, (uint64_t)ecam_addr);
        if (bar == 0)
        {
            DEBUG_PRINT("[NVMe] BAR self-assignment failed; controller unavailable\r\n");
            return 0;
        }
    }

    volatile uint8_t *mmio = (volatile uint8_t *)vmem_phystovirt(
        (intptr_t)bar, NVME_MMIO_SIZE,
        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (mmio == NULL)
    {
        DEBUG_PRINT("[NVMe] BAR0 map failed; controller unavailable\r\n");
        return 0;
    }

    nvme_ctrl_t *ctrl = (nvme_ctrl_t *)malloc(sizeof(nvme_ctrl_t));
    if (ctrl == NULL)
    {
        DEBUG_PRINT("[NVMe] out of memory allocating controller state\r\n");
        return 0;
    }

    uint32_t nn = 0;
    if (nvme_ctrl_init(ctrl, mmio, &nn) != 0)
    {
        DEBUG_PRINT("[NVMe] controller bring-up failed\r\n");
        free(ctrl);
        return 0;
    }

    DEBUG_PRINT("[NVMe] controller ready\r\n");

    // Derive a stable, globally unique controller index from the ECAM address:
    // bits 12..27 encode the PCI bus/device/function (added to a constant ECAM
    // base), so every controller gets a distinct index even though each device
    // module instance has its own copy of static data.
    uint32_t ctrl_idx = (uint32_t)(((uintptr_t)ecam_addr >> 12) & 0xFFFFu);

    if (nn == 0)
    {
        DEBUG_PRINT("[NVMe] controller reports no namespaces\r\n");
        nvme_ctrl_free(ctrl);
        free(ctrl);
        return 0;
    }

    uint32_t ns_limit = nn;
    if (ns_limit > NVME_MAX_NAMESPACES)
        ns_limit = NVME_MAX_NAMESPACES;

    nvme_namespace_t *namespaces =
        (nvme_namespace_t *)malloc(sizeof(nvme_namespace_t) * ns_limit);
    if (namespaces == NULL)
    {
        DEBUG_PRINT("[NVMe] out of memory allocating namespace table\r\n");
        nvme_ctrl_free(ctrl);
        free(ctrl);
        return 0;
    }
    memset(namespaces, 0, sizeof(nvme_namespace_t) * ns_limit);

    uint32_t registered = 0;
    for (uint32_t nsid = 1; nsid <= ns_limit; nsid++)
    {
        uint64_t nsze = 0;
        uint32_t bsize = 0;
        if (nvme_ctrl_identify_ns(ctrl, nsid, &nsze, &bsize) != 0)
        {
            DEBUG_PRINT("[NVMe] IDENTIFY namespace failed\r\n");
            continue;
        }
        if (nsze == 0)
            continue; // inactive namespace

        if (bsize < 512u || bsize > NVME_MAX_TRANSFER)
        {
            log_u64("unsupported block size ", (uint64_t)bsize);
            continue;
        }

        nvme_namespace_t *ns = &namespaces[registered];
        ns->ctrl = ctrl;
        ns->nsid = nsid;
        ns->block_size = bsize;
        ns->block_count = nsze;
        ns->max_sectors = NVME_MAX_TRANSFER / bsize;
        build_ns_name(ns->name, sizeof(ns->name), ctrl_idx, nsid);

        {
            char b[16];
            DEBUG_PRINT("[NVMe] ");
            DEBUG_PRINT(ns->name);
            DEBUG_PRINT(": ");
            DEBUG_PRINT(ltoa((long long)nsze, b, 10));
            DEBUG_PRINT(" blocks x ");
            DEBUG_PRINT(itoa((int)bsize, b, 10));
            DEBUG_PRINT(" bytes\r\n");
        }

        // Read smoke test of block 0; log only on failure.
        if (nvme_io_rw(ctrl, nsid, 0, 0, 1, bsize, smoke_buf) != 0)
            DEBUG_PRINT("[NVMe] smoke read of block 0 FAILED\r\n");

        storage_blockdev_t desc;
        memset(&desc, 0, sizeof(desc));
        strncpy(desc.name, ns->name, sizeof(desc.name) - 1);
        desc.state = ns;
        desc.block_size = ns->block_size;
        desc.block_count = ns->block_count;
        desc.read = nvme_ns_read;
        desc.write = nvme_ns_write;

        if (storage_register_blockdev(&desc, &ns->storage_handle) < 0)
        {
            DEBUG_PRINT("[NVMe] CoreStorage registration failed\r\n");
            continue;
        }

        DEBUG_PRINT("[NVMe] ");
        DEBUG_PRINT(ns->name);
        DEBUG_PRINT(" registered with CoreStorage\r\n");
        registered++;
    }

    if (registered == 0)
    {
        DEBUG_PRINT("[NVMe] no usable namespaces registered\r\n");
        free(namespaces);
        nvme_ctrl_free(ctrl);
        free(ctrl);
    }

    return 0;
}
