// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "virtio.h"
#include "console.h"

#include "SysPhysicalMemory/phys_mem.h"
#include "SysTaskMgr/task.h"
#include "SysTimer/timer.h"
#include "SysVirtualMemory/vmem.h"

#define VIRTIO_CONSOLE_TX_TIMEOUT_NS MS(100)

typedef struct
{
    virtio_state_t *common;
    uint16_t rx_qlen;
    uint16_t tx_qlen;
    uint16_t rx_count;

    virtq_desc_t *rx_desc;
    virtq_avail_t *rx_avail;
    virtq_used_t *rx_used;

    virtq_desc_t *tx_desc;
    virtq_avail_t *tx_avail;
    virtq_used_t *tx_used;

    uintptr_t rx_buf_phys;
    uint8_t *rx_buf_virt;

    uintptr_t tx_buf_phys;
    uint8_t *tx_buf_virt;

    uint16_t rx_last;

    bool tx_inflight;
    uint16_t tx_inflight_before;
    bool tx_failed;

    bool ready;
    uint16_t cols;
    uint16_t rows;

    int lock;     // RX ring
    int tx_lock;  // TX submission state
} virtio_console_state_t;

static virtio_console_state_t console_dev;
static virtio_poll_state_t console_poll_state;
static virtio_virtq_cmd_state_t console_cmds[2][VIRTIO_CONSOLE_QUEUE_LEN];
static virtio_virtq_cmd_state_t *console_cmd_ptrs[2] = {
    console_cmds[0],
    console_cmds[1],
};
static int console_avail_idx[2];
static int console_used_idx[2];

static void console_intr_handler(int idx)
{
    (void)idx;
    if (console_dev.common != NULL && console_dev.common->isr_cfg != NULL)
        (void)*console_dev.common->isr_cfg;
    virtio_poll_signal(&console_poll_state);
}

static void console_log_rx(const uint8_t *buf, uint32_t len)
{
    char out[VIRTIO_CONSOLE_RX_BUF_SIZE + 32];
    const char *prefix = "[VirtioConsole] RX: ";
    size_t p = 0;

    while (*prefix != '\0' && p < sizeof(out) - 3)
        out[p++] = *prefix++;

    for (uint32_t i = 0; i < len && p < sizeof(out) - 3; i++)
    {
        uint8_t c = buf[i];
        out[p++] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
    }
    out[p++] = '\r';
    out[p++] = '\n';
    out[p] = '\0';
    DEBUG_PRINT(out);
}

// Drain newly-used RX descriptors, log their bytes, recycle them, and notify.
static void console_drain_rx(void)
{
    if (!console_dev.ready || console_dev.rx_qlen == 0)
        return;

    local_spinlock_lock(&console_dev.lock);
    bool recycled = false;

    __sync_synchronize();
    while (console_dev.rx_last != console_dev.rx_used->idx)
    {
        uint16_t slot = (uint16_t)(console_dev.rx_last % console_dev.rx_qlen);
        uint32_t id = console_dev.rx_used->ring[slot].id;
        uint32_t len = console_dev.rx_used->ring[slot].len;

        if (id < console_dev.rx_count)
        {
            if (len > VIRTIO_CONSOLE_RX_BUF_SIZE)
                len = VIRTIO_CONSOLE_RX_BUF_SIZE;
            if (len > 0)
                console_log_rx(console_dev.rx_buf_virt +
                                   (size_t)id * VIRTIO_CONSOLE_RX_BUF_SIZE,
                               len);

            uint16_t aidx = console_dev.rx_avail->idx;
            console_dev.rx_avail->ring[aidx % console_dev.rx_qlen] =
                (uint16_t)id;
            __sync_synchronize();
            console_dev.rx_avail->idx = (uint16_t)(aidx + 1);
            recycled = true;
        }
        console_dev.rx_last = (uint16_t)(console_dev.rx_last + 1);
    }

    if (recycled)
    {
        __sync_synchronize();
        virtio_notify(console_dev.common, 0);
    }
    local_spinlock_unlock(&console_dev.lock);
}

static void console_poll_cb(void *ctx)
{
    (void)ctx;
    console_drain_rx();
}

static void console_task_handler(void *arg)
{
    (void)arg;
    virtio_run_poll_loop(&console_poll_state, console_poll_cb, NULL);
}

static void console_populate_rx(void)
{
    int n = (int)console_dev.rx_count;

    for (int i = 0; i < n; i++)
    {
        console_dev.rx_desc[i].addr =
            (uint64_t)(console_dev.rx_buf_phys +
                       (uintptr_t)i * VIRTIO_CONSOLE_RX_BUF_SIZE);
        console_dev.rx_desc[i].len = VIRTIO_CONSOLE_RX_BUF_SIZE;
        console_dev.rx_desc[i].flags = VIRTQ_DESC_F_WRITE;
        console_dev.rx_desc[i].next = 0;

        uint16_t aidx = console_dev.rx_avail->idx;
        console_dev.rx_avail->ring[aidx % console_dev.rx_qlen] = (uint16_t)i;
        __sync_synchronize();
        console_dev.rx_avail->idx = (uint16_t)(aidx + 1);
    }
    __sync_synchronize();
    virtio_notify(console_dev.common, 0);
}

// Wait for the used-ring entry corresponding to `before` (queue 1) to appear.
// Called WITHOUT console_dev.tx_lock held; the wait yields/sleeps while a task
// scheduler is active and never blocks RX draining.
static int console_wait_tx(uint16_t before)
{
    timer_timeout_t to;
    timer_timeout_start(&to, VIRTIO_CONSOLE_TX_TIMEOUT_NS);
    while (console_dev.tx_used->idx == before)
    {
        if (timer_timeout_expired(&to))
            return -1;
        if (virtio_poll_get_inited(&console_poll_state))
            task_yield();
        else
            __asm__ volatile("pause");
    }
    __sync_synchronize();

    uint16_t slot = (uint16_t)(before % console_dev.tx_qlen);
    uint32_t id = console_dev.tx_used->ring[slot].id;
    uint32_t len = console_dev.tx_used->ring[slot].len;
    if (id != 0 || len > VIRTIO_CONSOLE_TX_BUF_SIZE)
        return -1;
    return 0;
}

static int console_tx_chunk(const char *data, int len)
{
    if (!console_dev.ready || console_dev.tx_qlen == 0)
        return -1;
    if (len <= 0)
        return 0;
    if (len > VIRTIO_CONSOLE_TX_BUF_SIZE)
        len = VIRTIO_CONSOLE_TX_BUF_SIZE;

    for (;;)
    {
        local_spinlock_lock(&console_dev.tx_lock);
        if (console_dev.tx_failed)
        {
            local_spinlock_unlock(&console_dev.tx_lock);
            return -1;
        }

        if (!console_dev.tx_inflight)
        {
            memcpy(console_dev.tx_buf_virt, data, (size_t)len);
            console_dev.tx_desc[0].addr = (uint64_t)console_dev.tx_buf_phys;
            console_dev.tx_desc[0].len = (uint32_t)len;
            console_dev.tx_desc[0].flags = 0;
            console_dev.tx_desc[0].next = 0;

            uint16_t before = console_dev.tx_used->idx;
            uint16_t aidx = console_dev.tx_avail->idx;
            console_dev.tx_avail->ring[aidx % console_dev.tx_qlen] = 0;
            __sync_synchronize();
            console_dev.tx_avail->idx = (uint16_t)(aidx + 1);
            __sync_synchronize();
            virtio_notify(console_dev.common, 1);

            console_dev.tx_inflight = true;
            console_dev.tx_inflight_before = before;
            local_spinlock_unlock(&console_dev.tx_lock);

            if (console_wait_tx(before) != 0)
            {
                local_spinlock_lock(&console_dev.tx_lock);
                if (console_dev.tx_inflight &&
                    console_dev.tx_inflight_before == before)
                    console_dev.tx_inflight = false;
                console_dev.tx_failed = true;
                local_spinlock_unlock(&console_dev.tx_lock);
                return -1;
            }

            local_spinlock_lock(&console_dev.tx_lock);
            if (console_dev.tx_inflight &&
                console_dev.tx_inflight_before == before)
                console_dev.tx_inflight = false;
            bool failed = console_dev.tx_failed;
            local_spinlock_unlock(&console_dev.tx_lock);
            return failed ? -1 : len;
        }

        // Another writer has descriptor 0 in flight: wait for its completion
        // outside the lock, then try to claim the queue for ourselves.
        uint16_t prev = console_dev.tx_inflight_before;
        local_spinlock_unlock(&console_dev.tx_lock);

        if (console_wait_tx(prev) != 0)
        {
            local_spinlock_lock(&console_dev.tx_lock);
            if (console_dev.tx_inflight &&
                console_dev.tx_inflight_before == prev)
                console_dev.tx_inflight = false;
            console_dev.tx_failed = true;
            local_spinlock_unlock(&console_dev.tx_lock);
            return -1;
        }

        local_spinlock_lock(&console_dev.tx_lock);
        if (console_dev.tx_inflight &&
            console_dev.tx_inflight_before == prev)
            console_dev.tx_inflight = false;
        local_spinlock_unlock(&console_dev.tx_lock);
    }
}

int virtio_console_write(const char *data, int len)
{
    if (!console_dev.ready)
        return -1;
    if (len < 0)
        return -1;
    if (len == 0)
        return 0;
    if (data == NULL)
        return -1;

    int total = 0;
    while (total < len)
    {
        int chunk = len - total;
        int n = console_tx_chunk(data + total, chunk);
        if (n < 0)
            return -1;
        total += n;
    }
    return total;
}

void virtio_console_get_size(uint16_t *cols, uint16_t *rows)
{
    if (cols != NULL)
        *cols = console_dev.cols;
    if (rows != NULL)
        *rows = console_dev.rows;
}

static void console_cleanup(virtio_state_t *common)
{
    console_dev.ready = false;
    if (console_dev.rx_buf_phys != 0)
    {
        physmem_free(console_dev.rx_buf_phys,
                     (size_t)console_dev.rx_count * VIRTIO_CONSOLE_RX_BUF_SIZE);
        console_dev.rx_buf_phys = 0;
    }
    if (console_dev.tx_buf_phys != 0)
    {
        physmem_free(console_dev.tx_buf_phys, VIRTIO_CONSOLE_TX_BUF_SIZE);
        console_dev.tx_buf_phys = 0;
    }
    console_dev.rx_buf_virt = NULL;
    console_dev.tx_buf_virt = NULL;
    console_dev.common = NULL;
    virtio_poll_set_inited(&console_poll_state, 0);
    virtio_poll_set_signalled(&console_poll_state, 0);
    if (common != NULL)
        virtio_shutdown(common);
}

int module_init(void *ecam_addr)
{
    memset(&console_dev, 0, sizeof(console_dev));
    memset(console_cmds, 0, sizeof(console_cmds));
    console_avail_idx[0] = 0;
    console_avail_idx[1] = 0;
    console_used_idx[0] = 0;
    console_used_idx[1] = 0;
    virtio_poll_set_signalled(&console_poll_state, 0);
    virtio_poll_set_inited(&console_poll_state, 0);
    virtio_poll_set_poll_always(&console_poll_state, 1);
    console_poll_state.queue_avl = 0;

    if (ecam_addr == NULL)
    {
        DEBUG_PRINT("[VirtioConsole] no device present\r\n");
        return 0;
    }

    virtio_state_t *common = virtio_initialize(
        ecam_addr, console_intr_handler, console_cmd_ptrs, console_avail_idx,
        console_used_idx);
    if (common == NULL)
    {
        DEBUG_PRINT("[VirtioConsole] initialize failed\r\n");
        return 0;
    }
    console_dev.common = common;

    // Single-port layout: negotiate VERSION_1 only, never MULTIPORT.
    uint32_t features1 = virtio_getfeatures(common, 1);
    if ((features1 & 1u) == 0)
    {
        DEBUG_PRINT("[VirtioConsole] VIRTIO_F_VERSION_1 not offered\r\n");
        goto fail;
    }
    virtio_setfeatures(common, 1, 1u);
    virtio_setfeatures(common, 0, 0);
    if (!virtio_features_ok(common))
    {
        DEBUG_PRINT("[VirtioConsole] FEATURES_OK rejected\r\n");
        goto fail;
    }

    void *rxq = virtio_setupqueue(common, 0, VIRTIO_CONSOLE_QUEUE_LEN);
    if (rxq == NULL)
    {
        DEBUG_PRINT("[VirtioConsole] rx queue setup failed\r\n");
        goto fail;
    }
    common->common_cfg->queue_select = 0;
    uint16_t rx_qlen = common->common_cfg->queue_size;
    void *txq = virtio_setupqueue(common, 1, VIRTIO_CONSOLE_QUEUE_LEN);
    if (txq == NULL)
    {
        DEBUG_PRINT("[VirtioConsole] tx queue setup failed\r\n");
        goto fail;
    }
    common->common_cfg->queue_select = 1;
    uint16_t tx_qlen = common->common_cfg->queue_size;
    if (rx_qlen == 0 || tx_qlen == 0)
    {
        DEBUG_PRINT("[VirtioConsole] invalid queue size\r\n");
        goto fail;
    }
    console_dev.rx_qlen = rx_qlen;
    console_dev.tx_qlen = tx_qlen;

    uint8_t *rxbase = (uint8_t *)rxq;
    console_dev.rx_desc = (virtq_desc_t *)rxbase;
    console_dev.rx_avail = (virtq_avail_t *)(rxbase +
                                             virtio_queue_avail_offset(rx_qlen));
    console_dev.rx_used = (virtq_used_t *)(rxbase +
                                           virtio_queue_used_offset(rx_qlen));

    uint8_t *txbase = (uint8_t *)txq;
    console_dev.tx_desc = (virtq_desc_t *)txbase;
    console_dev.tx_avail = (virtq_avail_t *)(txbase +
                                             virtio_queue_avail_offset(tx_qlen));
    console_dev.tx_used = (virtq_used_t *)(txbase +
                                           virtio_queue_used_offset(tx_qlen));

    if (common->dev_cfg != NULL)
    {
        volatile uint16_t *cfg = (volatile uint16_t *)common->dev_cfg;
        console_dev.cols = cfg[0];
        console_dev.rows = cfg[1];
    }

    uint16_t rx_n = VIRTIO_CONSOLE_RX_BUFS;
    if (rx_n > rx_qlen)
        rx_n = rx_qlen;
    console_dev.rx_count = rx_n;

    virtio_driver_ok(common);

    size_t rx_bytes = (size_t)console_dev.rx_count * VIRTIO_CONSOLE_RX_BUF_SIZE;
    console_dev.rx_buf_phys = physmem_alloc(
        0, 0, physmem_alloc_flags_data | physmem_alloc_flags_zero, rx_bytes);
    if (console_dev.rx_buf_phys == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[VirtioConsole] out of memory allocating RX buffer\r\n");
        goto fail;
    }
    console_dev.rx_buf_virt = (uint8_t *)vmem_phystovirt(
        (intptr_t)console_dev.rx_buf_phys, rx_bytes,
        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (console_dev.rx_buf_virt == NULL)
    {
        DEBUG_PRINT("[VirtioConsole] RX buffer map failed\r\n");
        goto fail;
    }

    console_dev.tx_buf_phys = physmem_alloc(
        0, 0, physmem_alloc_flags_data | physmem_alloc_flags_zero,
        VIRTIO_CONSOLE_TX_BUF_SIZE);
    if (console_dev.tx_buf_phys == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[VirtioConsole] out of memory allocating TX buffer\r\n");
        goto fail;
    }
    console_dev.tx_buf_virt = (uint8_t *)vmem_phystovirt(
        (intptr_t)console_dev.tx_buf_phys, VIRTIO_CONSOLE_TX_BUF_SIZE,
        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (console_dev.tx_buf_virt == NULL)
    {
        DEBUG_PRINT("[VirtioConsole] TX buffer map failed\r\n");
        goto fail;
    }

    console_dev.ready = true;
    console_populate_rx();

    char nbuf[16];
    DEBUG_PRINT("[VirtioConsole] up: cols=");
    DEBUG_PRINT(itoa((int)console_dev.cols, nbuf, 10));
    DEBUG_PRINT(" rows=");
    DEBUG_PRINT(itoa((int)console_dev.rows, nbuf, 10));
    DEBUG_PRINT("\r\n");

    const char *banner = "Cardinal; virtio-console up\n";
    if (virtio_console_write(banner, (int)strlen(banner)) < 0)
        DEBUG_PRINT("[VirtioConsole] banner write failed\r\n");

    cs_id task_id = 0;
    if (task_create_kernel("virtio_console_0", task_permissions_kernel,
                           &task_id) != CS_OK)
    {
        DEBUG_PRINT("[VirtioConsole] RX task create failed\r\n");
        goto fail;
    }
    if (task_start_kernel(task_id, console_task_handler, NULL) != CS_OK)
    {
        DEBUG_PRINT("[VirtioConsole] RX task start failed\r\n");
        task_end_kernel(task_id);
        goto fail;
    }
    virtio_poll_set_inited(&console_poll_state, 1);

    return 0;

fail:
    console_cleanup(common);
    return 0;
}
