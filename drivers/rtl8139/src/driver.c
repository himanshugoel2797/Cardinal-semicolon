/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdint.h>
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

static void rtl8139_drain_rx(rtl8139_state_t *state)
{
    //Drain completed packets from the 64KiB RX ring. The NIC writes a 4-byte
    //header (status, length) followed by the frame; length includes the 4-byte
    //CRC. We clear the header status after consuming so a later wrap does not
    //re-deliver stale entries.
    while (true)
    {
        uint32_t off = state->rx_offset & 0xFFFFu;
        uint8_t *pkt = state->rx_buffer + off;
        uint16_t status = (uint16_t)(pkt[0] | ((uint16_t)pkt[1] << 8));
        if (!(status & 0x1)) //ROK not set: no complete packet at read pointer
            break;

        uint16_t pkt_len = (uint16_t)(pkt[2] | ((uint16_t)pkt[3] << 8));
        bool ok = (status & 0x3E) == 0 && pkt_len >= 4 &&
                  (off + 4u + (uint32_t)pkt_len) <= (uint32_t)RX_BUFFER_SIZE;
        int payload_len = (int)pkt_len - 4;
        if (ok && payload_len > 0)
        {
            //Copy out before clearing the header in case the ring wraps.
            network_rx_packet(state->net_handle, pkt + 4, payload_len);
        }

        pkt[0] = 0;
        pkt[1] = 0;

        uint32_t advance = (4u + (uint32_t)pkt_len + 3u) & ~3u;
        uint32_t new_off = (off + advance) % 65536u;
        state->rx_offset = new_off;
        *(volatile uint16_t *)(state->memar + CAPR_REG) = (uint16_t)((new_off - 16u) & 0xFFFFu);
    }
}

void rtl8139_intr_handler(rtl8139_state_t *state)
{
    while (true)
    {
        uint16_t isr;
        local_spinlock_lock(&state->lock);
        isr = *(volatile uint16_t *)(state->memar + ISR_REG);
        if (isr != 0)
            *(volatile uint16_t *)(state->memar + ISR_REG) = isr;
        local_spinlock_unlock(&state->lock);

        if (isr & INTR_ROK)
            rtl8139_drain_rx(state);

        //halt(); //stop after each iteration to allow other tasks to work, swap for yield later
        task_yield();
    }
}

int rtl8139_linkstatus(void *state)
{
    rtl8139_state_t *device = (rtl8139_state_t *)state;
    return ~(device->memar[MEDIA_STATUS_REG] >> 2) & 1;
}

int rtl8139_tx(void *state, void *packet, int len, network_device_tx_flags_t gso)
{
    gso = 0;
    if ((len > TX_DESC_SIZE) || (len <= 0))
        return -1;

    rtl8139_state_t *device = (rtl8139_state_t *)state;

    //Serialise the entire wait/select/copy/start sequence. Otherwise two
    //concurrent senders could wait on the same descriptor and then transmit
    //from the same slot after the index is advanced.
    local_spinlock_lock(&device->lock);

    uint8_t idx = device->free_tx_buf_idx;
    volatile uint32_t *tx_sts = (volatile uint32_t *)(device->memar + TX_STS_REG(idx));

    //Wait for the previous transmission on this descriptor to finish, bounded
    //by a real wall-clock timeout. The status register is 32-bit (OWN bit 13,
    //TOK bit 15); reading a single byte made the wait always time out.
    uint32_t sts = *tx_sts;
    if ((sts & 0xFFFu) != 0) //descriptor has been used before
    {
        timer_timeout_t to;
        timer_timeout_start(&to, MS(100)); //100ms (a TX completes in us)
        while ((sts = *tx_sts) & TX_STS_OWN)
        {
            if (timer_timeout_expired(&to))
            {
                local_spinlock_unlock(&device->lock);
                return -1;
            }
        }
        if (!(sts & TX_STS_TOK))
        {
            local_spinlock_unlock(&device->lock);
            return -1;
        }
    }

    memcpy(device->tx_buffer[idx], packet, len);
    *tx_sts = (uint32_t)(len & 0xFFF); //starts the transmission
    device->free_tx_buf_idx = (uint8_t)((idx + 1) % 4);

    local_spinlock_unlock(&device->lock);
    return 0;
}

static network_device_desc_t device_desc = {
    .name = "RTL8139",
    .features = 0,
    .type = network_device_type_ethernet,
    .handlers.ether = {
        .tx = rtl8139_tx,
        .link_status = rtl8139_linkstatus,
    },
    .spec_features.ether = 0,
    .lock = 0,
};

//Setup this device
int rtl8139_init(rtl8139_state_t *state)
{
    //Power on
    state->memar[CONFIG_1_REG] = 0;

    //Reset, bounded by a real wall-clock timeout so a wedged/absent NIC can't
    //hang boot. The reset bit self-clears within microseconds on real hardware.
    state->memar[CMD_REG] = CMD_RST_VAL;
    {
        timer_timeout_t to;
        timer_timeout_start(&to, MS(100));  //100ms
        while (state->memar[CMD_REG] & CMD_RST_VAL)
        {
            if (timer_timeout_expired(&to))
            {
                DEBUG_PRINT("[RTL8139] Reset timed out.\r\n");
                return -1;
            }
        }
    }

    //Allocate physical memory for the network buffers
    uintptr_t buffer_phys = physmem_alloc(0, 0, physmem_alloc_flags_data | physmem_alloc_flags_zero | physmem_alloc_flags_32bit, RX_BUFFER_SIZE + TX_BUFFER_SIZE);
    if (buffer_phys == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[RTL8139] Out of memory allocating network buffers.\r\n");
        return -1;
    }
    intptr_t buffer_virt = vmem_phystovirt((intptr_t)buffer_phys, RX_BUFFER_SIZE + TX_BUFFER_SIZE, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);

    state->rx_buffer_phys = buffer_phys;

    for (int i = 0; i < 4; i++)
        state->tx_buffer_phys[i] = buffer_phys + RX_BUFFER_SIZE + TX_DESC_SIZE * i;

    state->rx_buffer = (uint8_t *)buffer_virt;

    for (int i = 0; i < 4; i++)
        state->tx_buffer[i] = (uint8_t *)(buffer_virt + RX_BUFFER_SIZE + TX_DESC_SIZE * i);

    memset(state->rx_buffer, 0, RX_BUFFER_SIZE + TX_BUFFER_SIZE);

    if (state->rx_buffer_phys & ~0xffffffff)
    {
        DEBUG_PRINT("[RTL8139] Unable to allocate 32-bit physical memory for this device!\r\n");
        physmem_free(buffer_phys, RX_BUFFER_SIZE + TX_BUFFER_SIZE);
        return -1;
    }

    //Start the receiver and transmitter
    state->free_tx_buf_idx = 0;
    state->rx_offset = 0;
    state->lock = 0;
    state->memar[CMD_REG] |= CMD_TX_EN | CMD_RX_EN;

    //Set the rx buffer
    *(uint32_t *)&state->memar[RBSTART_REG] = (uint32_t)state->rx_buffer_phys;

    //Set the tx buffers
    for (int i = 0; i < 4; i++)
        *(uint32_t *)&state->memar[TX_ADDR_REG(i)] = (uint32_t)(state->tx_buffer_phys[i]);

    //Configure interrupts
    //*(uint16_t *)&state->memar[IMR_REG] = (INTR_ROK | INTR_TOK | INTR_TIMEOUT);

    //Configure receiver
    *(uint32_t *)&state->memar[RCR_REG] = RCR_RCV_PHYSMATCH | RCR_RCV_MULTICAST | RCR_RCV_BROADCAST | RCR_WRAP | RCR_RX_BUFLEN_64K;

    //Configure transmitter
    *(uint32_t *)&state->memar[TX_CFG_REG] = (*(uint32_t *)&state->memar[TX_CFG_REG] & 0x03080000) /*Preserve IFG*/ | (6 << 8) /*Max DMA Burst = 1024*/;

    //Register to network service only after the hardware is fully configured.
    device_desc.state = (void *)state;
    network_register(&device_desc, &state->net_handle);

    return 0;
}