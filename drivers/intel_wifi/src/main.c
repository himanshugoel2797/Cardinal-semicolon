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
#include "pci/pci_irq.h"

#include "if_iwmreg.h"

#include "devices.h"
#include "device_helpers.h"
#include "constants.h"

static iwifi_dev_state_t *g_state;

static void intr_handler(int intr_num) {
    intr_num = 0;

    uint32_t cur_ints = iwifi_read32(g_state, IWM_CSR_INT_MASK);
    iwifi_write32(g_state, IWM_CSR_INT_MASK, 0);
    uint32_t handled_ints = iwifi_read32(g_state, IWM_CSR_INT) & cur_ints;

    DEBUG_PRINT("WiFi interrupt!\r\n");
    if(handled_ints & IWM_CSR_INT_BIT_FH_TX) {
        DEBUG_PRINT("FH_TX Interrupt!");
        g_state->fh_tx_int = 1;
    }

    if(handled_ints & IWM_CSR_INT_BIT_ALIVE) {
        DEBUG_PRINT("ALIVE Interrupt!");
    }

    if(handled_ints & IWM_CSR_INT_BIT_RF_KILL) {
        DEBUG_PRINT("RF KILL Interrupt!");
        if(iwifi_check_rfkill(g_state))
            DEBUG_PRINT("RF KILL ON!");
    }

    if(handled_ints & IWM_CSR_INT_BIT_HW_ERR) {
        DEBUG_PRINT("HW ERR Interrupt!");
    }

    if(handled_ints & IWM_CSR_INT_BIT_SW_ERR) {
        DEBUG_PRINT("SW ERR Interrupt!");
    }

    if(handled_ints & IWM_CSR_INT_BIT_WAKEUP) {
        DEBUG_PRINT("WAKEUP Interrupt!");
    }

    //Acknowledge all pending interrupts
    iwifi_write32(g_state, IWM_CSR_INT, handled_ints);
    iwifi_write32(g_state, IWM_CSR_INT_MASK, cur_ints);
}

int module_init(void *ecam_addr) {
    pci_config_t *device = (pci_config_t*)vmem_phystovirt((intptr_t)ecam_addr, KiB(4), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);

    //enable pci memory space decode and bus master
    device->command.mem_space = 1;
    device->command.busmaster = 1;

    //identify the device
    iwifi_dev_state_t *dev_state = malloc(sizeof(iwifi_dev_state_t));
    if(dev_state == NULL) {
        DEBUG_PRINT("iwifi out of memory allocating state!\r\n");
        return -1;
    }
    memset(dev_state, 0, sizeof(iwifi_dev_state_t));
    if(iwifi_getdevice(device->deviceID, &dev_state->device) != 0) {
        DEBUG_PRINT("iwifi driver loaded for unsupported device!");
        free(dev_state);
        return 0;
    }
    g_state = dev_state;

    //interrupt setup
    int int_val = pci_setup_msi(device, interrupt_flags_none);

    if(int_val < 0)
        DEBUG_PRINT("NO MSI\r\n");
    else
        interrupt_register_handler(int_val, intr_handler);

    //figure out which bar to use
    uint64_t bar = pci_first_mmio_bar(device);
    if(bar == 0) {
        DEBUG_PRINT("iwifi invalid MMIO BAR; aborting.\r\n");
        g_state = NULL;
        free(dev_state);
        return -1;
    }
    dev_state->bar_phys = (uintptr_t)bar;
    dev_state->bar = (uint8_t*)vmem_phystovirt((intptr_t)bar, KiB(4), vmem_flags_rw | vmem_flags_uncached | vmem_flags_kernel);
    if(dev_state->bar == NULL) {
        DEBUG_PRINT("iwifi failed to map MMIO BAR; aborting.\r\n");
        g_state = NULL;
        free(dev_state);
        return -1;
    }

    //Read basic device info
    dev_state->hw_rev = iwifi_read32(dev_state, IWM_CSR_HW_REV);

    //Setup the device
    iwifi_prepare(dev_state);

    //Allocate and configure memory for firmware transfer, kw, tx scheduler, tx, rx
    size_t tx_sched_rings_sz = IWM_MVM_MAX_QUEUES * sizeof(struct iwm_agn_scd_bc_tbl); //1024-byte aligned
    size_t kw_page_sz = 4096;  //4096 byte aligned
    size_t rx_rings_sz = RX_RING_COUNT * sizeof(uint32_t) + sizeof(struct iwm_rb_status); //256-byte aligned
    size_t tx_rings_sz = IWM_MVM_MAX_QUEUES * TX_RING_COUNT * sizeof(struct iwm_tfd);
    size_t tx_cmd_rings_sz = IWM_MVM_MAX_QUEUES * ACTIVE_TX_RING_COUNT * sizeof(struct iwm_device_cmd); //256-byte aligned
    size_t rx_bufs_sz = RX_RING_COUNT * RBUF_SZ;

    tx_sched_rings_sz = ALIGN_UP(tx_sched_rings_sz, 4096);
    rx_rings_sz = ALIGN_UP(rx_rings_sz, 4096);
    tx_rings_sz = ALIGN_UP(tx_rings_sz, 4096);
    tx_cmd_rings_sz = ALIGN_UP(tx_cmd_rings_sz, 4096);
    rx_bufs_sz = ALIGN_UP(rx_bufs_sz, 4096);

    //Allocate memory (zeroed so no stale descriptors/rings are visible to HW)
    iwifi_addr_t *dmamems[6] = {
        &dev_state->tx_sched_mem, &dev_state->kw_mem, &dev_state->rx_mem,
        &dev_state->tx_mem, &dev_state->tx_cmd_mem, &dev_state->rx_bufs_mem
    };
    size_t dmasizes[6] = {
        tx_sched_rings_sz, kw_page_sz, rx_rings_sz,
        tx_rings_sz, tx_cmd_rings_sz, rx_bufs_sz
    };
    int dma_count = 0;
    for(int i = 0; i < 6; i++) {
        dmamems[i]->paddr = physmem_alloc(0, 0, physmem_alloc_flags_32bit | physmem_alloc_flags_data | physmem_alloc_flags_zero, dmasizes[i]);
        if(dmamems[i]->paddr == PHYSMEM_NO_ALLOC) {
            DEBUG_PRINT("[iwm] Out of memory allocating DMA rings.\r\n");
            for(int j = 0; j < dma_count; j++)
                physmem_free(dmamems[j]->paddr, dmasizes[j]);
            g_state = NULL;
            free(dev_state);
            return -1;
        }
        dma_count++;
    }

    for(int i = 0; i < 6; i++) {
        dmamems[i]->vaddr = (uint8_t*)vmem_phystovirt((intptr_t)dmamems[i]->paddr, dmasizes[i], vmem_flags_uncached | vmem_flags_rw | vmem_flags_kernel);
        if(dmamems[i]->vaddr == NULL) {
            DEBUG_PRINT("[iwm] Failed to map DMA ring.\r\n");
            for(int j = 0; j < 6; j++)
                physmem_free(dmamems[j]->paddr, dmasizes[j]);
            g_state = NULL;
            free(dev_state);
            return -1;
        }
    }

    memset(dev_state->tx_sched_mem.vaddr, 0, tx_sched_rings_sz);
    memset(dev_state->kw_mem.vaddr, 0, kw_page_sz);
    memset(dev_state->rx_mem.vaddr, 0, rx_rings_sz);
    memset(dev_state->tx_mem.vaddr, 0, tx_rings_sz);
    memset(dev_state->tx_cmd_mem.vaddr, 0, tx_cmd_rings_sz);
    memset(dev_state->rx_bufs_mem.vaddr, 0, rx_bufs_sz);

    //Setup the rx memory
    uint32_t *rx_ring = (uint32_t*)dev_state->rx_mem.vaddr;
    for(int i = 0; i < RX_RING_COUNT; i++)
        rx_ring[i] = dev_state->rx_bufs_mem.paddr + i * RBUF_SZ;

    dev_state->rx_status_mem.vaddr = dev_state->rx_mem.vaddr + RX_RING_COUNT * sizeof(uint32_t);
    dev_state->rx_status_mem.paddr = dev_state->rx_mem.paddr + RX_RING_COUNT * sizeof(uint32_t);

    //Start the hw
    iwifi_hw_start(dev_state);

    //Load and setup the firmware
    int err = 0;
    if((err = iwifi_fw_init(dev_state)) != 0) {
        DEBUG_PRINT("WiFi init failed!\r\n");
        return err;
    }

    //Test the LEDs, as a visual debugging response

    //Find all supported channels and frequency bands

    DEBUG_PRINT("Wifi ready!\r\n");
    //Register device to network stack

    //Perform a scan to test the implementation, listing all detected wifi networks

    return 0;
}