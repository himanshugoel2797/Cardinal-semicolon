// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <cardinal/local_spinlock.h>

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysTaskMgr/task.h"
#include "SysTimer/timer.h"
#include "CoreNetwork/driver.h"

#include "state.h"
#include "registers.h"

// Optional MSI wake flag; the RX pump always polls so a missing or unrouted MSI
// (e.g. 82540EM INTx-only, or 82574L MSI-X without IVAR programming) is fine.
static _Atomic volatile int e1000e_isr_pending = 0;

void e1000e_intr_routine(int isr)
{
    (void)isr;
    e1000e_isr_pending = 1;
}

static void e1000e_log_mac(const uint8_t *mac)
{
    static const char hex[] = "0123456789abcdef";
    char buf[4];

    DEBUG_PRINT("[e1000e] mac=");
    for (int i = 0; i < 6; i++)
    {
        buf[0] = hex[(mac[i] >> 4) & 0xF];
        buf[1] = hex[mac[i] & 0xF];
        buf[2] = (i == 5) ? '\0' : ':';
        buf[3] = '\0';
        DEBUG_PRINT(buf);
    }
    DEBUG_PRINT("\r\n");
}

static int e1000e_alloc_dma(uintptr_t *phys_out, void **virt_out, size_t size)
{
    uintptr_t phys = physmem_alloc(0, 0,
        physmem_alloc_flags_32bit | physmem_alloc_flags_data | physmem_alloc_flags_zero,
        size);
    if (phys == PHYSMEM_NO_ALLOC)
        return -1;

    void *virt = (void *)vmem_phystovirt((intptr_t)phys, size,
        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (virt == NULL)
    {
        physmem_free(phys, size);
        return -1;
    }
    memset(virt, 0, size);

    *phys_out = phys;
    *virt_out = virt;
    return 0;
}

static void e1000e_rx_sweep(e1000e_state_t *state)
{
    for (int i = 0; i < E1000E_NRX; i++)
    {
        volatile e1000e_rx_desc_t *desc = &state->rx_ring[i];
        if ((desc->status & E1000E_RXD_STAT_DD) == 0)
            continue;

        uint16_t len = desc->length;
        if (len > E1000E_PKT_SIZE)
            len = E1000E_PKT_SIZE;

        network_rx_packet(state->net_handle,
                          state->rx_buf + (size_t)i * E1000E_PKT_SIZE,
                          (int)len);

        // Re-arm the descriptor (buffer address stays in place) and return it
        // to the NIC by advancing the tail pointer to it.
        desc->status = 0;
        desc->errors = 0;
        desc->special = 0;
        desc->length = 0;
        desc->checksum = 0;
        __asm__ volatile("" ::: "memory");
        e1000e_write32(state->memar, E1000E_RDT, (uint32_t)i);
    }
}

void e1000e_rx_poll(void *arg)
{
    e1000e_state_t *state = (e1000e_state_t *)arg;

    while (true)
    {
        e1000e_isr_pending = 0;
        (void)e1000e_read32(state->memar, E1000E_ICR); // ack (read-to-clear)
        e1000e_rx_sweep(state);
        task_yield();
        if (!e1000e_isr_pending)
            timer_busywait_ns(MS(1));
    }
}

int e1000e_link_status(void *state_ptr)
{
    e1000e_state_t *state = (e1000e_state_t *)state_ptr;
    return (e1000e_read32(state->memar, E1000E_STATUS) & E1000E_STATUS_LU) ? 1 : 0;
}

int e1000e_tx(void *state_ptr, void *packet, int len, network_device_tx_flags_t flags)
{
    (void)flags;
    if (len <= 0 || len > E1000E_PKT_SIZE)
        return -1;

    e1000e_state_t *state = (e1000e_state_t *)state_ptr;
    local_spinlock_lock(&state->lock);

    uint32_t idx = state->tx_free_idx;
    memcpy(state->tx_buf + (size_t)idx * E1000E_PKT_SIZE, packet, (size_t)len);

    volatile e1000e_tx_desc_t *desc = &state->tx_ring[idx];
    desc->length = (uint16_t)len;
    desc->cso = 0;
    desc->cmd = E1000E_TXD_CMD_EOP | E1000E_TXD_CMD_IFCS | E1000E_TXD_CMD_RS;
    desc->status = 0;
    desc->css = 0;
    desc->special = 0;
    __asm__ volatile("" ::: "memory");

    // Hand descriptor idx to the NIC: TDT = idx + 1 (mod NTX).
    e1000e_write32(state->memar, E1000E_TDT, (idx + 1) % E1000E_NTX);

    // Bounded wait for the NIC to consume the descriptor (DD set because RS is
    // set). On timeout drop the packet rather than block the network stack.
    timer_timeout_t to;
    timer_timeout_start(&to, MS(100));
    while ((desc->status & E1000E_TXD_STAT_DD) == 0)
    {
        if (timer_timeout_expired(&to))
        {
            local_spinlock_unlock(&state->lock);
            return -1;
        }
    }

    state->tx_free_idx = (idx + 1) % E1000E_NTX;
    local_spinlock_unlock(&state->lock);
    return 0;
}

static network_device_desc_t device_desc = {
    .name = "e1000e",
    .features = 0,
    .type = network_device_type_ethernet,
    .handlers.ether = {
        .tx = e1000e_tx,
        .link_status = e1000e_link_status,
    },
    .spec_features.ether = 0,
    .lock = 0,
};

void e1000e_enable_interrupts(e1000e_state_t *state)
{
    (void)e1000e_read32(state->memar, E1000E_ICR); // clear stale causes

    // Only unmask when MSI is wired; an unhandled INTx on the no-MSI path
    // (82540) could storm. The poll task covers delivery either way.
    if (state->has_msi)
        e1000e_write32(state->memar, E1000E_IMS, E1000E_IMS_VALUE);
    else
        e1000e_write32(state->memar, E1000E_IMC, 0xFFFFFFFFu);
}

int e1000e_init(e1000e_state_t *state)
{
    volatile uint8_t *mmio = state->memar;

    // Mask all interrupts, then software reset (bounded so a wedged NIC can't
    // hang boot). The reset clears CTRL.RST itself.
    e1000e_write32(mmio, E1000E_IMC, 0xFFFFFFFFu);
    e1000e_write32(mmio, E1000E_CTRL, e1000e_read32(mmio, E1000E_CTRL) | E1000E_CTRL_RST);
    {
        timer_timeout_t to;
        timer_timeout_start(&to, MS(1000));
        while (e1000e_read32(mmio, E1000E_CTRL) & E1000E_CTRL_RST)
        {
            if (timer_timeout_expired(&to))
            {
                DEBUG_PRINT("[e1000e] reset timed out\r\n");
                return -1;
            }
        }
    }

    // Mask interrupts again (reset may re-arm some), then set link up +
    // auto-speed-detect.
    e1000e_write32(mmio, E1000E_IMC, 0xFFFFFFFFu);
    e1000e_write32(mmio, E1000E_CTRL,
                   e1000e_read32(mmio, E1000E_CTRL) | E1000E_CTRL_SLU | E1000E_CTRL_ASDE);

    // Read the MAC from RAL0/RAH0 and ensure the address-valid bit is set.
    uint32_t ral = e1000e_read32(mmio, E1000E_RAL0);
    uint32_t rah = e1000e_read32(mmio, E1000E_RAH0);
    uint8_t mac[6];
    mac[0] = (uint8_t)(ral & 0xFF);
    mac[1] = (uint8_t)((ral >> 8) & 0xFF);
    mac[2] = (uint8_t)((ral >> 16) & 0xFF);
    mac[3] = (uint8_t)((ral >> 24) & 0xFF);
    mac[4] = (uint8_t)(rah & 0xFF);
    mac[5] = (uint8_t)((rah >> 8) & 0xFF);
    e1000e_write32(mmio, E1000E_RAL0, ral);
    e1000e_write32(mmio, E1000E_RAH0, rah | E1000E_RAH_AV);
    e1000e_log_mac(mac);

    // Allocate rings + buffers (<4GiB phys for the 82540).
    void *rx_ring_v = NULL;
    void *tx_ring_v = NULL;
    void *rx_buf_v = NULL;
    void *tx_buf_v = NULL;
    if (e1000e_alloc_dma(&state->rx_ring_phys, &rx_ring_v, E1000E_RX_RING_SIZE) != 0 ||
        e1000e_alloc_dma(&state->tx_ring_phys, &tx_ring_v, E1000E_TX_RING_SIZE) != 0 ||
        e1000e_alloc_dma(&state->rx_buf_phys, &rx_buf_v, E1000E_RX_BUF_SIZE) != 0 ||
        e1000e_alloc_dma(&state->tx_buf_phys, &tx_buf_v, E1000E_TX_BUF_SIZE) != 0)
    {
        DEBUG_PRINT("[e1000e] DMA buffer alloc failed\r\n");
        return -1;
    }

    state->rx_ring = (volatile e1000e_rx_desc_t *)rx_ring_v;
    state->tx_ring = (volatile e1000e_tx_desc_t *)tx_ring_v;
    state->rx_buf = (uint8_t *)rx_buf_v;
    state->tx_buf = (uint8_t *)tx_buf_v;

    // Initialise the RX/TX descriptor rings (one 2048-byte buffer per slot).
    for (int i = 0; i < E1000E_NRX; i++)
    {
        uintptr_t addr = state->rx_buf_phys + (uintptr_t)i * E1000E_PKT_SIZE;
        state->rx_ring[i].buf_lo = (uint32_t)addr;
        state->rx_ring[i].buf_hi = (uint32_t)(addr >> 32);
        state->rx_ring[i].length = 0;
        state->rx_ring[i].checksum = 0;
        state->rx_ring[i].status = 0;
        state->rx_ring[i].errors = 0;
        state->rx_ring[i].special = 0;
    }
    for (int i = 0; i < E1000E_NTX; i++)
    {
        uintptr_t addr = state->tx_buf_phys + (uintptr_t)i * E1000E_PKT_SIZE;
        state->tx_ring[i].buf_lo = (uint32_t)addr;
        state->tx_ring[i].buf_hi = (uint32_t)(addr >> 32);
        state->tx_ring[i].length = 0;
        state->tx_ring[i].cso = 0;
        state->tx_ring[i].cmd = 0;
        state->tx_ring[i].status = 0;
        state->tx_ring[i].css = 0;
        state->tx_ring[i].special = 0;
    }

    // Program the RX ring. RDH=0, RDT=last descriptor: the NIC fills [RDH..RDT].
    e1000e_write32(mmio, E1000E_RDBAL, (uint32_t)state->rx_ring_phys);
    e1000e_write32(mmio, E1000E_RDBAH, (uint32_t)(state->rx_ring_phys >> 32));
    e1000e_write32(mmio, E1000E_RDLEN, E1000E_RX_RING_SIZE);
    e1000e_write32(mmio, E1000E_RDH, 0);
    e1000e_write32(mmio, E1000E_RDT, E1000E_NRX - 1);
    e1000e_write32(mmio, E1000E_RCTL,
                   E1000E_RCTL_EN | E1000E_RCTL_BAM | E1000E_RCTL_SECRC |
                       E1000E_RCTL_BSIZE_2048);

    // Program the TX ring. TDH=TDT=0 (empty).
    e1000e_write32(mmio, E1000E_TDBAL, (uint32_t)state->tx_ring_phys);
    e1000e_write32(mmio, E1000E_TDBAH, (uint32_t)(state->tx_ring_phys >> 32));
    e1000e_write32(mmio, E1000E_TDLEN, E1000E_TX_RING_SIZE);
    e1000e_write32(mmio, E1000E_TDH, 0);
    e1000e_write32(mmio, E1000E_TDT, 0);
    e1000e_write32(mmio, E1000E_TIPG, E1000E_TIPG_VALUE);
    e1000e_write32(mmio, E1000E_TCTL,
                   E1000E_TCTL_EN | E1000E_TCTL_PSP | E1000E_TCTL_CT | E1000E_TCTL_COLD);

    state->tx_free_idx = 0;
    state->lock = 0;
    state->has_msi = 0;

    for (int i = 0; i < 6; i++)
        device_desc.mac[i] = mac[i];
    device_desc.state = (void *)state;
    if (network_register(&device_desc, &state->net_handle) != 0)
    {
        DEBUG_PRINT("[e1000e] network_register failed\r\n");
        return -1;
    }

    uint32_t status = e1000e_read32(mmio, E1000E_STATUS);
    DEBUG_PRINT("[e1000e] link=");
    DEBUG_PRINT((status & E1000E_STATUS_LU) ? "up" : "down");
    DEBUG_PRINT("\r\n");
    DEBUG_PRINT("[e1000e] registered\r\n");

    (void)e1000e_read32(mmio, E1000E_ICR); // clear stale causes
    return 0;
}
