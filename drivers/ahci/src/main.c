/**
 * Copyright (c) 2018 hgoel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */
#include <types.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>

#include <cardinal/local_spinlock.h>

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "pci/pci_irq.h"

#include "ahci.h"

static int device_init_lock = 0;
static ahci_instance_t *instance = NULL;
static uint32_t device_count = 0;

static void tmp_handler(int int_num)
{
    //Handle appropriately
    ahci_instance_t *iter = instance;
    while (iter != NULL)
    {
        if (iter->interrupt_vec == int_num)
        {
            //Check HBA_IS per port
            uint32_t g_is = ahci_read32(iter, HBA_IS);
            {
                char tmpbuf[10];
                DEBUG_PRINT("[AHCI] G_IS: ");
                DEBUG_PRINT(itoa(g_is, tmpbuf, 16));
                DEBUG_PRINT("\r\n");
            }
            for (int p_idx = 0; p_idx < 32; p_idx++)
                if (g_is & (1 << p_idx))
                {
                    //Check Px_IS to determine specific interrupt
                    uint32_t px_is = ahci_read32(iter, HBA_PxIS(p_idx));
                    if (px_is & HBA_PxIS_DHRS)
                    {
                        DEBUG_PRINT("[AHCI] D2H Register FIS\r\n");         //On receive
                        ahci_write32(iter, HBA_PxIS(p_idx), HBA_PxIS_DHRS); //Clear interrupt

                        uint32_t ci = ahci_read32(iter, HBA_PxCI(p_idx));

                        // ci's bits are always a subset of activeCmdBits
                        // thus, xor is bits where activeCmdBits is set, but ci is clear
                        local_spinlock_lock(&iter->lock);
                        uint32_t finishedCmds = iter->activeCmdBits[p_idx] ^ ci;
                        iter->finishedCmdBits[p_idx] |= finishedCmds;
                        iter->activeCmdBits[p_idx] = ci;
                        local_spinlock_unlock(&iter->lock);

                        //TODO: queue a notification to CoreStorage about finished tasks
                    }
                    ahci_write32(iter, HBA_IS, 1 << p_idx); //clear interrupt status
                }
        }
        iter = iter->next;
    }
}

int module_init(void *ecam_addr)
{
    int cli_state = cli();
    local_spinlock_lock(&device_init_lock);
    pci_config_t *device = (pci_config_t *)vmem_phystovirt((intptr_t)ecam_addr, KiB(4), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);

    //enable pci memory space decode and bus master
    device->command.mem_space = 1;
    device->command.busmaster = 1;

    //interrupt setup
    int int_val = pci_setup_msi(device, interrupt_flags_none);

    if (int_val < 0)
    {
        DEBUG_PRINT("[AHCI] NO MSI, disabling controller.\r\n");
        local_spinlock_unlock(&device_init_lock);
        sti(cli_state);
        return -1;
    }

    {
        DEBUG_PRINT("[AHCI] Allocated Interrupt Vector: ");
        char tmpbuf[10];
        DEBUG_PRINT(itoa(int_val, tmpbuf, 10));
        DEBUG_PRINT("\r\n");
    }

    //figure out which bar to use
    uint64_t bar = pci_first_mmio_bar(device);

    //automatically handle
    ahci_instance_t *prev_inst = instance;
    ahci_instance_t *inst = (ahci_instance_t *)malloc(sizeof(ahci_instance_t));
    if (inst == NULL)
    {
        DEBUG_PRINT("[AHCI] Out of memory allocating instance.\r\n");
        local_spinlock_unlock(&device_init_lock);
        sti(cli_state);
        return -1;
    }
    memset(inst, 0, sizeof(ahci_instance_t));
    inst->lock = 0;
    inst->cfg = (uintptr_t)vmem_phystovirt(bar, KiB(4), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    inst->interrupt_vec = int_val;
    inst->next = NULL;

    ahci_obtainownership(inst);
    ahci_reportawareness(inst);
    ahci_resethba(inst);
    ahci_reportawareness(inst);

    //Get implemented ports
    uint32_t ports = ahci_readports(inst);
    uint32_t port_cnt = 32; //popcnt32(ports);
    inst->implPortCnt = port_cnt;

    //allocate dma memory: per-port command buffers, FIS buffers, and 32 command
    //tables per port (one per command slot).
    size_t dma_sz = port_cnt * (CMD_BUF_SIZE + FIS_SIZE + 32 * sizeof(ahci_cmdtable_t));
    inst->port_dma.phys_addr = (uint64_t)physmem_alloc(0, 0, physmem_alloc_flags_zero | physmem_alloc_flags_data, dma_sz);
    if (inst->port_dma.phys_addr == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[AHCI] Out of memory allocating port DMA region.\r\n");
        free(inst);
        local_spinlock_unlock(&device_init_lock);
        sti(cli_state);
        return -1;
    }
    inst->port_dma.virt_addr = (uint64_t)vmem_phystovirt(inst->port_dma.phys_addr, dma_sz, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);

    //initialize ports
    //register each active port to IO interface
    for (int i = 0; i < 32; i++)
        if (ports & (1 << i))
            if (ahci_initializeport(inst, i) == 0)
            {
                //Configure interrupts for the port
                ahci_write32(inst, HBA_PxIS(i), 0);
                ahci_write32(inst, HBA_IS, 0);

                //Descriptor Processed Interrupt
                //DMA Setup FIS Interrupt -
                //Device to Host Register FIS Interrupt - Status/Error notification
                ahci_write32(inst, HBA_PxIE(i), HBA_PxIS_DHRS);

                //Register to IO interface
            }
    //Link the fully-initialized instance into the list only now that DMA/ports
    //are ready, so an OOM failure cannot leave a half-initialized instance
    //reachable from the interrupt handler.
    local_spinlock_lock(&inst->lock);
    inst->next = prev_inst;
    device_count++;
    local_spinlock_unlock(&inst->lock);
    instance = inst;

    //Exit init state
    local_spinlock_unlock(&device_init_lock);
    sti(cli_state);

    //Enable interrupts
    interrupt_register_handler(int_val, tmp_handler);
    ahci_write32(inst, HBA_GHC, ahci_read32(inst, HBA_GHC) | (1 << 1));

    {
        //uint64_t paddr = (uint64_t)physmem_alloc(0, 0, physmem_alloc_flags_zero | physmem_alloc_flags_data, KiB(32));
        //uint64_t vaddr = (uint64_t)vmem_phystovirt(paddr, KiB(32), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);

        //vmem_map(NULL, (intptr_t)vaddr, (intptr_t)paddr, KiB(32), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw, 0);
        //ahci_readdev(instance, 0, 0, (void *)vaddr, KiB(32));
    }

    return 0;
}