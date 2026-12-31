/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdlib.h>
#include <string.h>

#include <cardinal/local_spinlock.h>

#include "virtio.h"
#include "net.h"

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysTaskMgr/task.h"
#include "SysTimer/timer.h"

#include "CoreNetwork/driver.h"

static virtio_net_driver_state_t device;
static virtio_poll_state_t net_poll_state;

static void virtio_net_resphandler(virtio_virtq_cmd_state_t *cmd);

static void intrpt_handler(int idx)
{
    idx = 0;
    virtio_poll_signal(&net_poll_state);
}

static void net_poll_cb(void *ctx)
{
    ctx = NULL;

    if (!device.ready || device.common_state == NULL)
        return;

    DEBUG_PRINT("VirtioNet Interrupt!\r\n");

    //acknowledge transmitted packets
    virtio_accept_used(device.common_state, VIRTIO_NET_Q_TX);

    //forward received packets
    virtio_accept_used(device.common_state, VIRTIO_NET_Q_RX);
}

static void virtio_task_handler(void *arg)
{
    arg = NULL;
    virtio_run_poll_loop(&net_poll_state, net_poll_cb, NULL);
}

// Re-arm one exact RX descriptor slot. Unlike virtio_addresponse(), which
// always picks the next slot at avail_idx, this puts the completed slot back on
// the available ring so out-of-order completions re-post the right buffer.
static bool net_rx_post_slot(uint16_t slot, uint8_t *buf, uint32_t len)
{
    virtio_net_driver_state_t *dev = &device;
    virtio_state_t *st = dev->common_state;

    if (st == NULL || st->common_cfg == NULL || st->cmds == NULL ||
        st->cmds[VIRTIO_NET_Q_RX] == NULL || dev->rx_desc == NULL ||
        dev->rx_avail == NULL || dev->rx_qlen == 0 || slot >= dev->rx_qlen ||
        buf == NULL || len == 0)
        return false;

    local_spinlock_lock(&st->cmd_lock);
    virtio_virtq_cmd_state_t *cmd = &st->cmds[VIRTIO_NET_Q_RX][slot];
    if (cmd->waiting && !cmd->finished)
    {
        local_spinlock_unlock(&st->cmd_lock);
        return false;
    }

    cmd->waiting = true;
    cmd->finished = false;
    cmd->q = VIRTIO_NET_Q_RX;
    cmd->idx = (int)slot;
    cmd->used_len = 0;
    cmd->handler = virtio_net_resphandler;

    cmd->cmd.virt = NULL;
    cmd->cmd.phys = 0;
    cmd->cmd.len = 0;
    cmd->resp.virt = buf;
    cmd->resp.phys = (intptr_t)(dev->rx_buf_phys + (uintptr_t)slot * KiB(2));
    cmd->resp.len = len;

    virtq_desc_t *desc = &dev->rx_desc[slot];
    desc->addr = (uint64_t)cmd->resp.phys;
    desc->len = len;
    desc->flags = VIRTQ_DESC_F_WRITE;
    desc->next = 0;

    uint16_t aidx = dev->rx_avail->idx;
    dev->rx_avail->ring[aidx % dev->rx_qlen] = slot;
    __sync_synchronize();
    dev->rx_avail->idx = (uint16_t)(aidx + 1);
    __sync_synchronize();
    local_spinlock_unlock(&st->cmd_lock);
    return true;
}

static void virtio_net_resphandler(virtio_virtq_cmd_state_t *cmd)
{
    if (cmd == NULL || cmd->resp.virt == NULL)
        return;

    DEBUG_PRINT("Package Received!\r\n");

    uint8_t *resp_u8 = (uint8_t *)cmd->resp.virt;

    // Derive the real frame length from the used-ring length the device
    // reported, rather than a fixed guess: the buffer holds [virtio_net hdr]
    // [ethernet frame], so the frame is used_len - the virtio header. Clamp to
    // the data region of the 2KiB rx buffer so a bogus length can never make the
    // stack read past the buffer.
    int frame_len = (int)cmd->used_len - (int)sizeof(virtio_net_cmd_hdr_t);
    int max_frame = (int)(KiB(2) - sizeof(virtio_net_cmd_hdr_t));
    if (frame_len > max_frame)
        frame_len = max_frame;
    if (frame_len > 0 && device.handle != NULL)
        network_rx_packet(device.handle, resp_u8 + sizeof(virtio_net_cmd_hdr_t), frame_len);

    uint16_t slot = (uint16_t)cmd->idx;
    if (slot >= device.rx_qlen)
        return;

    memset(resp_u8, 0, KiB(2));
    if (!net_rx_post_slot(slot, resp_u8, KiB(2)))
    {
        DEBUG_PRINT("[VirtioNet] RX re-post failed\r\n");
        return;
    }
    virtio_notify(device.common_state, VIRTIO_NET_Q_RX);
}

int virtio_net_sendpacket(void *state, void *packet, int len, network_device_tx_flags_t gso)
{
    (void)gso;

    if (state == NULL || (packet == NULL && len > 0) || len < 0)
        return -1;

    // Each TX slot is a fixed 2KiB buffer holding [virtio_net header][frame];
    // reject anything that would overflow it before touching the slot.
    int max_payload = (int)KiB(2) - (int)sizeof(virtio_net_cmd_hdr_t);
    if (len > max_payload)
        return -1;

    virtio_net_driver_state_t *dev = (virtio_net_driver_state_t *)state;
    if (!dev->ready || dev->common_state == NULL || dev->tx_buf_virt == NULL ||
        dev->tx_avail == NULL || dev->tx_qlen == 0)
        return -1;

    timer_timeout_t to;
    timer_timeout_start(&to, MS(100));

    for (;;)
    {
        local_spinlock_lock(&dev->tx_lock);
        if (!dev->ready || dev->common_state == NULL || dev->tx_avail == NULL ||
            dev->tx_qlen == 0)
        {
            local_spinlock_unlock(&dev->tx_lock);
            return -1;
        }

        int qlen = (int)dev->tx_qlen;
        int slot = dev->avail_idx[VIRTIO_NET_Q_TX] % qlen;
        if (slot < 0)
            slot += qlen;
        virtio_virtq_cmd_state_t *cmd = &dev->qstate[VIRTIO_NET_Q_TX][slot];
        bool completing_here = dev->common_state->completing &&
                               dev->common_state->completing_q == VIRTIO_NET_Q_TX &&
                               dev->common_state->completing_slot == slot;
        bool busy = (cmd->waiting && !cmd->finished) || completing_here;
        if (!busy)
        {
            uint8_t *data_buf = dev->tx_buf_virt + (size_t)slot * KiB(2);
            virtio_net_cmd_hdr_t *hdr = (virtio_net_cmd_hdr_t *)data_buf;

            memset(hdr, 0, sizeof(*hdr));
            hdr->flags = 0;
            hdr->gso_type = VIRTIO_NET_GSO_NONE;
            hdr->hdr_len = 0;
            hdr->gso_sz = 0;
            hdr->csum_start = 0;
            hdr->csum_offset = 0;
            hdr->num_buffers = 0;
            if (len > 0)
                memcpy(data_buf + sizeof(virtio_net_cmd_hdr_t), packet, (size_t)len);
            __sync_synchronize();

            // virtio_postcmd_noresp() has no return value; detect failure by
            // checking whether the available ring actually advanced.
            uint16_t before = dev->tx_avail->idx;
            virtio_postcmd_noresp(dev->common_state, VIRTIO_NET_Q_TX, data_buf,
                                  len + (int)sizeof(virtio_net_cmd_hdr_t), NULL);
            __sync_synchronize();
            uint16_t after = dev->tx_avail->idx;
            local_spinlock_unlock(&dev->tx_lock);

            if (after == before)
            {
                DEBUG_PRINT("[VirtioNet] TX submission failed\r\n");
                return -1;
            }
            virtio_notify(dev->common_state, VIRTIO_NET_Q_TX);
            return 0;
        }
        local_spinlock_unlock(&dev->tx_lock);

        // Retire completed TX slots without holding the TX lock (and never with
        // interrupts disabled), then wait a bounded time for the slot.
        virtio_accept_used(dev->common_state, VIRTIO_NET_Q_TX);
        if (timer_timeout_expired(&to))
        {
            DEBUG_PRINT("[VirtioNet] TX queue full timeout\r\n");
            return -1;
        }
        __asm__ volatile("pause");
    }
}

int virtio_net_linkstatus(void *state)
{
    if (state == NULL)
        return 0;
    virtio_net_driver_state_t *dev = (virtio_net_driver_state_t *)state;
    if (!dev->ready || dev->cfg == NULL)
        return 0;
    if (!dev->status_feature)
        return 1;
    return (dev->cfg->status & VIRTIO_NET_S_LINK_UP) != 0;
}

static network_device_desc_t device_desc = {
    .name = "Virtio Net",
    .state = (void *)&device,
    .features = 0,
    .type = network_device_type_ethernet,
    .handlers.ether = {
        .tx = virtio_net_sendpacket,
        .link_status = virtio_net_linkstatus,
    },
    .spec_features.ether = 0,
    .lock = 0,
};

static void virtio_net_cleanup(void)
{
    device.ready = false;
    virtio_poll_set_inited(&net_poll_state, 0);
    virtio_poll_set_signalled(&net_poll_state, 0);

    if (device.common_state != NULL)
    {
        virtio_shutdown(device.common_state);
        device.common_state = NULL;
    }
    if (device.rx_buf_size != 0)
    {
        physmem_free(device.rx_buf_phys, device.rx_buf_size);
        device.rx_buf_size = 0;
    }
    if (device.tx_buf_size != 0)
    {
        physmem_free(device.tx_buf_phys, device.tx_buf_size);
        device.tx_buf_size = 0;
    }
    device.rx_buf_phys = 0;
    device.rx_buf_virt = NULL;
    device.tx_buf_phys = 0;
    device.tx_buf_virt = NULL;
    device.rx_desc = NULL;
    device.rx_avail = NULL;
    device.tx_avail = NULL;
    device.rx_qlen = 0;
    device.tx_qlen = 0;
    device.cfg = NULL;
    device.handle = NULL;

    for (int i = 0; i < VIRTIO_NET_QUEUE_CNT; i++)
    {
        if (device.qstate[i] != NULL)
        {
            free(device.qstate[i]);
            device.qstate[i] = NULL;
        }
        device.avail_idx[i] = 0;
        device.used_idx[i] = 0;
    }
}

int module_init(void *ecam)
{
    memset(&device, 0, sizeof(device));
    device.tx_lock = 0;
    device_desc.features = 0;
    device_desc.spec_features.ether = 0;
    memset(device_desc.mac, 0, sizeof(device_desc.mac));
    virtio_poll_set_signalled(&net_poll_state, 0);
    virtio_poll_set_inited(&net_poll_state, 0);
    virtio_poll_set_poll_always(&net_poll_state, 0);
    net_poll_state.queue_avl = 0;

    if (ecam == NULL)
    {
        DEBUG_PRINT("[VirtioNet] no device present\r\n");
        return 0;
    }

    for (int i = 0; i < VIRTIO_NET_QUEUE_CNT; i++)
    {
        device.qstate[i] = malloc(sizeof(virtio_virtq_cmd_state_t) * VIRTIO_NET_QUEUE_LEN);
        if (device.qstate[i] == NULL)
        {
            DEBUG_PRINT("[VirtioNet] out of memory allocating queue state\r\n");
            goto fail;
        }
        memset(device.qstate[i], 0, sizeof(virtio_virtq_cmd_state_t) * VIRTIO_NET_QUEUE_LEN);
        device.avail_idx[i] = 0;
        device.used_idx[i] = 0;
    }

    device.common_state = virtio_initialize(ecam, intrpt_handler, device.qstate, device.avail_idx, device.used_idx);
    if (device.common_state == NULL)
    {
        DEBUG_PRINT("[VirtioNet] virtio transport initialization failed\r\n");
        goto fail;
    }
    if (device.common_state->common_cfg == NULL || device.common_state->dev_cfg == NULL)
    {
        DEBUG_PRINT("[VirtioNet] missing common or device config\r\n");
        goto fail;
    }
    device.cfg = (virtio_net_cfg_t *)device.common_state->dev_cfg;

    uint32_t features_lo = virtio_getfeatures(device.common_state, 0);
    uint32_t features_hi = virtio_getfeatures(device.common_state, 1);
    if ((features_hi & 1u) == 0)
    {
        DEBUG_PRINT("[VirtioNet] VIRTIO_F_VERSION_1 not offered\r\n");
        goto fail;
    }

    // Only request optional low-word features the device actually offers. We
    // do not advertise checksum offload since the TX path emits plain headers.
    uint32_t want_lo = features_lo & (VIRTIO_NET_F_STATUS | VIRTIO_NET_F_MAC);
    virtio_setfeatures(device.common_state, 1, 1u);
    virtio_setfeatures(device.common_state, 0, want_lo);
    if (!virtio_features_ok(device.common_state))
    {
        DEBUG_PRINT("[VirtioNet] device rejected FEATURES_OK\r\n");
        goto fail;
    }
    device.status_feature = (want_lo & VIRTIO_NET_F_STATUS) != 0;
    device.checksum_offload = false;

    for (int i = 0; i < VIRTIO_NET_QUEUE_CNT; i++)
    {
        void *qbase = virtio_setupqueue(device.common_state, i, VIRTIO_NET_QUEUE_LEN);
        if (qbase == NULL)
        {
            DEBUG_PRINT("[VirtioNet] queue setup failed\r\n");
            goto fail;
        }
        device.common_state->common_cfg->queue_select = (uint16_t)i;
        uint16_t qlen = device.common_state->common_cfg->queue_size;
        if (qlen == 0 || qlen > VIRTIO_NET_QUEUE_LEN)
        {
            DEBUG_PRINT("[VirtioNet] invalid queue size\r\n");
            goto fail;
        }
        uint8_t *base = (uint8_t *)qbase;
        if (i == VIRTIO_NET_Q_RX)
        {
            device.rx_qlen = qlen;
            device.rx_desc = (virtq_desc_t *)base;
            device.rx_avail = (virtq_avail_t *)(base + virtio_queue_avail_offset(qlen));
        }
        else
        {
            device.tx_qlen = qlen;
            device.tx_avail = (virtq_avail_t *)(base + virtio_queue_avail_offset(qlen));
        }
    }

    virtio_driver_ok(device.common_state);

    // Fill the receive virtq with buffers: only as many as the negotiated queue
    // actually holds, and fail init if any submission cannot be queued.
    size_t rx_bytes = ALIGN_UP((size_t)device.rx_qlen * KiB(2), KiB(4));
    device.rx_buf_phys = physmem_alloc(0, 0, physmem_alloc_flags_data, rx_bytes);
    if (device.rx_buf_phys == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[Virtio-Net] Out of memory allocating RX buffer.\r\n");
        goto fail;
    }
    device.rx_buf_size = rx_bytes;
    device.rx_buf_virt = (uint8_t *)vmem_phystovirt((intptr_t)device.rx_buf_phys, rx_bytes,
                                                    vmem_flags_uncached | vmem_flags_rw | vmem_flags_kernel);
    if (device.rx_buf_virt == NULL)
    {
        DEBUG_PRINT("[Virtio-Net] Failed to map RX buffer.\r\n");
        goto fail;
    }
    memset(device.rx_buf_virt, 0, rx_bytes);

    for (int i = 0; i < (int)device.rx_qlen; i++)
    {
        uint8_t *buf = device.rx_buf_virt + (size_t)i * KiB(2);
        if (!net_rx_post_slot((uint16_t)i, buf, KiB(2)))
        {
            DEBUG_PRINT("[Virtio-Net] Failed to post RX buffer.\r\n");
            goto fail;
        }
    }

    //Allocate tx buffer
    size_t tx_bytes = ALIGN_UP((size_t)device.tx_qlen * KiB(2), KiB(4));
    device.tx_buf_phys = physmem_alloc(0, 0, physmem_alloc_flags_data, tx_bytes);
    if (device.tx_buf_phys == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[Virtio-Net] Out of memory allocating TX buffer.\r\n");
        goto fail;
    }
    device.tx_buf_size = tx_bytes;
    device.tx_buf_virt = (uint8_t *)vmem_phystovirt((intptr_t)device.tx_buf_phys, tx_bytes,
                                                    vmem_flags_uncached | vmem_flags_rw | vmem_flags_kernel);
    if (device.tx_buf_virt == NULL)
    {
        DEBUG_PRINT("[Virtio-Net] Failed to map TX buffer.\r\n");
        goto fail;
    }

    for (int i = 0; i < 6; i++)
        device_desc.mac[i] = device.cfg->mac[i];

    cs_id ss_id = 0;
    if (task_create_kernel("virtio_net_0", task_permissions_kernel, &ss_id) != CS_OK)
    {
        DEBUG_PRINT("[VirtioNet] task_create_kernel failed\r\n");
        goto fail;
    }

    //register as a network device
    device.ready = true;
    if (network_register(&device_desc, &device.handle) != 0)
    {
        DEBUG_PRINT("[VirtioNet] network_register failed\r\n");
        device.ready = false;
        task_end_kernel(ss_id);
        goto fail;
    }

    if (task_start_kernel(ss_id, virtio_task_handler, NULL) != CS_OK)
    {
        DEBUG_PRINT("[VirtioNet] task_start_kernel failed\r\n");
        device.ready = false;
        task_end_kernel(ss_id);
        goto fail;
    }

    virtio_notify(device.common_state, VIRTIO_NET_Q_RX);
    virtio_notify(device.common_state, VIRTIO_NET_Q_TX);

    virtio_poll_set_inited(&net_poll_state, 1);

    /*arp_t packet_a;
    arp_t *packet = (arp_t*)&packet_a;

    for(int i = 0; i < 6; i++)
        packet->frame.dst_mac[i] = 0xFF;

    for(int i = 0; i < 6; i++)
        packet->frame.src_mac[i] = device.cfg->mac[i];

    packet->frame.type = 0x0608;

    packet->hw_type = 0x0100;
    packet->protocol_type = 0x0008;
    packet->hw_addr_len = 6;
    packet->protocol_addr_len = 4;
    packet->opcode = 0x0100;

    for(int i = 0; i < 6; i++)
        packet->src_mac[i] = device.cfg->mac[i];

    for(int i = 0; i < 4; i++)
        packet->src_ip[i] = 0;

    for(int i = 0; i < 6; i++)
        packet->dst_mac[i] = 0x00;

    for(int i = 0; i < 4; i++)
        packet->dst_ip[i] = 0;

    //__asm__("cli\n\thlt" :: "a"(packet), "b"(sizeof(arp_t)));
    while(true){
        virtio_net_sendpacket(&device, packet, sizeof(arp_t), 0);
    }*/

    return 0;

fail:
    virtio_net_cleanup();
    return 0;
}
