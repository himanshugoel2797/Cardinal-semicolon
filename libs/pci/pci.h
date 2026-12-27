// Copyright (c) 2018 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_PCI_LIB_H
#define CARDINAL_PCI_LIB_H

#include <stdint.h>
#include <types.h>
#include "SysVirtualMemory/vmem.h"

typedef struct
{
    uint16_t unkn0 : 1;
    uint16_t mem_space : 1;
    uint16_t busmaster : 1;
    uint16_t unkn1 : 7;
    uint16_t int_disable : 1;
} pci_command_reg_t;

// Legacy PCI configuration header (first 64 bytes). NOTE: the capability-list
// helpers below require `device` to point at a full configuration-space mapping
// (at least the conventional 256 bytes; ECAM maps 4 KiB per function), not a
// bare pci_config_t object, because capability structures live at offsets >= 0x40.
typedef struct PACKED
{
    uint16_t vendorID;
    uint16_t deviceID;
    pci_command_reg_t command;
    uint16_t status;
    uint32_t revisionID : 8;
    uint32_t classCode : 24;
    uint8_t cacheLine;
    uint8_t masterLatency;
    uint8_t headerType;
    uint8_t bist;
    uint32_t bar[6];
    uint32_t cardbus;
    uint16_t subsystem_vendor;
    uint16_t subsystem;
    uint32_t expansion_rom;
    uint32_t capabilitiesPtr : 8;
    uint32_t rsv0 : 24;
} pci_config_t;

typedef enum
{
    pci_cap_pwm = 0x01,
    pci_cap_msi = 0x05,
    pci_cap_vendor = 0x09,
    pci_cap_msix = 0x11,
} pci_cap_ids_t;

typedef struct PACKED
{
    uint8_t capID;
    uint8_t nextPtr;
    uint8_t data[0];
} pci_cap_header_t;

typedef struct
{
    uint16_t enable : 1;
    uint16_t requested_vector_num : 3;
    uint16_t avail_vector_num : 3;
    uint16_t support_64bit : 1;
    uint16_t support_vectormask : 1;
} pci_msi_control_t;

typedef struct PACKED
{
    pci_cap_header_t hdr;
    pci_msi_control_t ctrl;
    uint32_t msg_addr;
    uint16_t msg_data;
    uint16_t rsv;
} pci_msi_32_t;

typedef struct PACKED
{
    pci_cap_header_t hdr;
    pci_msi_control_t ctrl;
    uint32_t msg_addr;
    uint32_t msg_addr_hi;
    uint16_t msg_data;
    uint16_t rsv;
} pci_msi_64_t;

typedef struct
{
    uint16_t table_sz : 11;
    uint16_t rsv0 : 3;
    uint16_t func_mask : 1;
    uint16_t enable : 1;
} pci_msix_control_t;

typedef struct
{
    uint32_t bir : 3;
    uint32_t offset : 29;
} pci_msix_entry_t;

typedef struct PACKED
{
    pci_cap_header_t hdr;
    pci_msix_control_t ctrl;
    pci_msix_entry_t table_off;
    pci_msix_entry_t pba_off;
} pci_msix_t;

#define PCI_CONFIG_SPACE_LEGACY_SIZE 256u
#define PCI_CAP_MIN_OFFSET 0x40u
#define PCI_CAP_WALK_MAX 48

static inline bool pci_cap_ptr_valid(uint8_t ptr, uint32_t need)
{
    return (uint32_t)ptr >= PCI_CAP_MIN_OFFSET &&
           (uint32_t)ptr + need <= PCI_CONFIG_SPACE_LEGACY_SIZE;
}

// Walk the capability list with cycle/range bounds. Returns 0 and the capability
// offset in *out_ptr when found, or -1 if absent/malformed/cyclic.
static inline int pci_find_cap(pci_config_t *device, uint8_t cap_id,
                               uint32_t need, uint8_t *out_ptr)
{
    if (device == NULL || out_ptr == NULL)
        return -1;

    uint8_t ptr = device->capabilitiesPtr;
    uint8_t *pci_base = (uint8_t *)device;
    for (int iter = 0; ptr != 0 && iter < PCI_CAP_WALK_MAX; iter++)
    {
        if (!pci_cap_ptr_valid(ptr, 2))
            return -1;

        pci_cap_header_t *capEntry = (pci_cap_header_t *)(pci_base + ptr);
        if (capEntry->capID == cap_id)
        {
            if (!pci_cap_ptr_valid(ptr, need))
                return -1;
            *out_ptr = ptr;
            return 0;
        }
        ptr = capEntry->nextPtr;
    }
    return -1;
}

// Size BAR slot `i` in place: write all-ones, read back the decode mask, restore.
// 64-bit aware (sizes both halves of a 64-bit BAR). The caller must have the
// device's memory decode disabled. Returns the size in bytes, or 0 if the slot
// is unimplemented / is an I/O BAR / is malformed.
static inline uint64_t pci_bar_getsize(volatile uint32_t *bars, int i)
{
    if (bars == NULL || i < 0 || i >= 6)
        return 0;
    if (bars[i] & 0x1)
        return 0;                                   //I/O BAR
    bool b64 = ((bars[i] & 0x6) == 0x4);
    if (b64 && i + 1 >= 6)
        return 0;                                   //malformed 64-bit BAR

    uint32_t o0 = bars[i];
    bars[i] = 0xFFFFFFFFu;
    uint64_t mask = (uint64_t)(bars[i] & 0xFFFFFFF0u);
    bars[i] = o0;

    if (b64)
    {
        uint32_t o1 = bars[i + 1];
        bars[i + 1] = 0xFFFFFFFFu;
        mask |= ((uint64_t)bars[i + 1] << 32);
        bars[i + 1] = o1;
        if (mask == 0)
            return 0;                               //unimplemented
    }
    else
    {
        if ((uint32_t)mask == 0)
            return 0;                               //unimplemented
        mask |= 0xFFFFFFFF00000000ULL;              //32-bit BAR: upper bits implied set
    }
    return ~mask + 1;
}

// Size a BAR via config space, temporarily disabling memory decode so the
// sizing probe cannot be decoded by the device. Restores the BAR and command.
static inline uint64_t pci_cfg_bar_size(pci_config_t *device, int bir)
{
    if (device == NULL || bir < 0 || bir >= 6)
        return 0;

    volatile uint16_t *cmd = (volatile uint16_t *)((uint8_t *)device + 4);
    uint16_t cmd_val = *cmd;
    *cmd = (uint16_t)(cmd_val & ~0x2u);             //disable memory-space decode
    (void)*cmd;
    uint64_t size = pci_bar_getsize((volatile uint32_t *)device->bar, bir);
    *cmd = cmd_val;
    return size;
}

static inline int pci_getmsiinfo(pci_config_t *device, int *cnt)
{
    if (device == NULL || cnt == NULL)
        return -1;

    uint8_t ptr = 0;
    if (pci_find_cap(device, pci_cap_msix, sizeof(pci_msix_t), &ptr) == 0)
    {
        pci_msix_t *msi_space = (pci_msix_t *)((uint8_t *)device + ptr);
        *cnt = msi_space->ctrl.table_sz + 1;
        return 1;
    }

    if (pci_find_cap(device, pci_cap_msi, sizeof(pci_msi_32_t), &ptr) == 0)
    {
        pci_msi_32_t *msi_space = (pci_msi_32_t *)((uint8_t *)device + ptr);
        if (msi_space->ctrl.support_64bit &&
            !pci_cap_ptr_valid(ptr, sizeof(pci_msi_64_t)))
            return -1;
        *cnt = 1 << msi_space->ctrl.requested_vector_num;
        return 0;
    }

    return -1;
}

static inline int pci_setmsiinfo(pci_config_t *device, int msix, uintptr_t *msi_addr, uint32_t *msi_msg, int cnt)
{
    if (device == NULL || msi_addr == NULL || msi_msg == NULL || cnt <= 0)
        return -1;

    uint8_t ptr = 0;
    if (msix == 0)
    {
        if (pci_find_cap(device, pci_cap_msi, sizeof(pci_msi_32_t), &ptr) != 0)
            return -1;
        if (cnt > 32)
            return -1;

        pci_msi_32_t *msi_space = (pci_msi_32_t *)((uint8_t *)device + ptr);
        if (msi_space->ctrl.support_64bit)
        {
            if (!pci_cap_ptr_valid(ptr, sizeof(pci_msi_64_t)))
                return -1;
            pci_msi_64_t *msi64_space = (pci_msi_64_t *)msi_space;
            msi64_space->msg_addr = (uint32_t)*msi_addr;
            msi64_space->msg_addr_hi = (uint32_t)(*msi_addr >> 32);
            msi64_space->msg_data = (uint16_t)*msi_msg;
        }
        else
        {
            msi_space->msg_addr = (uint32_t)*msi_addr;
            msi_space->msg_data = (uint16_t)*msi_msg;
        }

        uint32_t coded_vecnum = 0;
        uint32_t ucnt = (uint32_t)cnt;
        for (int i = 30; i >= 0; i--)
            if (ucnt & (1u << i))
            {
                coded_vecnum = (uint32_t)i;
                break;
            }

        msi_space->ctrl.avail_vector_num = coded_vecnum;
        msi_space->ctrl.enable = 1;
        return 0;
    }
    else if (msix == 1)
    {
        if (pci_find_cap(device, pci_cap_msix, sizeof(pci_msix_t), &ptr) != 0)
            return -1;

        pci_msix_t *msi_space = (pci_msix_t *)((uint8_t *)device + ptr);

        uint32_t table_entries = (uint32_t)msi_space->ctrl.table_sz + 1;
        if ((uint32_t)cnt > table_entries)
            return -1;

        int bir = (int)msi_space->table_off.bir;
        if (bir >= 6)
            return -1;
        uint32_t bar_lo = device->bar[bir];
        if (bar_lo & 0x1)
            return -1;                              //I/O BAR, not memory
        uint32_t type = bar_lo & 0x6;
        if (type != 0x0 && type != 0x4)
            return -1;                              //not a memory BAR
        bool is64 = (type == 0x4);
        if (is64 && bir + 1 >= 6)
            return -1;

        uint64_t bar = (uint64_t)(bar_lo & 0xFFFFFFF0u);
        if (is64)
            bar |= ((uint64_t)device->bar[bir + 1] << 32);
        if (bar == 0)
            return -1;                              //unassigned BAR

        uint64_t table_bytes = (uint64_t)table_entries * 16ULL;
        uint64_t table_off = (uint64_t)msi_space->table_off.offset << 3;
        if (table_off > ~(uint64_t)0 - table_bytes)
            return -1;

        // Verify the MSI-X table extent fits inside the selected BAR.
        uint64_t bar_size = pci_cfg_bar_size(device, bir);
        if (bar_size == 0 || table_off > bar_size ||
            table_bytes > bar_size - table_off)
            return -1;

        uint64_t table_phys = bar + table_off;
        if (table_phys < bar)
            return -1;
        intptr_t virt = vmem_phystovirt((intptr_t)table_phys, (size_t)table_bytes,
                                        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
        if (virt == 0)
            return -1;
        volatile uint32_t *table = (volatile uint32_t *)virt;

        // Program only the requested cnt vectors; mask the unused table entries
        // so a stray cause cannot fire an unprogrammed vector.
        for (uint32_t i = 0; i < table_entries; i++)
        {
            if ((int)i < cnt)
            {
                uintptr_t addr = msi_addr[i];
                uint32_t msg = msi_msg[i];
                table[i * 4 + 0] = (uint32_t)addr;
                table[i * 4 + 1] = (uint32_t)(addr >> 32);
                table[i * 4 + 2] = msg;
                table[i * 4 + 3] &= ~1u;
            }
            else
            {
                table[i * 4 + 3] |= 1u;
            }
        }

        msi_space->ctrl.func_mask = 0;
        msi_space->ctrl.enable = 1;
        return 0;
    }

    return -1;
}

// Assemble the MMIO base address from the device's BAR array, starting the scan
// at *idx and advancing *idx past the consumed BAR(s) (2 slots for a 64-bit BAR,
// 1 for a 32-bit BAR). Returns 0 and sets *idx to 6 if no MMIO BAR remains.
static inline uint64_t pci_read_bar(pci_config_t *device, int *idx)
{
    if (device == NULL || idx == NULL)
        return 0;
    for (int i = *idx; i < 6; i++)
    {
        uint64_t bar = 0;
        if ((device->bar[i] & 0x7) == 0x4) //64-bit memory mapped
        {
            if (i + 1 >= 6)
                break;                          //malformed 64-bit BAR in last slot
            bar = (device->bar[i] & 0xFFFFFFF0) + ((uint64_t)device->bar[i + 1] << 32);
            i++; //consumes two BAR slots
        }
        else if ((device->bar[i] & 0x7) == 0x0) //32-bit memory mapped
        {
            bar = device->bar[i] & 0xFFFFFFF0;
        }
        else
        {
            continue; //I/O-space BAR -- skip
        }
        //Skip empty (zero-address) BARs; the wanted MMIO BAR may be later
        //(e.g. AHCI's ABAR is BAR5), matching the original drivers' `if(bar) break`.
        if (bar)
        {
            *idx = i + 1;
            return bar;
        }
    }
    *idx = 6;
    return 0;
}

// Convenience: the first MMIO BAR (covers the common single-MMIO-BAR device).
static inline uint64_t pci_first_mmio_bar(pci_config_t *device)
{
    int idx = 0;
    return pci_read_bar(device, &idx);
}

#endif
