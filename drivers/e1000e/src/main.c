// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#include <types.h>
#include <stdlib.h>
#include <string.h>

#include <cardinal/local_spinlock.h>

#include "SysVirtualMemory/vmem.h"
#include "SysTaskMgr/task.h"
#include "SysTimer/timer.h"
#include "pci/pci_irq.h"
#include "pci/pci_alloc.h"

#include "state.h"
#include "registers.h"

// Bring the device to PCI power state D0. A NIC left in D3hot by firmware has
// dead memory BARs until transitioned (same handling as the rtl8169 driver).
static void e1000e_power_on_d0(pci_config_t *device)
{
    uint8_t ptr = device->capabilitiesPtr;
    int guard = 0;
    while (ptr != 0 && guard++ < 48)
    {
        pci_cap_header_t *cap = (pci_cap_header_t *)((uint8_t *)device + ptr);
        if (cap->capID == pci_cap_pwm)
        {
            volatile uint16_t *pmcsr = (volatile uint16_t *)((uint8_t *)device + ptr + 4);
            uint16_t v = *pmcsr;
            if (v & 0x3) // not already in D0
            {
                DEBUG_PRINT("[e1000e] waking device D3->D0\r\n");
                *pmcsr = (uint16_t)(v & ~0x3);
                timer_busywait_ns(MS(10));
            }
            return;
        }
        ptr = cap->nextPtr;
    }
}

static uint64_t e1000e_bar0(pci_config_t *device)
{
    uint32_t b0 = device->bar[0];
    if (b0 & 0x1)
        return 0; // I/O BAR, not the register window
    if ((b0 & 0x6) == 0x4) // 64-bit memory BAR
        return (uint64_t)(b0 & 0xFFFFFFF0u) | ((uint64_t)device->bar[1] << 32);
    if ((b0 & 0x6) == 0x0) // 32-bit memory BAR
        return (uint64_t)(b0 & 0xFFFFFFF0u);
    return 0;
}

int module_init(void *ecam_addr)
{
    pci_config_t *device = (pci_config_t *)vmem_phystovirt((intptr_t)ecam_addr, KiB(4),
        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);

    // Enable memory-space decode + bus-mastering BEFORE any MMIO access.
    device->command.mem_space = 1;
    device->command.busmaster = 1;
    e1000e_power_on_d0(device);

    {
        char tmp[20];
        DEBUG_PRINT("[e1000e] deviceID=0x");
        DEBUG_PRINT(itoa((int)device->deviceID, tmp, 16));
        DEBUG_PRINT("\r\n");
    }

    // Register window is BAR0. Firmware usually assigns it; if not, self-assign.
    uint64_t bar = e1000e_bar0(device);
    if (bar == 0)
    {
        DEBUG_PRINT("[e1000e] BAR0 unassigned; self-assigning\r\n");
        uint64_t assigned = pci_assign_bars(device, (uint64_t)ecam_addr);
        bar = e1000e_bar0(device);
        if (bar == 0)
            bar = assigned;
        if (bar == 0)
        {
            DEBUG_PRINT("[e1000e] no BAR0 register window; NIC unavailable\r\n");
            return 0;
        }
    }

    e1000e_state_t *state = malloc(sizeof(e1000e_state_t));
    if (state == NULL)
    {
        DEBUG_PRINT("[e1000e] out of memory; NIC unavailable\r\n");
        return 0;
    }
    memset(state, 0, sizeof(e1000e_state_t));

    state->memar = (volatile uint8_t *)vmem_phystovirt((intptr_t)bar, KiB(128),
        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (state->memar == NULL)
    {
        DEBUG_PRINT("[e1000e] BAR0 map failed; NIC unavailable\r\n");
        free(state);
        return 0;
    }

    if (e1000e_init(state) != 0)
    {
        DEBUG_PRINT("[e1000e] init failed; NIC unavailable\r\n");
        free(state);
        return 0;
    }

    // MSI is OPTIONAL: 82540EM is INTx-only (no MSI cap) and 82574L routes RX
    // via MSI-X/IVAR which we don't program. The poll task works either way; an
    // MSI handle just lets it wake early. Set up after reset because reset can
    // clear the MSI-X table.
    int msi = pci_setup_msi_handler(device, interrupt_flags_none, e1000e_intr_routine);
    state->has_msi = (msi >= 0);
    if (state->has_msi)
    {
        char tmp[12];
        DEBUG_PRINT("[e1000e] MSI vector=");
        DEBUG_PRINT(itoa(msi, tmp, 10));
        DEBUG_PRINT("\r\n");
    }
    else
    {
        DEBUG_PRINT("[e1000e] no MSI; polling only\r\n");
    }

    cs_id rx_task = 0;
    if (task_create_kernel("e1000e_rx_poll", task_permissions_kernel, &rx_task) == CS_OK)
        task_start_kernel(rx_task, (void (*)(void *))e1000e_rx_poll, state);
    else
        DEBUG_PRINT("[e1000e] RX poll task creation failed\r\n");

    // Enable interrupt generation LAST, only when MSI is wired.
    e1000e_enable_interrupts(state);

    return 0;
}
