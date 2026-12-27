/**
 * Copyright (c) 2018 hgoel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */
#include <types.h>
#include <stdlib.h>
#include <string.h>

#include <cardinal/local_spinlock.h>

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysInterrupts/interrupts.h"
#include "SysTaskMgr/task.h"
#include "pci/pci.h"

#include "state.h"

int module_init(void *ecam_addr)
{

    pci_config_t *device = (pci_config_t *)vmem_phystovirt((intptr_t)ecam_addr, KiB(4), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);

    //enable pci memory space and bus master
    device->command.mem_space = 1;
    device->command.busmaster = 1;

    //The memory space bar for the registers
    uint64_t bar = (device->bar[1] & 0xFFFFFFF0);

    rtl8139_state_t *n_state = malloc(sizeof(rtl8139_state_t));
    if (n_state == NULL)
        return 0;
    memset(n_state, 0, sizeof(rtl8139_state_t));

    n_state->memar = (uint8_t *)vmem_phystovirt((intptr_t)bar, KiB(4), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (n_state->memar == NULL)
    {
        free(n_state);
        return 0;
    }

    if (rtl8139_init(n_state) != 0)
    {
        DEBUG_PRINT("[RTL8139] Initialization failed; NIC unavailable.\r\n");
        free(n_state);
        return 0;
    }

    cs_id rtl_task = 0;
    task_create_kernel("rtl8139_int_poll", task_permissions_kernel, &rtl_task);
    task_start_kernel(rtl_task, (void (*)(void *))rtl8139_intr_handler, n_state);

    return 0;
}