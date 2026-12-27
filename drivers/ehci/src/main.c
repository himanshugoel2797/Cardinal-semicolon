/**
 * Copyright (c) 2021 himanshu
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
#include "SysTimer/timer.h"
#include "SysTaskMgr/task.h"
#include "pci/pci.h"
#include "CoreUsb/usb.h"

#include "ehci.h"

static void ehci_reset(ehci_ctrl_state_t *inst)
{
    inst->opreg->usbcmd.rs = 0;
    timer_timeout_t to;
    timer_timeout_start(&to, MS(100));
    while (!inst->opreg->usbsts.hchalted)
        if (timer_timeout_expired(&to)) {
            DEBUG_PRINT("[EHCI] halt timeout\r\n");
            break;
        }
    inst->opreg->usbcmd.hcreset = 1;
    timer_timeout_start(&to, MS(100));
    while (inst->opreg->usbcmd.hcreset)
        if (timer_timeout_expired(&to)) {
            DEBUG_PRINT("[EHCI] HCRESET timeout\r\n");
            break;
        }
    inst->opreg->ctrldssegment = 0;
    //set periodiclistbase
    //setup usbcmd
    //take ownership of all ports
}

int module_init(void *ecam_addr)
{
    pci_config_t *device = (pci_config_t *)vmem_phystovirt((intptr_t)ecam_addr, KiB(4), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (device == NULL)
        return -1;

    //enable pci bus master
    device->command.busmaster = 1;

    ehci_ctrl_state_t *instance = malloc(sizeof(ehci_ctrl_state_t));
    if (instance == NULL)
        return -1;
    memset(instance, 0, sizeof(*instance));

    uint64_t bar = pci_first_mmio_bar(device);
    instance->phys_membar = bar;
    instance->membar = (uint8_t*)vmem_phystovirt((intptr_t)instance->phys_membar, KiB(16), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (instance->membar == NULL) {
        free(instance);
        return -1;
    }
    instance->capreg = (ehci_cap_registers_t*)instance->membar;
    instance->opreg = (ehci_op_registers_t*)(instance->membar + instance->capreg->caplength);

    //Frame list: 1024 entries (4 KiB)
    uintptr_t framelist_phys = physmem_alloc(0, 0, physmem_alloc_flags_32bit | physmem_alloc_flags_data | physmem_alloc_flags_zero, KiB(4));
    if (framelist_phys == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[EHCI] Out of memory allocating frame list.\r\n");
        free(instance);
        return -1;
    }
    instance->framelist_pmem = (uint32_t)framelist_phys;
    instance->framelist = (uint32_t *)vmem_phystovirt((intptr_t)instance->framelist_pmem, KiB(4), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (instance->framelist == NULL)
    {
        physmem_free(framelist_phys, KiB(4));
        free(instance);
        return -1;
    }
    instance->init_complete = false;

    ehci_reset(instance);

    usb_hci_desc_t *desc = malloc(sizeof(usb_hci_desc_t));
    if (desc == NULL)
    {
        physmem_free(framelist_phys, KiB(4));
        free(instance);
        return -1;
    }
    memset(desc, 0, sizeof(usb_hci_desc_t));
    itoa(instance->id, desc->name, 10);
    desc->state = instance;
    desc->device_type = usb_device_type_ehci;
    desc->lock = 0;

    // Stub: no transfer handlers are implemented yet. Do not register a host
    // controller with absent handlers; fail cleanly instead.
    if (desc->handlers.control == NULL)
    {
        DEBUG_PRINT("[EHCI] no transfer handlers implemented; not registering\r\n");
        free(desc);
        physmem_free(framelist_phys, KiB(4));
        free(instance);
        return -1;
    }

    free(desc);
    physmem_free(framelist_phys, KiB(4));
    free(instance);
    return -1;
}
