/**
 * Copyright (c) 2019 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <types.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <cardinal/local_spinlock.h>

#include "SysVirtualMemory/vmem.h"
#include "SysTimer/timer.h"

#include "ahci.h"

PRIVATE void ahci_write8(ahci_instance_t *inst, uint32_t off, uint8_t val)
{
    *(uint8_t *)(inst->cfg8 + off) = val;
}

PRIVATE void ahci_write16(ahci_instance_t *inst, uint32_t off, uint16_t val)
{
    *(uint16_t *)(inst->cfg8 + off) = val;
}

PRIVATE void ahci_write32(ahci_instance_t *inst, uint32_t off, uint32_t val)
{
    *(uint32_t *)(inst->cfg8 + off) = val;
}

PRIVATE uint8_t ahci_read8(ahci_instance_t *inst, uint32_t off)
{
    return *(uint8_t *)(inst->cfg8 + off);
}

PRIVATE uint16_t ahci_read16(ahci_instance_t *inst, uint32_t off)
{
    return *(uint16_t *)(inst->cfg8 + off);
}

PRIVATE uint32_t ahci_read32(ahci_instance_t *inst, uint32_t off)
{
    return *(uint32_t *)(inst->cfg8 + off);
}

PRIVATE void ahci_resethba(ahci_instance_t *inst)
{
    //Start the reset
    ahci_write32(inst, HBA_GHC, 1);

    //Wait for the HBA to be done reseting. Bound the spin with a real wall-clock
    //timeout rather than blocking forever; a wedged reset is left for the caller's
    //later TFD/readiness checks to catch.
    timer_timeout_t to;
    timer_timeout_start(&to, SEC(1));  //1s
    while ((ahci_read32(inst, HBA_GHC) & 1) && !timer_timeout_expired(&to))
        ;
}

PRIVATE uint32_t ahci_readports(ahci_instance_t *inst)
{
    return ahci_read32(inst, HBA_PI);
}

PRIVATE void ahci_obtainownership(ahci_instance_t *inst)
{
    ahci_write32(inst, HBA_BOHC, (1 << 1)); //Obtain ownership of the HBA

    //NOTE: this runs from module_init with interrupts disabled (the driver holds
    //cli() across init), so we must NOT call task_sleep here -- task_sleep marks
    //the task sleeping and depends on the preemption timer to wake it, which can
    //never fire with interrupts off, hanging the task forever. The timer_timeout
    //helper is pure counter polling (no scheduler dependency), so it is safe here.
    timer_timeout_t settle;
    timer_timeout_start(&settle, MS(100));  //100ms settle for the OOC write
    while ((ahci_read32(inst, HBA_BOHC) & (1 << 4)) && !timer_timeout_expired(&settle))
        ;

    //If the BIOS still owns the HBA (BOS busy), give it a bounded grace period
    //rather than blocking indefinitely.
    timer_timeout_t grace;
    timer_timeout_start(&grace, SEC(1));  //1s
    while ((ahci_read32(inst, HBA_BOHC) & (1 << 4)) && !timer_timeout_expired(&grace))
        ;
}

PRIVATE void ahci_reportawareness(ahci_instance_t *inst)
{
    ahci_write32(inst, HBA_GHC, (1 << 31));
}

PRIVATE int ahci_initializeport(ahci_instance_t *inst, int index)
{
    uint32_t cmd = ahci_read32(inst, HBA_PxCMD(index));

    uint32_t dma_base = (uint32_t)inst->port_dma.phys_addr;
    uintptr_t dma_vaddr = inst->port_dma.virt_addr;

    //Ensure the device is idle before starting initialization
    if ((cmd & (HBA_PxCMD_FRE | HBA_PxCMD_FR | HBA_PxCMD_CR | HBA_PxCMD_ST)) != 0)
    {
        //Attempt to clear the offending bits
        cmd &= ~(HBA_PxCMD_ST | HBA_PxCMD_FRE);
        ahci_write32(inst, HBA_PxCMD(index), cmd);

        //Bounded polled wait for FR/CR to clear. Like ahci_obtainownership, this
        //runs from module_init with interrupts disabled, so task_sleep cannot be
        //used here (it would never be woken -- see notes/AUDIT.md). timer_timeout
        //is pure counter polling, so it gives a real timeout that is safe here.
        timer_timeout_t to;
        timer_timeout_start(&to, SEC(1));  //1s
        while ((ahci_read32(inst, HBA_PxCMD(index)) & (HBA_PxCMD_FR | HBA_PxCMD_CR)) != 0 && !timer_timeout_expired(&to))
            ;
        //Failed to bring the device into an idle state, can't continue with init
        if ((ahci_read32(inst, HBA_PxCMD(index)) & (HBA_PxCMD_FR | HBA_PxCMD_CR)) != 0)
            return -1;
    }

    uint32_t stale_sact = ahci_read32(inst, HBA_PxSACT(index));
    if (stale_sact != 0)
    {
        DEBUG_PRINT("[AHCI] Clearing stale PxSACT\r\n");
        ahci_write32(inst, HBA_PxSACT(index), 0);
    }

    //Command buffer is 1024 bytes
    ahci_write32(inst, HBA_PxCLB(index), dma_base + (index * CMD_BUF_SIZE));
    ahci_write32(inst, HBA_PxCLBU(index), 0);

    //FIS buffer is 256 bytes
    ahci_write32(inst, HBA_PxFB(index), dma_base + 32 * CMD_BUF_SIZE + (index * FIS_SIZE));
    ahci_write32(inst, HBA_PxFBU(index), 0);

    //Initialize all 32 command header slots, each with its own command table
    ahci_cmd_t *cmd_entry = (ahci_cmd_t *)(dma_vaddr + (index * CMD_BUF_SIZE));
    for (int i = 0; i < 32; i++)
    {
        memset(cmd_entry, 0, sizeof(*cmd_entry));
        cmd_entry->PRDTL = 0;
        cmd_entry->commandTableBaseAddress = (dma_base + 32 * (CMD_BUF_SIZE + FIS_SIZE) +
                                              (index * 32 + i) * sizeof(ahci_cmdtable_t));
        cmd_entry->commandTableBaseAddressUpper = 0;
        cmd_entry++;
    }

    //Enable receiving FIS's
    ahci_write32(inst, HBA_PxCMD(index), ahci_read32(inst, HBA_PxCMD(index)) | HBA_PxCMD_FRE);

    //Clear the SERR register by writing ones to all implemented bits
    ahci_write32(inst, HBA_PxSERR(index), 0x07FF0F03);

    uint32_t tfd = ahci_read32(inst, HBA_PxTFD(index));

    //Ensure that the device is functional before setting the bit in the active mask
    //and enabling the HBA

    if ((tfd & (HBA_PxTFD_BSY | HBA_PxTFD_DRQ)) != 0)
        return -2; //The device is not in functioning order, TODO we might want to report this

    uint32_t ssts = ahci_read32(inst, HBA_PxSSTS(index));

    if ((ssts & HBA_PxSSTS_DET_MASK) != 3)
        return -3; //TODO report this, by writing to a virtual log file or something

    //The device is functional, mark it as so and start it up
    local_spinlock_lock(&inst->lock);
    inst->activeDevices |= (1 << index);
    inst->activeCmdBits[index] = 0;
    inst->finishedCmdBits[index] = 0;
    local_spinlock_unlock(&inst->lock);

    ahci_write32(inst, HBA_PxCMD(index), ahci_read32(inst, HBA_PxCMD(index)) | HBA_PxCMD_ST);
    return 0;
}

PRIVATE int ahci_getcmdslot(ahci_instance_t *inst, int index)
{
    local_spinlock_lock(&inst->lock);
    uint32_t cmd_slots = inst->activeCmdBits[index];

    for (int i = 0; i < 32; i++)
        if (~cmd_slots & (1 << i))
        {
            //Reserve the slot before dropping the lock so no concurrent caller
            //can hand out the same command header/table.
            inst->activeCmdBits[index] |= (1 << i);
            inst->finishedCmdBits[index] &= ~(1u << i);
            local_spinlock_unlock(&inst->lock);
            return i;
        }

    local_spinlock_unlock(&inst->lock);
    return -1;
}

PRIVATE void ahci_releaseslot(ahci_instance_t *inst, int index, int slot)
{
    local_spinlock_lock(&inst->lock);
    inst->activeCmdBits[index] &= ~(1u << slot);
    inst->finishedCmdBits[index] &= ~(1u << slot);
    local_spinlock_unlock(&inst->lock);
}

PRIVATE int ahci_readdev(ahci_instance_t *inst, int index, uint64_t loc, void *addr, uint32_t len)
{
    if (addr == NULL || len == 0 || (len % 512) != 0)
        return -1;

    //The command table holds 128 PRDT entries. Each entry is capped at 32KiB
    //(and never crosses a page boundary), so reject transfers that cannot be
    //represented rather than silently truncating them.
    const uint32_t max_len = 128u * 32768u;
    if (len > max_len)
        return -1;

    uint32_t sector_count = len / 512;
    if (sector_count == 0 || sector_count > 0xFFFF)
        return -1;

    uint32_t dma_base = (uint32_t)inst->port_dma.phys_addr;
    uintptr_t dma_vaddr = inst->port_dma.virt_addr;

    //Clear interrupt flags
    ahci_write32(inst, HBA_PxIS(index), 0xFFFFFFFF);

    int slot = ahci_getcmdslot(inst, index);
    if (slot < 0 || slot >= 32)
        return -1;

    ahci_cmd_t *ahci_cmd = (ahci_cmd_t *)(dma_vaddr + (index * CMD_BUF_SIZE));
    ahci_cmd += slot;
    memset(ahci_cmd, 0, sizeof(*ahci_cmd));

    ahci_cmdtable_t *cmd_table = (ahci_cmdtable_t *)(dma_vaddr + 32 * (CMD_BUF_SIZE + FIS_SIZE) +
                                                     (index * 32 + slot) * sizeof(ahci_cmdtable_t));
    memset(cmd_table, 0, sizeof(*cmd_table));

    //Build PRDT entries by walking the virtual buffer one page at a time and
    //coalescing physically-contiguous pages into up to 32KiB entries.
    int prdt_count = 0;
    uint32_t offset = 0;
    while (offset < len)
    {
        uintptr_t va = (uintptr_t)addr + offset;
        uint64_t pa = 0;
        if (vmem_virttophys(NULL, (intptr_t)va, (intptr_t *)&pa) != 0)
        {
            ahci_releaseslot(inst, index, slot);
            return -1;
        }

        uint32_t page_rem = 4096u - (uint32_t)(va & 0xFFFu);
        uint32_t chunk = len - offset;
        if (chunk > page_rem)
            chunk = page_rem;

        if (prdt_count > 0)
        {
            ahci_prdt_t *prev = &cmd_table->prdt[prdt_count - 1];
            uint64_t prev_base = ((uint64_t)prev->baseAddressUpper << 32) | prev->baseAddress;
            if (prev_base + prev->byteCount == pa && (prev->byteCount + chunk) <= 32768u)
            {
                prev->byteCount += chunk;
                offset += chunk;
                continue;
            }
        }

        if (prdt_count >= 128)
        {
            ahci_releaseslot(inst, index, slot);
            return -1;
        }

        cmd_table->prdt[prdt_count].baseAddress = (uint32_t)pa;
        cmd_table->prdt[prdt_count].baseAddressUpper = (uint32_t)(pa >> 32);
        cmd_table->prdt[prdt_count].rsv0 = 0;
        cmd_table->prdt[prdt_count].rsv1 = 0;
        cmd_table->prdt[prdt_count].byteCount = chunk;
        cmd_table->prdt[prdt_count].intCompletion = 0;
        prdt_count++;
        offset += chunk;
    }

    ahci_cmd->info.cfl = sizeof(register_h2d_fis_t) / sizeof(uint32_t);
    ahci_cmd->info.write = 0;
    ahci_cmd->info.atapi = 0;
    ahci_cmd->PRDTL = (uint16_t)prdt_count;
    ahci_cmd->commandTableBaseAddress = (dma_base + 32 * (CMD_BUF_SIZE + FIS_SIZE) +
                                         (index * 32 + slot) * sizeof(ahci_cmdtable_t));
    ahci_cmd->commandTableBaseAddressUpper = 0;

    register_h2d_fis_t *fis = (register_h2d_fis_t *)cmd_table->cmd_fis;
    fis->fisType = fis_type_RegisterH2D;
    fis->cmd = 1;
    fis->command = ATA_CMD_READ_DMA_EXT;
    fis->lba_lo = (uint16_t)loc;
    fis->lba_mid = (uint8_t)(loc >> 16);
    fis->lba_mid_h = (uint16_t)(loc >> 24);
    fis->lba_hi = (uint8_t)(loc >> 40);

    fis->device = 1 << 6; //LBA48 mode
    fis->count = (uint16_t)sector_count;

    //The slot was reserved (activeCmdBits set) by ahci_getcmdslot before the
    //command is handed to the HBA, so an interrupt completing it cannot see the
    //slot as free or miss the command.
    ahci_write32(inst, HBA_PxSACT(index), 1 << slot);
    ahci_write32(inst, HBA_PxCI(index), 1 << slot);

    //Wait for the command to complete, bounded by a real wall-clock timeout so a
    //stuck device cannot hang the caller forever.
    timer_timeout_t to;
    timer_timeout_start(&to, SEC(1));  //1s
    while ((ahci_read32(inst, HBA_PxCI(index)) & (1 << slot)) && !timer_timeout_expired(&to))
        ;
    if (ahci_read32(inst, HBA_PxCI(index)) & (1 << slot))
        return -1;

    ahci_releaseslot(inst, index, slot);
    return 0;
}
