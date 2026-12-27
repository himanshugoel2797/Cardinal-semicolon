/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <types.h>
#include <stdlib.h>
#include <string.h>

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysInterrupts/interrupts.h"
#include "SysTimer/timer.h"
#include "pci/pci.h"
#include "pci/pci_alloc.h"
#include "virtio.h"

// Resolve and map a virtio capability's memory BAR. Rejects unassigned/zero
// and malformed BARs; if firmware left the BAR unassigned, asks pci_assign_bars
// to place it (and open any bridge window) before re-reading.
static bool virtio_map_cap_bar(pci_config_t *device, uint64_t ecam_phys,
                               uint8_t bar, intptr_t *out_virt)
{
    if (device == NULL || out_virt == NULL || bar >= 6)
        return false;

    uint32_t b = device->bar[bar];
    if (b & 0x1) // I/O BAR: not valid for virtio PCI capabilities
        return false;
    uint32_t type = b & 0x6;
    if (type != 0x0 && type != 0x4) // 32-bit or 64-bit memory BAR only
        return false;
    bool is64 = (type == 0x4);
    if (is64 && bar + 1 >= 6)
        return false;

    uint64_t phys = (uint64_t)(b & 0xFFFFFFF0u);
    if (is64)
        phys |= ((uint64_t)device->bar[bar + 1] << 32);

    if (phys == 0)
    {
        DEBUG_PRINT("[Virtio] capability BAR unassigned; self-assigning\r\n");
        (void)pci_assign_bars(device, ecam_phys);
        b = device->bar[bar];
        if (b & 0x1)
            return false;
        type = b & 0x6;
        if (type != 0x0 && type != 0x4)
            return false;
        is64 = (type == 0x4);
        if (is64 && bar + 1 >= 6)
            return false;
        phys = (uint64_t)(b & 0xFFFFFFF0u);
        if (is64)
            phys |= ((uint64_t)device->bar[bar + 1] << 32);
        if (phys == 0)
            return false;
    }

    intptr_t virt = vmem_phystovirt((intptr_t)phys, KiB(4),
                                    vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (virt == 0)
        return false;
    *out_virt = virt;
    return true;
}

PRIVATE virtio_state_t *virtio_initialize(void *ecam_addr, void (*int_handler)(int), virtio_virtq_cmd_state_t **cmds, int *avail_idx, int *used_idx)
{
    if (ecam_addr == NULL || int_handler == NULL)
        return NULL;

    pci_config_t *device = (pci_config_t *)vmem_phystovirt((intptr_t)ecam_addr, KiB(4), vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (device == NULL)
        return NULL;

    //enable pci bus master
    device->command.busmaster = 1;
    device->command.mem_space = 1;
    device->command.int_disable = 1;

    virtio_state_t *n_state = malloc(sizeof(virtio_state_t));
    if (n_state == NULL)
    {
        DEBUG_PRINT("[Virtio] out of memory allocating state\r\n");
        return NULL;
    }
    memset(n_state, 0, sizeof(*n_state));
    n_state->cmds = cmds;
    n_state->device = device;
    n_state->avail_idx = avail_idx;
    n_state->used_idx = used_idx;

    int msi_vector = 0;

    //traverse capabilities
    if (device->capabilitiesPtr != 0)
    {
        uint8_t ptr = device->capabilitiesPtr;
        uint8_t *pci_base = (uint8_t *)device;
        int cap_iters = 0;

        do
        {
            pci_cap_header_t *capEntry = (pci_cap_header_t *)(pci_base + ptr);
            uint8_t cap_len = pci_base[ptr + 2];

            if (capEntry->capID == pci_cap_vendor &&
                cap_len >= sizeof(virtio_pci_cap_t))
            {
                intptr_t bar_addr = 0;

                virtio_pci_cap_t *vendorCap = (virtio_pci_cap_t *)capEntry;
                // The legacy/alternate PCI-config capability (cfg_type 5) has
                // no usable memory BAR (QEMU points it at the I/O BAR); skip it
                // before validating/mapping BARs for the capabilities we use.
                if (vendorCap->cfg_type == virtio_pci_cap_cfg_pci)
                {
                    ptr = capEntry->nextPtr;
                    cap_iters++;
                    continue;
                }
                if (!virtio_map_cap_bar(device, (uint64_t)ecam_addr,
                                        vendorCap->bar, &bar_addr))
                {
                    DEBUG_PRINT("[Virtio] invalid or unassigned capability BAR\r\n");
                    free(n_state);
                    return NULL;
                }

                switch (vendorCap->cfg_type)
                {
                case virtio_pci_cap_cfg_common:
                {
                    n_state->common_cfg = (virtio_pci_common_cfg_t *)(bar_addr + vendorCap->offset);
                }
                break;
                case virtio_pci_cap_cfg_notify:
                {
                    if (cap_len >= sizeof(virtio_pci_notif_cfg_t))
                    {
                        n_state->notif_cfg = (virtio_pci_notif_cfg_t *)vendorCap;
                        n_state->notif_bar = bar_addr;
                    }
                }
                break;
                case virtio_pci_cap_cfg_isr:
                {
                    n_state->isr_cfg = (volatile uint32_t *)(bar_addr + vendorCap->offset);
                }
                break;
                case virtio_pci_cap_cfg_device:
                {
                    n_state->dev_cfg = (void *)(bar_addr + vendorCap->offset);
                }
                break;
                case virtio_pci_cap_cfg_pci:
                    //Don't care, we don't need the alternative access mechanisms
                    break;
                }
            }
            ptr = capEntry->nextPtr;
        } while (ptr != 0 && ++cap_iters < 64);
    }

    if (n_state->common_cfg == NULL || n_state->notif_cfg == NULL ||
        n_state->notif_bar == 0 || n_state->isr_cfg == NULL)
    {
        DEBUG_PRINT("[Virtio] missing required PCI capability\r\n");
        free(n_state);
        return NULL;
    }

    //Reset the device
    n_state->common_cfg->device_status = 0;

    //interrupt setup
    //install msi interrupt servicing
    int int_cnt = 0;
    int msi_val = pci_getmsiinfo(device, &int_cnt);
    if (msi_val < 0)
    {
        DEBUG_PRINT("[Virtio] no MSI/MSI-X capability\r\n");
        free(n_state);
        return NULL;
    }

    if (interrupt_allocate(1, interrupt_flags_exclusive, &msi_vector) != CS_OK ||
        msi_vector <= 0)
    {
        DEBUG_PRINT("[Virtio] failed to allocate interrupt vector\r\n");
        free(n_state);
        return NULL;
    }

    char vector_str[10];
    DEBUG_PRINT("[VirtioCommon] Allocated Interrupt Vector: ");
    DEBUG_PRINT(itoa(msi_vector, vector_str, 10));
    DEBUG_PRINT("\r\n");

    interrupt_register_handler(msi_vector, int_handler);
    n_state->irq_vector = msi_vector;
    n_state->irq_handler = int_handler;

    uintptr_t msi_addr = (uintptr_t)interrupt_msi_register_addr(0);
    uint32_t msi_msg = interrupt_msi_register_data(msi_vector);
    if (pci_setmsiinfo(device, msi_val, &msi_addr, &msi_msg, 1) < 0)
    {
        DEBUG_PRINT("[Virtio] failed to enable MSI/MSI-X\r\n");
        interrupt_unregister_handler(msi_vector, int_handler);
        n_state->irq_handler = NULL;
        free(n_state);
        return NULL;
    }

    //Set ack bit
    //Set driver bit
    n_state->common_cfg->device_status |= (ACKNOWLEDGE);
    n_state->common_cfg->device_status |= (DRIVER);

    n_state->common_cfg->msix_config = 0;

    n_state->common_cfg->device_feature_select = 1;
    if (n_state->common_cfg->device_feature & 1)
    {
        n_state->common_cfg->driver_feature_select = 1;
        n_state->common_cfg->driver_feature = 1;
    }
    else
    {
        DEBUG_PRINT("[Virtio] Legacy Virtio device!\r\n");
    }

    return n_state;
}

//Read device features, write supported features
PRIVATE uint32_t virtio_getfeatures(virtio_state_t *state, int idx)
{
    state->common_cfg->device_feature_select = idx;
    return state->common_cfg->device_feature;
}

PRIVATE void virtio_setfeatures(virtio_state_t *state, int idx, uint32_t val)
{
    state->common_cfg->driver_feature_select = idx;
    state->common_cfg->driver_feature = val;
}

PRIVATE bool virtio_features_ok(virtio_state_t *state)
{
    //set FEATURES_OK
    //re-read FEATURES_OK bit to confirm it was accepted
    state->common_cfg->device_status |= (FEATURES_OK);
    //__asm__("cli\n\thlt" :: "a"((uint64_t)state->common_cfg->device_status));
    return state->common_cfg->device_status & (FEATURES_OK);
}

PRIVATE void virtio_driver_ok(virtio_state_t *state)
{
    state->common_cfg->device_status |= (DRIVER_OK);
}

PRIVATE void *virtio_setupqueue(virtio_state_t *state, int idx, int entcnt)
{
    if (state == NULL || state->common_cfg == NULL || idx < 0 || entcnt <= 0)
        return NULL;

    state->common_cfg->queue_select = (uint16_t)idx;
    uint16_t num_queues = state->common_cfg->num_queues;
    if (num_queues != 0 && (uint16_t)idx >= num_queues)
    {
        DEBUG_PRINT("[VirtIO] invalid queue index\r\n");
        return NULL;
    }
    uint16_t max_qlen = state->common_cfg->queue_size;
    if (max_qlen == 0)
    {
        DEBUG_PRINT("[VirtIO] queue unavailable\r\n");
        return NULL;
    }

    uint16_t qlen = (entcnt > (int)max_qlen) ? max_qlen : (uint16_t)entcnt;
    while (qlen & (uint16_t)(qlen - 1)) // round down to a power of two
        qlen &= (uint16_t)(qlen - 1);
    if (qlen == 0)
    {
        DEBUG_PRINT("[VirtIO] invalid queue size\r\n");
        return NULL;
    }

    // Allocate and clear the rings before touching the device's queue config,
    // so an OOM failure leaves no partially-programmed queue behind.
    size_t ts = virtio_queue_total_size(qlen);
    uintptr_t virtqueue_phys = physmem_alloc(0, 0, physmem_alloc_flags_data, ts);
    if (virtqueue_phys == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[VirtIO] Out of memory allocating virtqueue.\r\n");
        return NULL;
    }
    intptr_t virtqueue_virt = vmem_phystovirt((intptr_t)virtqueue_phys, ts, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (virtqueue_virt == 0)
    {
        physmem_free(virtqueue_phys, ts);
        return NULL;
    }

    memset((void *)virtqueue_virt, 0, ts);

    state->common_cfg->queue_size = qlen;
    state->common_cfg->queue_desc = virtqueue_phys;
    state->common_cfg->queue_avail = virtqueue_phys + virtio_queue_avail_offset(qlen);
    state->common_cfg->queue_used = virtqueue_phys + virtio_queue_used_offset(qlen);
    state->common_cfg->queue_msix_vector = 0;
    state->common_cfg->queue_enable = 1;
    __sync_synchronize();
    if (state->common_cfg->queue_enable != 1)
    {
        DEBUG_PRINT("[VirtIO] device rejected queue enable\r\n");
        state->common_cfg->queue_enable = 0;
        state->common_cfg->queue_desc = 0;
        state->common_cfg->queue_avail = 0;
        state->common_cfg->queue_used = 0;
        state->common_cfg->queue_msix_vector = 0;
        state->common_cfg->queue_size = max_qlen;
        __sync_synchronize();
        physmem_free(virtqueue_phys, ts);
        return NULL;
    }

    return (void *)virtqueue_virt;
}

PRIVATE void virtio_notify(virtio_state_t *state, int idx)
{
    if (state == NULL || state->common_cfg == NULL || state->notif_cfg == NULL ||
        state->notif_bar == 0 || idx < 0)
        return;

    local_spinlock_lock(&state->cmd_lock);
    state->common_cfg->queue_select = (uint16_t)idx;

    *(volatile uint16_t *)(state->notif_bar + state->notif_cfg->cap.offset +
                           (intptr_t)state->common_cfg->queue_notify_off *
                               state->notif_cfg->notify_multiplier) =
        (uint16_t)idx;
    local_spinlock_unlock(&state->cmd_lock);
}

/*
 * Reserve the next descriptor slot on queue idx, waiting for a still-inflight
 * slot to be retired by virtio_accept_used(). Returns with state->cmd_lock held
 * and the queue selected so the caller can fill descriptors/avail ring.
 */
static bool virtio_begin_submit(virtio_state_t *state, int idx, int step,
                                int *out_cur, int *out_qlen)
{
    if (state == NULL || state->common_cfg == NULL || state->cmds == NULL ||
        state->avail_idx == NULL || idx < 0 || state->cmds[idx] == NULL)
        return false;

    timer_timeout_t to;
    timer_timeout_start(&to, MS(100));

    for (;;)
    {
        local_spinlock_lock(&state->cmd_lock);
        state->common_cfg->queue_select = (uint16_t)idx;
        uint16_t q_len_u = state->common_cfg->queue_size;
        if (q_len_u == 0 || (int)q_len_u < step)
        {
            local_spinlock_unlock(&state->cmd_lock);
            return false;
        }

        int q_len = (int)q_len_u;
        int cur_desc_idx = state->avail_idx[idx] % q_len;
        if (cur_desc_idx < 0)
            cur_desc_idx += q_len;

        virtio_virtq_cmd_state_t *cmd = &state->cmds[idx][cur_desc_idx];
        bool completing_here = state->completing && state->completing_q == idx &&
                               state->completing_slot == cur_desc_idx;
        bool reentrant = completing_here &&
                         state->completing_task == task_current();
        bool busy = (cmd->waiting && !cmd->finished) ||
                    (completing_here && !reentrant);
        if (!busy)
        {
            if (reentrant)
                state->completing = false;
            state->avail_idx[idx] = (cur_desc_idx + step) % q_len;
            *out_cur = cur_desc_idx;
            *out_qlen = q_len;
            return true;
        }
        local_spinlock_unlock(&state->cmd_lock);

        virtio_notify(state, idx);
        if (timer_timeout_expired(&to))
        {
            DEBUG_PRINT("[VirtIO] command queue wait timeout\r\n");
            return false;
        }
        __asm__ volatile("pause");
    }
}

PRIVATE void virtio_addresponse(virtio_state_t *state, int idx, void *buf, int len, void (*resp_handler)(virtio_virtq_cmd_state_t *))
{
    if (state == NULL || buf == NULL || len <= 0)
        return;

    int cur_desc_idx = 0;
    int q_len = 0;
    if (!virtio_begin_submit(state, idx, 1, &cur_desc_idx, &q_len))
        return;

    virtq_desc_t *descs = (virtq_desc_t *)vmem_phystovirt((intptr_t)state->common_cfg->queue_desc, (size_t)q_len * 16, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    virtq_avail_t *avails = (virtq_avail_t *)vmem_phystovirt((intptr_t)state->common_cfg->queue_avail, (size_t)q_len * 2 + 6, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    //avails->flags = 1;

    state->cmds[idx][cur_desc_idx].waiting = true;
    state->cmds[idx][cur_desc_idx].finished = false;
    state->cmds[idx][cur_desc_idx].q = idx;
    state->cmds[idx][cur_desc_idx].idx = cur_desc_idx;
    state->cmds[idx][cur_desc_idx].handler = resp_handler;

    //Fill a write-only response descriptor and update the available ring
    intptr_t resp_phys = 0;
    vmem_virttophys(NULL, (intptr_t)buf, &resp_phys);

    {
        state->cmds[idx][cur_desc_idx].resp.virt = buf;
        state->cmds[idx][cur_desc_idx].resp.phys = resp_phys;
        state->cmds[idx][cur_desc_idx].resp.len = len;
    }

    descs[cur_desc_idx].addr = resp_phys;
    descs[cur_desc_idx].len = (uint32_t)len;
    descs[cur_desc_idx].flags = VIRTQ_DESC_F_WRITE;
    descs[cur_desc_idx].next = 0;

    uint16_t aidx = avails->idx;
    avails->ring[aidx % (uint16_t)q_len] = (uint16_t)cur_desc_idx;
    __sync_synchronize();
    avails->idx = (uint16_t)(aidx + 1);
    __sync_synchronize();
    local_spinlock_unlock(&state->cmd_lock);
}

PRIVATE void virtio_postcmd_noresp(virtio_state_t *state, int idx, void *cmd, int len, void (*resp_handler)(virtio_virtq_cmd_state_t *))
{
    if (state == NULL || cmd == NULL || len <= 0)
        return;

    int cur_desc_idx = 0;
    int q_len = 0;
    if (!virtio_begin_submit(state, idx, 1, &cur_desc_idx, &q_len))
        return;

    virtq_desc_t *descs = (virtq_desc_t *)vmem_phystovirt((intptr_t)state->common_cfg->queue_desc, (size_t)q_len * 16, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    virtq_avail_t *avails = (virtq_avail_t *)vmem_phystovirt((intptr_t)state->common_cfg->queue_avail, (size_t)q_len * 2 + 6, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    //avails->flags = 1;

    state->cmds[idx][cur_desc_idx].waiting = true;
    state->cmds[idx][cur_desc_idx].finished = false;
    state->cmds[idx][cur_desc_idx].q = idx;
    state->cmds[idx][cur_desc_idx].idx = cur_desc_idx;
    state->cmds[idx][cur_desc_idx].handler = resp_handler;

    //Fill a device-readable cmd descriptor (no response) and update the available ring
    intptr_t cmd_phys = 0;
    vmem_virttophys(NULL, (intptr_t)cmd, &cmd_phys);

    {
        state->cmds[idx][cur_desc_idx].cmd.virt = cmd;
        state->cmds[idx][cur_desc_idx].cmd.phys = cmd_phys;
        state->cmds[idx][cur_desc_idx].cmd.len = len;
    }

    descs[cur_desc_idx].next = 0;
    descs[cur_desc_idx].len = (uint32_t)len;
    descs[cur_desc_idx].flags = 0;
    descs[cur_desc_idx].addr = cmd_phys;

    uint16_t aidx = avails->idx;
    avails->ring[aidx % (uint16_t)q_len] = (uint16_t)cur_desc_idx;
    __sync_synchronize();
    avails->idx = (uint16_t)(aidx + 1);
    __sync_synchronize();
    local_spinlock_unlock(&state->cmd_lock);
}

PRIVATE void virtio_postcmd(virtio_state_t *state, int idx, void *cmd, int len, void *resp, int response_len, void (*resp_handler)(virtio_virtq_cmd_state_t *))
{
    if (state == NULL || cmd == NULL || len <= 0 || response_len < 0)
        return;
    if (response_len > 0 && resp == NULL)
        return;

    int desc_count = (response_len > 0) ? 2 : 1;
    int cur_desc_idx = 0;
    int q_len = 0;
    if (!virtio_begin_submit(state, idx, desc_count, &cur_desc_idx, &q_len))
        return;

    virtq_desc_t *descs = (virtq_desc_t *)vmem_phystovirt((intptr_t)state->common_cfg->queue_desc, (size_t)q_len * 16, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    virtq_avail_t *avails = (virtq_avail_t *)vmem_phystovirt((intptr_t)state->common_cfg->queue_avail, (size_t)q_len * 2 + 6, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    //avails->flags = 1;

    state->cmds[idx][cur_desc_idx].waiting = true;
    state->cmds[idx][cur_desc_idx].finished = false;
    state->cmds[idx][cur_desc_idx].q = idx;
    state->cmds[idx][cur_desc_idx].idx = cur_desc_idx;
    state->cmds[idx][cur_desc_idx].handler = resp_handler;

    //Fill a descriptor with the cmd and update the available ring
    //Fill a descriptor with the response and update the available ring
    intptr_t cmd_phys = 0;
    intptr_t resp_phys = 0;
    vmem_virttophys(NULL, (intptr_t)cmd, &cmd_phys);
    if (response_len > 0)
        vmem_virttophys(NULL, (intptr_t)resp, &resp_phys);

    {
        state->cmds[idx][cur_desc_idx].cmd.virt = cmd;
        state->cmds[idx][cur_desc_idx].cmd.phys = cmd_phys;
        state->cmds[idx][cur_desc_idx].cmd.len = len;

        state->cmds[idx][cur_desc_idx].resp.virt = resp;
        state->cmds[idx][cur_desc_idx].resp.phys = resp_phys;
        state->cmds[idx][cur_desc_idx].resp.len = response_len;
    }

    descs[cur_desc_idx].len = (uint32_t)len;
    descs[cur_desc_idx].flags = 0;
    descs[cur_desc_idx].next = 0;

    if (response_len > 0)
    {
        int next_desc = (cur_desc_idx + 1) % q_len;
        descs[cur_desc_idx].flags = VIRTQ_DESC_F_NEXT;
        descs[cur_desc_idx].next = (uint16_t)next_desc;

        descs[next_desc].len = (uint32_t)response_len;
        descs[next_desc].flags = VIRTQ_DESC_F_WRITE;
        descs[next_desc].next = 0;
        descs[next_desc].addr = resp_phys;
    }
    descs[cur_desc_idx].addr = cmd_phys;

    uint16_t aidx = avails->idx;
    avails->ring[aidx % (uint16_t)q_len] = (uint16_t)cur_desc_idx;
    __sync_synchronize();
    avails->idx = (uint16_t)(aidx + 1);
    __sync_synchronize();
    local_spinlock_unlock(&state->cmd_lock);
}

PRIVATE void virtio_accept_used(virtio_state_t *state, int idx)
{
    if (state == NULL || state->common_cfg == NULL || state->cmds == NULL ||
        state->used_idx == NULL || idx < 0 || state->cmds[idx] == NULL)
        return;

    for (;;)
    {
        local_spinlock_lock(&state->cmd_lock);
        state->common_cfg->queue_select = (uint16_t)idx;
        uint16_t q_len_u = state->common_cfg->queue_size;
        if (q_len_u == 0)
        {
            local_spinlock_unlock(&state->cmd_lock);
            break;
        }
        int q_len = (int)q_len_u;
        virtq_used_t *used = (virtq_used_t *)vmem_phystovirt((intptr_t)state->common_cfg->queue_used, (size_t)q_len * 8 + 6, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);

        __sync_synchronize();
        uint16_t u = (uint16_t)state->used_idx[idx];
        uint16_t d_idx = used->idx;
        if (u == d_idx)
        {
            local_spinlock_unlock(&state->cmd_lock);
            break;
        }

        uint16_t slot = (uint16_t)(u % (uint16_t)q_len);
        uint32_t r_id = used->ring[slot].id;
        uint32_t r_len = used->ring[slot].len;
        u++; // uint16_t wraps naturally
        state->used_idx[idx] = (int)u;

        virtio_virtq_cmd_state_t *cmd = NULL;
        void (*handler)(virtio_virtq_cmd_state_t *) = NULL;
        if (r_id < (uint32_t)q_len)
        {
            cmd = &state->cmds[idx][r_id];
            // Mark the old command complete and detach its handler before
            // invoking the callback. The callback may immediately repost the
            // same descriptor; virtio_begin_submit's reentrant path permits
            // that while blocking other submitters until the callback returns.
            cmd->used_len = r_len;
            handler = cmd->handler;
            cmd->handler = NULL;
            cmd->waiting = false;
            cmd->finished = true;
            if (handler != NULL)
            {
                state->completing = true;
                state->completing_q = idx;
                state->completing_slot = (int)r_id;
                state->completing_task = task_current();
            }
        }
        local_spinlock_unlock(&state->cmd_lock);

        if (handler != NULL && cmd != NULL)
        {
            handler(cmd);
            local_spinlock_lock(&state->cmd_lock);
            if (state->completing && state->completing_q == idx &&
                state->completing_slot == (int)r_id &&
                state->completing_task == task_current())
                state->completing = false;
            local_spinlock_unlock(&state->cmd_lock);
        }
    }

    if (state->isr_cfg != NULL)
        (void)*state->isr_cfg;
}

PRIVATE void virtio_shutdown(virtio_state_t *state)
{
    if (state == NULL)
        return;

    if (state->common_cfg != NULL)
    {
        state->common_cfg->device_status = 0;
        __sync_synchronize();
    }
    if (state->isr_cfg != NULL)
        (void)*state->isr_cfg;
    if (state->irq_handler != NULL)
    {
        interrupt_unregister_handler(state->irq_vector, state->irq_handler);
        state->irq_handler = NULL;
    }
    free(state);
}
