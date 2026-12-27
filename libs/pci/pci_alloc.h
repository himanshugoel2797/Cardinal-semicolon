// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_PCI_ALLOC_H
#define CARDINAL_PCI_ALLOC_H

// General PCI MMIO-BAR + bridge-window allocation.
//
// Most devices come up with firmware-assigned BARs and reachable bridges, so the
// usual path is pci_first_mmio_bar() (pci.h). But a device that firmware never
// used at boot (e.g. an onboard NIC behind a PCIe root port) can be left with
// *unassigned* BARs AND a *closed* bridge memory window -- nothing reaches it.
// pci_assign_bars() handles that case: pick a free MMIO region above the existing
// assignments, program the device's unassigned BARs into it, and open the
// forwarding window on every bridge between the device and the root bus.
//
// Header-only inline, matching pci.h / pci_irq.h. Requires SysReg (to enumerate
// PCI devices) and SysVirtualMemory (pulled in via pci.h).

#include "pci.h"
#include <string.h>
#include <stdlib.h>
#include <SysReg/registry.h>

// PCI-to-PCI bridge memory base/limit registers are 1 MiB granular.
#define PCI_BRIDGE_GRAN 0x100000ULL
// Conventional start of the 32-bit PCI MMIO hole; used when no firmware-assigned
// BAR exists yet (so pci_mmio_used_top() returns 0).
#define PCI_MMIO_DEFAULT_BASE 0x80000000ULL

// Map a device's ECAM config space for read/write (uncached, kernel, rw).
static inline volatile void *pci_map_ecam(uint64_t ecam)
{
    return (volatile void *)vmem_phystovirt((intptr_t)ecam, KiB(4),
            vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
}

// Highest end address (base+size) of any *assigned* memory BAR below `ceiling`,
// found by scanning every enumerated PCI device and sizing its BARs. Runs during
// driver load (before APs/poll tasks exist), so briefly toggling a neighbour's
// memory-decode to size its BARs is safe. Used to place a new BAR just above the
// firmware-assigned region (and thus inside the host-bridge aperture).
static inline uint64_t pci_mmio_used_top(uint64_t ceiling)
{
    uint64_t count = 0, top = 0;
    if (registry_readkey_uint("HW/PCI", "COUNT", &count) != CS_OK)
        return 0;

    for (uint64_t i = 0; i < count; i++)
    {
        char idx_str[12];
        char key[64] = "HW/PCI/";
        char *k = strncat(key, itoa((int)i, idx_str, 16), 56);  //keys are hex (SysReg/pci.c)

        uint64_t ecam = 0;
        if (registry_readkey_uint(k, "ECAM_ADDR", &ecam) != CS_OK || ecam == 0)
            continue;

        volatile pci_config_t *d = (volatile pci_config_t *)pci_map_ecam(ecam);
        if ((uintptr_t)d == 0)
            continue;
        for (int b = 0; b < 6; b++)
        {
            uint32_t v = d->bar[b];
            if (v & 0x1)
                continue;                           //I/O BAR
            bool b64 = ((v & 0x6) == 0x4);
            if (b64 && b + 1 >= 6)
                break;                              //malformed 64-bit BAR in last slot
            uint64_t base = v & 0xFFFFFFF0;
            if (b64)
                base |= ((uint64_t)d->bar[b + 1] << 32);
            if (base != 0 && base < ceiling)
            {
                volatile uint16_t *cmd = (volatile uint16_t *)((volatile uint8_t *)d + 4);
                uint16_t cmd_val = *cmd;
                *cmd = (uint16_t)(cmd_val & ~0x2u);
                (void)*cmd;
                uint64_t sz = pci_bar_getsize((volatile uint32_t *)&d->bar[b], b);
                *cmd = cmd_val;
                uint64_t end = base + sz;
                //Only BARs lying wholly within the sub-ceiling window raise the
                //top; a mis-sized / high-mapped BAR must not push placement out.
                if (sz != 0 && end > base && end <= ceiling && end > top)
                    top = end;
            }
            if (b64)
                b++;                                //64-bit BAR consumes two slots
        }
    }
    return top;
}

// Open the memory-forwarding window covering [base, base+size) on EVERY PCI-to-PCI
// bridge whose forwarded bus range [secondary, subordinate] contains the device's
// bus -- exactly the set of bridges the device's MMIO traverses from the root bus
// down. This transparently handles PCIe root ports and nested/cascaded bridges,
// not just a single level. The window is 1 MiB-granular (rounded outward), and an
// already-open bridge window is *extended* to cover ours rather than clobbered
// (so sibling devices behind the same bridge keep working). Existing configured
// windows are preserved even if the bridge's memory-decode bit is currently off.
// Each touched bridge also gets memory decode + bus-master enabled -- bus-master
// so the device's upstream MSI/MSI-X writes are forwarded too. Returns true if
// the device is on the root bus (nothing to do) or at least one forwarding bridge
// was programmed.
//
// Only the 32-bit non-prefetchable bridge window is programmed: prefetchable
// BARs placed here still decode through it (without prefetching, which PCI
// permits), while addresses/sizes above 4 GiB are rejected rather than truncated.
static inline bool pci_bridge_open_window(uint64_t dev_ecam, uint64_t base, uint64_t size)
{
    if (size == 0)
        return false;
    if (base > 0xFFFFFFFFULL || size > 0x100000000ULL - base)
        return false;

    uint64_t mcfg_base = dev_ecam & ~0x0FFFFFFFULL;
    uint32_t dev_bus = (uint32_t)((dev_ecam - mcfg_base) >> 20);
    if (dev_bus == 0)
        return true;                                //on root bus: no bridge to open

    uint64_t want_lo = base & ~(PCI_BRIDGE_GRAN - 1);
    uint64_t want_hi = (base + size + PCI_BRIDGE_GRAN - 1) & ~(PCI_BRIDGE_GRAN - 1);
    if (want_lo >= want_hi || want_hi > 0x100000000ULL)
        return false;

    uint64_t count = 0;
    if (registry_readkey_uint("HW/PCI", "COUNT", &count) != CS_OK)
        return false;

    bool opened = false;
    for (uint64_t i = 0; i < count; i++)
    {
        char idx_str[12];
        char key[64] = "HW/PCI/";
        char *k = strncat(key, itoa((int)i, idx_str, 16), 56);
        uint64_t ecam = 0;
        if (registry_readkey_uint(k, "ECAM_ADDR", &ecam) != CS_OK || ecam == 0)
            continue;

        volatile uint8_t *cfg = (volatile uint8_t *)pci_map_ecam(ecam);
        if ((uintptr_t)cfg == 0)
            continue;
        if ((cfg[0x0E] & 0x7F) != 1)                //not a type-1 (bridge) header
            continue;
        uint8_t sec = cfg[0x19];                    //secondary bus
        uint8_t sub = cfg[0x1A];                    //subordinate bus
        if (!(sec <= dev_bus && dev_bus <= sub))    //doesn't forward our bus
            continue;

        volatile uint16_t *membase  = (volatile uint16_t *)(cfg + 0x20);
        volatile uint16_t *memlimit = (volatile uint16_t *)(cfg + 0x22);
        volatile uint16_t *command  = (volatile uint16_t *)(cfg + 0x04);

        //Reg layout: bits[15:4] = addr[31:20]; the limit's low 20 bits read as F.
        //Preserve an existing configured window even if firmware left memory
        //decode disabled; treat base==limit==0 as "no existing window" so a
        //closed bridge doesn't look like an open [0,1MiB) window.
        uint64_t lo = want_lo, hi = want_hi;
        uint16_t mb = *membase;
        uint16_t ml = *memlimit;
        if (mb != 0 || ml != 0)
        {
            uint64_t exist_lo = ((uint64_t)(mb & 0xFFF0)) << 16;
            uint64_t exist_hi = (((uint64_t)(ml & 0xFFF0)) << 16) + PCI_BRIDGE_GRAN;
            if (exist_lo < exist_hi)
            {
                if (exist_lo < lo) lo = exist_lo;
                if (exist_hi > hi) hi = exist_hi;
            }
        }
        if (lo > 0xFFFFFFFFULL || hi > 0x100000000ULL || lo >= hi)
            return false;

        uint16_t cmd = *command;
        *command = (uint16_t)(cmd & ~0x2u);         //disable decode while reprogramming
        (void)*command;
        *membase  = (uint16_t)((lo >> 16) & 0xFFF0);
        *memlimit = (uint16_t)(((hi - 1) >> 16) & 0xFFF0);
        (void)*memlimit;
        *command  = (uint16_t)(cmd | 0x6u);         //memory decode | bus-master
        opened = true;
    }
    return opened;
}

// Assign MMIO addresses to a device's unassigned memory BARs and open the bridge
// path so they are reachable. Firmware-assigned BARs are left untouched; only
// zero-address memory BARs are packed (size-aligned) into a free region above the
// existing MMIO assignments, the forwarding window is opened on every bridge
// between the device and the root bus, and the device's memory decode + bus-master
// are enabled. `ecam_phys` is the device's ECAM physical address (its bus is
// decoded from it). Returns the base of the first non-prefetchable memory BAR
// (the register window), or 0 on failure.
static inline uint64_t pci_assign_bars(pci_config_t *device, uint64_t ecam_phys)
{
    if (device == NULL)
        return 0;

    //Ceiling = base of this device's ECAM/MCFG window (256 MiB-aligned), which
    //bounds the host-bridge MMIO aperture we can safely place into. The bridge
    //window path below only handles 32-bit addresses, so cap at 4 GiB.
    uint64_t ceiling = ecam_phys & ~0x0FFFFFFFULL;
    if (ceiling > 0x100000000ULL)
        ceiling = 0x100000000ULL;
    if (ceiling <= PCI_BRIDGE_GRAN)
        return 0;

    device->command.mem_space = 0;                  //disable decode while reprogramming

    //On any failure below, leave memory decode DISABLED (as set on entry): the
    //caller aborts the device, and re-enabling decode against unassigned or
    //partially-assigned BARs would let the device decode MMIO at wrong addresses.
    uint64_t used_top = pci_mmio_used_top(ceiling);
    uint64_t winbase;
    if (used_top == 0)
    {
        winbase = PCI_MMIO_DEFAULT_BASE;
        if (winbase >= ceiling)
            winbase = (ceiling / 2) & ~(PCI_BRIDGE_GRAN - 1);
    }
    else
    {
        winbase = (used_top + (PCI_BRIDGE_GRAN - 1)) & ~(PCI_BRIDGE_GRAN - 1);
    }
    if (winbase == 0 || winbase >= ceiling)
        return 0;

    uint64_t reg_bar = 0;
    uint64_t cursor = winbase;
    bool assigned_any = false;
    for (int i = 0; i < 6; i++)
    {
        uint32_t b = device->bar[i];
        if (b & 0x1)
            continue;                               //I/O BAR
        uint32_t type_bits = b & 0x6;
        if (type_bits != 0x0 && type_bits != 0x4)
            continue;                               //reserved/non-memory BAR type
        bool is64 = (type_bits == 0x4);
        if (is64 && i + 1 >= 6)
            return 0;                               //malformed 64-bit BAR in last slot

        uint64_t base = (uint64_t)(b & 0xFFFFFFF0u);
        if (is64)
            base |= ((uint64_t)device->bar[i + 1] << 32);

        if (base != 0)
        {
            //Already assigned (firmware or earlier boot stage): do not move it.
            if (reg_bar == 0 && !(b & 0x8))
                reg_bar = base;
            if (is64)
                i++;
            continue;
        }

        uint64_t size = pci_bar_getsize((volatile uint32_t *)device->bar, i);
        if (size == 0)
        {
            if (is64)
                i++;
            continue;                               //unimplemented slot
        }
        uint64_t addr = (cursor + size - 1) & ~(size - 1);   //align to BAR size
        if (addr < cursor || addr > ceiling || size > ceiling - addr)
            return 0;                               //out of the host-bridge aperture
        device->bar[i] = (uint32_t)(addr & 0xFFFFFFF0u) | (b & 0xFu);
        if (is64)
            device->bar[i + 1] = (uint32_t)(addr >> 32);
        cursor = addr + size;
        assigned_any = true;
        if (reg_bar == 0 && !(b & 0x8))             //non-prefetchable -> register BAR
            reg_bar = addr;
        if (is64)
            i++;                                    //64-bit BAR consumes two slots
    }

    if (reg_bar == 0)
        return 0;

    //Open the forwarding window over the actual assigned extent on every bridge
    //on the path to the root bus.
    if (assigned_any &&
        !pci_bridge_open_window(ecam_phys, winbase, cursor - winbase))
        return 0;                                   //leave decode disabled (see above)

    device->command.mem_space = 1;
    device->command.busmaster = 1;
    return reg_bar;
}

#endif
