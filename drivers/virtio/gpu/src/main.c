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
#include "virtio_gpu.h"

#include "CoreDisplay/display.h"

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysTaskMgr/task.h"
#include "SysTimer/timer.h"

#define VIRTIO_GPU_MAX_DIM 16384u
#define VIRTIO_GPU_MAX_SUBMIT_DWORDS (1024u * 1024u)

typedef struct virtio_gpu_unref_backing
{
    virtio_gpu_resource_unref_t cmd;
    uintptr_t phys;
    size_t size;
    struct virtio_gpu_unref_backing *next;
} virtio_gpu_unref_backing_t;

static virtio_gpu_driver_state_t device;
static virtio_poll_state_t gpu_poll_state;
static virtio_gpu_unref_backing_t *pending_frees;
static int pending_frees_lock;

static void intrpt_handler(int idx)
{
    idx = 0;
    virtio_poll_signal(&gpu_poll_state);
}

static bool gpu_process_display_info(void);

static bool gpu_fb_size(uint32_t w, uint32_t h, size_t *out)
{
    if (out == NULL || w == 0 || h == 0 ||
        w > VIRTIO_GPU_MAX_DIM || h > VIRTIO_GPU_MAX_DIM)
        return false;

    uint64_t bytes = (uint64_t)w * (uint64_t)h * sizeof(uint32_t);
    if (bytes == 0 || bytes > (uint64_t)(~(size_t)0) - (KiB(4) - 1))
        return false;
    *out = ALIGN_UP((size_t)bytes, KiB(4));
    return true;
}

bool virtio_gpu_submitcmd(int q, void *cmd, int cmd_len, void *resp, int resp_len, void (*resp_handler)(virtio_virtq_cmd_state_t *))
{
    if (device.common_state == NULL || device.common_state->common_cfg == NULL ||
        q < 0 || q >= VIRTIO_GPU_VIRTQ_COUNT)
        return false;
    if (cmd == NULL || cmd_len <= 0 || resp_len < 0)
        return false;
    if (resp_len > 0 && resp == NULL)
        return false;

    uint16_t qlen = device.qlen[q];
    virtq_avail_t *avail = device.avail[q];
    virtio_virtq_cmd_state_t *cmds = device.qstate[q];
    int desc_count = (resp_len > 0) ? 2 : 1;
    if (qlen < (uint16_t)desc_count || avail == NULL || cmds == NULL)
        return false;

    timer_timeout_t to;
    timer_timeout_start(&to, MS(100));

    for (;;)
    {
        local_spinlock_lock(&device.submit_lock);
        int cur = device.avail_idx[q] % (int)qlen;
        if (cur < 0)
            cur += (int)qlen;
        bool completing_here = device.common_state->completing &&
                               device.common_state->completing_q == q &&
                               device.common_state->completing_slot == cur;
        bool busy = (cmds[cur].waiting && !cmds[cur].finished) || completing_here;
        if (!busy)
        {
            uint16_t before = avail->idx;
            virtio_postcmd(device.common_state, q, cmd, cmd_len, resp, resp_len, resp_handler);
            __sync_synchronize();
            uint16_t after = avail->idx;
            local_spinlock_unlock(&device.submit_lock);
            if (after == before)
            {
                DEBUG_PRINT("[VirtioGpu] control queue submission failed\r\n");
                return false;
            }
            // Every successful control-queue submission must kick the device;
            // callers (flush in particular) no longer notify separately.
            virtio_notify(device.common_state, q);
            return true;
        }
        local_spinlock_unlock(&device.submit_lock);

        // Drain completions outside the submit lock so a full queue can make
        // progress without a self-deadlock.
        virtio_accept_used(device.common_state, q);
        if (timer_timeout_expired(&to))
        {
            DEBUG_PRINT("[VirtioGpu] control queue full timeout\r\n");
            return false;
        }
        task_yield();
    }
}

void virtio_gpu_default_handler(virtio_virtq_cmd_state_t *cmd)
{
    if (cmd == NULL)
        return;
    //free descriptors and print any error codes
    virtio_gpu_ctrl_hdr_t *resp = (virtio_gpu_ctrl_hdr_t *)cmd->resp.virt;
    if (resp != NULL && resp->type >= 0x1200 && resp->type <= 0x1205)
    {
        DEBUG_PRINT("VIRTIO_GPU: ERROR\r\n");
    }

    free(cmd->cmd.virt);
    free(cmd->resp.virt);
    cmd->cmd.virt = NULL;
    cmd->resp.virt = NULL;
}

bool virtio_gpu_getdisplayinfo(void (*handler)(virtio_virtq_cmd_state_t *))
{
    virtio_gpu_ctrl_hdr_t *display_info_cmd = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    virtio_gpu_resp_display_info_t *display_info_resp = malloc(sizeof(virtio_gpu_resp_display_info_t));
    if (display_info_cmd == NULL || display_info_resp == NULL)
    {
        free(display_info_cmd);
        free(display_info_resp);
        return false;
    }

    //Retrieve display info
    memset(display_info_cmd, 0, sizeof(*display_info_cmd));
    display_info_cmd->type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;
    display_info_cmd->flags = 0;
    display_info_cmd->fence_id = 0;
    display_info_cmd->ctx_id = 0;
    display_info_cmd->padding = 0;

    memset(display_info_resp, 0, sizeof(virtio_gpu_resp_display_info_t));

    local_spinlock_lock(&device.display_lock);
    device.display_cmd_buf = display_info_cmd;
    device.display_resp_buf = display_info_resp;
    local_spinlock_unlock(&device.display_lock);

    if (!virtio_gpu_submitcmd(0, display_info_cmd, sizeof(virtio_gpu_ctrl_hdr_t),
                              display_info_resp, sizeof(virtio_gpu_resp_display_info_t),
                              handler))
    {
        local_spinlock_lock(&device.display_lock);
        if (device.display_cmd_buf == display_info_cmd)
            device.display_cmd_buf = NULL;
        if (device.display_resp_buf == display_info_resp)
            device.display_resp_buf = NULL;
        local_spinlock_unlock(&device.display_lock);
        free(display_info_cmd);
        free(display_info_resp);
        return false;
    }
    return true;
}

bool virtio_gpu_create2d(uint32_t id, virtio_gpu_formats_t fmt, uint32_t width, uint32_t height)
{
    virtio_gpu_resource_create_2d_t *rsc_d = malloc(sizeof(virtio_gpu_resource_create_2d_t));
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (rsc_d == NULL || resp == NULL)
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    memset(rsc_d, 0, sizeof(*rsc_d));
    memset(resp, 0, sizeof(*resp));

    rsc_d->hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    rsc_d->hdr.flags = 0;
    rsc_d->hdr.fence_id = 0;
    rsc_d->hdr.ctx_id = 0;
    rsc_d->hdr.padding = 0;

    rsc_d->resource_id = id;
    rsc_d->format = fmt;
    rsc_d->width = width;
    rsc_d->height = height;

    if (!virtio_gpu_submitcmd(0, rsc_d, sizeof(virtio_gpu_resource_create_2d_t),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_default_handler))
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    return true;
}

bool virtio_gpu_unref(uint32_t rsc_id)
{
    virtio_gpu_resource_unref_t *rsc_d = malloc(sizeof(virtio_gpu_resource_unref_t));
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (rsc_d == NULL || resp == NULL)
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    memset(rsc_d, 0, sizeof(*rsc_d));
    memset(resp, 0, sizeof(*resp));

    rsc_d->hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
    rsc_d->hdr.flags = 0;
    rsc_d->hdr.fence_id = 0;
    rsc_d->hdr.ctx_id = 0;
    rsc_d->hdr.padding = 0;

    rsc_d->resource_id = rsc_id;
    rsc_d->padding = 0;

    if (!virtio_gpu_submitcmd(0, rsc_d, sizeof(virtio_gpu_resource_unref_t),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_default_handler))
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    return true;
}

bool virtio_gpu_setscanout(uint32_t scanout_id, uint32_t resource_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    virtio_gpu_set_scanout_t *rsc_d = malloc(sizeof(virtio_gpu_set_scanout_t));
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (rsc_d == NULL || resp == NULL)
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    memset(rsc_d, 0, sizeof(*rsc_d));
    memset(resp, 0, sizeof(*resp));

    rsc_d->hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
    rsc_d->hdr.flags = 0;
    rsc_d->hdr.fence_id = 0;
    rsc_d->hdr.ctx_id = 0;
    rsc_d->hdr.padding = 0;

    rsc_d->resource_id = resource_id;
    rsc_d->scanout_id = scanout_id;
    rsc_d->r.x = x;
    rsc_d->r.y = y;
    rsc_d->r.width = w;
    rsc_d->r.height = h;

    if (!virtio_gpu_submitcmd(0, rsc_d, sizeof(virtio_gpu_set_scanout_t),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_default_handler))
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    return true;
}

bool virtio_gpu_flush(uint32_t resource_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    virtio_gpu_resource_flush_t *rsc_d = malloc(sizeof(virtio_gpu_resource_flush_t));
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (rsc_d == NULL || resp == NULL)
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    memset(rsc_d, 0, sizeof(*rsc_d));
    memset(resp, 0, sizeof(*resp));

    rsc_d->hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    rsc_d->hdr.flags = 0;
    rsc_d->hdr.fence_id = 0;
    rsc_d->hdr.ctx_id = 0;
    rsc_d->hdr.padding = 0;

    rsc_d->resource_id = resource_id;
    rsc_d->padding = 0;
    rsc_d->r.x = x;
    rsc_d->r.y = y;
    rsc_d->r.width = w;
    rsc_d->r.height = h;

    if (!virtio_gpu_submitcmd(0, rsc_d, sizeof(virtio_gpu_resource_flush_t),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_default_handler))
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    return true;
}

bool virtio_gpu_transfertohost2d(uint32_t resource_id, uint64_t offset, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    virtio_gpu_transfer_to_host_2d_t *rsc_d = malloc(sizeof(virtio_gpu_transfer_to_host_2d_t));
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (rsc_d == NULL || resp == NULL)
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    memset(rsc_d, 0, sizeof(*rsc_d));
    memset(resp, 0, sizeof(*resp));

    rsc_d->hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    rsc_d->hdr.flags = 0;
    rsc_d->hdr.fence_id = 0;
    rsc_d->hdr.ctx_id = 0;
    rsc_d->hdr.padding = 0;

    rsc_d->offset = offset;
    rsc_d->resource_id = resource_id;
    rsc_d->padding = 0;
    rsc_d->r.x = x;
    rsc_d->r.y = y;
    rsc_d->r.width = w;
    rsc_d->r.height = h;

    if (!virtio_gpu_submitcmd(0, rsc_d, sizeof(virtio_gpu_transfer_to_host_2d_t),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_default_handler))
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    return true;
}

bool virtio_gpu_attachbacking(uint32_t rsc_id, uintptr_t addr, size_t len)
{
    if (len == 0 || len > 0xFFFFFFFFu)
        return false;
    virtio_gpu_resource_attach_backing_t *rsc_d = malloc(sizeof(virtio_gpu_resource_attach_backing_t) + sizeof(virtio_gpu_mem_entry_t));
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (rsc_d == NULL || resp == NULL)
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    memset(rsc_d, 0, sizeof(virtio_gpu_resource_attach_backing_t) + sizeof(virtio_gpu_mem_entry_t));
    memset(resp, 0, sizeof(*resp));

    rsc_d->hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    rsc_d->hdr.flags = 0;
    rsc_d->hdr.fence_id = 0;
    rsc_d->hdr.ctx_id = 0;
    rsc_d->hdr.padding = 0;

    rsc_d->resource_id = rsc_id;
    rsc_d->nr_entries = 1;
    rsc_d->entries[0].addr = addr;
    rsc_d->entries[0].length = (uint32_t)len;
    rsc_d->entries[0].padding = 0;

    if (!virtio_gpu_submitcmd(0, rsc_d,
                              sizeof(virtio_gpu_resource_attach_backing_t) + sizeof(virtio_gpu_mem_entry_t),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_default_handler))
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    return true;
}

bool virtio_gpu_detachbacking(uint32_t rsc_id)
{
    virtio_gpu_resource_detach_backing_t *rsc_d = malloc(sizeof(virtio_gpu_resource_detach_backing_t));
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (rsc_d == NULL || resp == NULL)
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    memset(rsc_d, 0, sizeof(*rsc_d));
    memset(resp, 0, sizeof(*resp));

    rsc_d->hdr.type = VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING;
    rsc_d->hdr.flags = 0;
    rsc_d->hdr.fence_id = 0;
    rsc_d->hdr.ctx_id = 0;
    rsc_d->hdr.padding = 0;

    rsc_d->resource_id = rsc_id;
    rsc_d->padding = 0;

    if (!virtio_gpu_submitcmd(0, rsc_d, sizeof(virtio_gpu_resource_detach_backing_t),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_default_handler))
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    return true;
}

//3d acceleration commands
bool virtio_gpu_ctx_create(uint32_t ctx_id, char name[64])
{
    if (name == NULL)
        return false;
    virtio_gpu_ctx_create_t *rsc_d = malloc(sizeof(virtio_gpu_ctx_create_t));
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (rsc_d == NULL || resp == NULL)
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    memset(rsc_d, 0, sizeof(*rsc_d));
    memset(resp, 0, sizeof(*resp));

    rsc_d->hdr.type = VIRTIO_GPU_CMD_CTX_CREATE;
    rsc_d->hdr.flags = 0;
    rsc_d->hdr.fence_id = 0;
    rsc_d->hdr.ctx_id = ctx_id;
    rsc_d->hdr.padding = 0;

    size_t nlen = strnlen(name, sizeof(rsc_d->debug_name));
    rsc_d->nlen = (uint32_t)nlen;
    rsc_d->padding = 0;
    memcpy(rsc_d->debug_name, name, nlen);

    if (!virtio_gpu_submitcmd(0, rsc_d, sizeof(virtio_gpu_ctx_create_t),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_default_handler))
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    return true;
}

bool virtio_gpu_ctx_destroy(uint32_t ctx_id)
{
    virtio_gpu_ctrl_hdr_t *rsc_d = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (rsc_d == NULL || resp == NULL)
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    memset(rsc_d, 0, sizeof(*rsc_d));
    memset(resp, 0, sizeof(*resp));

    rsc_d->type = VIRTIO_GPU_CMD_CTX_DESTROY;
    rsc_d->flags = 0;
    rsc_d->fence_id = 0;
    rsc_d->ctx_id = ctx_id;
    rsc_d->padding = 0;

    if (!virtio_gpu_submitcmd(0, rsc_d, sizeof(virtio_gpu_ctrl_hdr_t),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_default_handler))
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    return true;
}

bool virtio_gpu_ctx_attachresource(uint32_t ctx_id, uint32_t handle)
{
    virtio_gpu_ctx_attach_resource_t *rsc_d = malloc(sizeof(virtio_gpu_ctx_attach_resource_t));
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (rsc_d == NULL || resp == NULL)
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    memset(rsc_d, 0, sizeof(*rsc_d));
    memset(resp, 0, sizeof(*resp));

    rsc_d->hdr.type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE;
    rsc_d->hdr.flags = 0;
    rsc_d->hdr.fence_id = 0;
    rsc_d->hdr.ctx_id = ctx_id;
    rsc_d->hdr.padding = 0;

    rsc_d->handle = handle;
    rsc_d->padding = 0;

    if (!virtio_gpu_submitcmd(0, rsc_d, sizeof(virtio_gpu_ctx_attach_resource_t),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_default_handler))
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    return true;
}

bool virtio_gpu_ctx_submit(uint32_t ctx_id, uint32_t *cmds, uint32_t sz)
{
    if (sz > VIRTIO_GPU_MAX_SUBMIT_DWORDS || (sz > 0 && cmds == NULL))
        return false;
    size_t bytes = (size_t)sz * sizeof(uint32_t);
    if (bytes > (size_t)0x7fffffffu - sizeof(virtio_gpu_submit_t))
        return false;

    virtio_gpu_submit_t *rsc_d = malloc(sizeof(virtio_gpu_submit_t) + bytes);
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (rsc_d == NULL || resp == NULL)
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    memset(rsc_d, 0, sizeof(virtio_gpu_submit_t) + bytes);
    memset(resp, 0, sizeof(*resp));

    rsc_d->hdr.type = VIRTIO_GPU_CMD_SUBMIT_3D;
    rsc_d->hdr.flags = 0;
    rsc_d->hdr.fence_id = 0;
    rsc_d->hdr.ctx_id = ctx_id;
    rsc_d->hdr.padding = 0;

    rsc_d->size = sz;
    rsc_d->padding = 0;
    if (bytes > 0)
        memcpy(rsc_d->buffer, cmds, bytes);

    if (!virtio_gpu_submitcmd(0, rsc_d, (int)(sizeof(virtio_gpu_submit_t) + bytes),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_default_handler))
    {
        free(rsc_d);
        free(resp);
        return false;
    }
    return true;
}

void virtio_gpu_displayinit_handler(virtio_virtq_cmd_state_t *cmd)
{
    int state = -1;

    if (cmd != NULL && cmd->resp.virt != NULL &&
        cmd->used_len >= sizeof(virtio_gpu_resp_display_info_t))
    {
        virtio_gpu_resp_display_info_t *display_info = (virtio_gpu_resp_display_info_t *)cmd->resp.virt;
        if (display_info->hdr.type == VIRTIO_GPU_RESP_OK_DISPLAY_INFO)
        {
            bool valid = true;
            for (int i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++)
            {
                if (display_info->pmodes[i].enabled)
                {
                    size_t sz = 0;
                    if (!gpu_fb_size(display_info->pmodes[i].r.width,
                                     display_info->pmodes[i].r.height, &sz))
                    {
                        valid = false;
                        break;
                    }
                }
            }
            if (valid)
            {
                local_spinlock_lock(&device.display_lock);
                memcpy(device.pending_pmodes, display_info->pmodes, sizeof(device.pending_pmodes));
                __atomic_store_n(&device.display_info_state, 1, __ATOMIC_RELEASE);
                local_spinlock_unlock(&device.display_lock);
                state = 1;
            }
        }
    }

    if (state < 0)
    {
        DEBUG_PRINT("[VirtioGpu] invalid display info response\r\n");
        local_spinlock_lock(&device.display_lock);
        __atomic_store_n(&device.display_info_state, -1, __ATOMIC_RELEASE);
        local_spinlock_unlock(&device.display_lock);
    }

    if (cmd != NULL)
    {
        local_spinlock_lock(&device.display_lock);
        if (cmd->cmd.virt == device.display_cmd_buf)
            device.display_cmd_buf = NULL;
        if (cmd->resp.virt == device.display_resp_buf)
            device.display_resp_buf = NULL;
        local_spinlock_unlock(&device.display_lock);
        free(cmd->cmd.virt);
        free(cmd->resp.virt);
        cmd->cmd.virt = NULL;
        cmd->resp.virt = NULL;
    }
}

static void virtio_gpu_unref_backing_handler(virtio_virtq_cmd_state_t *cmd)
{
    if (cmd == NULL)
        return;

    virtio_gpu_unref_backing_t *u = (virtio_gpu_unref_backing_t *)cmd->cmd.virt;
    uintptr_t phys = 0;
    size_t size = 0;
    if (u != NULL)
    {
        phys = u->phys;
        size = u->size;
        local_spinlock_lock(&pending_frees_lock);
        virtio_gpu_unref_backing_t **pp = &pending_frees;
        while (*pp != NULL)
        {
            if (*pp == u)
            {
                *pp = u->next;
                break;
            }
            pp = &(*pp)->next;
        }
        local_spinlock_unlock(&pending_frees_lock);
    }

    virtio_gpu_ctrl_hdr_t *resp = (virtio_gpu_ctrl_hdr_t *)cmd->resp.virt;
    if (resp != NULL && resp->type >= 0x1200 && resp->type <= 0x1205)
        DEBUG_PRINT("[VirtioGpu] resource unref failed\r\n");

    free(cmd->cmd.virt);
    free(cmd->resp.virt);
    cmd->cmd.virt = NULL;
    cmd->resp.virt = NULL;

    // The device has processed RESOURCE_UNREF, so the backing pages are no
    // longer referenced and can be returned to the physical allocator.
    if (size != 0)
        physmem_free(phys, size);
}

static bool virtio_gpu_unref_backing(uint32_t rsc_id, uintptr_t phys, size_t size)
{
    virtio_gpu_unref_backing_t *u = malloc(sizeof(virtio_gpu_unref_backing_t));
    virtio_gpu_ctrl_hdr_t *resp = malloc(sizeof(virtio_gpu_ctrl_hdr_t));
    if (u == NULL || resp == NULL)
    {
        free(u);
        free(resp);
        return false;
    }
    memset(u, 0, sizeof(*u));
    memset(resp, 0, sizeof(*resp));

    u->cmd.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
    u->cmd.hdr.flags = 0;
    u->cmd.hdr.fence_id = 0;
    u->cmd.hdr.ctx_id = 0;
    u->cmd.hdr.padding = 0;
    u->cmd.resource_id = rsc_id;
    u->cmd.padding = 0;
    u->phys = phys;
    u->size = size;

    local_spinlock_lock(&pending_frees_lock);
    u->next = pending_frees;
    pending_frees = u;
    local_spinlock_unlock(&pending_frees_lock);

    if (!virtio_gpu_submitcmd(0, u, sizeof(virtio_gpu_resource_unref_t),
                              resp, sizeof(virtio_gpu_ctrl_hdr_t),
                              virtio_gpu_unref_backing_handler))
    {
        local_spinlock_lock(&pending_frees_lock);
        virtio_gpu_unref_backing_t **pp = &pending_frees;
        while (*pp != NULL)
        {
            if (*pp == u)
            {
                *pp = u->next;
                break;
            }
            pp = &(*pp)->next;
        }
        local_spinlock_unlock(&pending_frees_lock);
        free(u);
        free(resp);
        return false;
    }
    return true;
}

static bool gpu_scanout_release(int idx)
{
    if (idx < 0 || idx >= VIRTIO_GPU_MAX_SCANOUTS)
        return false;
    virtio_gpu_scanout_state_t *scanout = &device.scanouts[idx];
    if (scanout->resource_id == 0)
        return true;

    uint32_t old_id = scanout->resource_id;
    uintptr_t old_phys = scanout->phys_addr;
    size_t old_size = scanout->phys_size;

    // Disable the scanout first so the device stops reading the backing before
    // the resource is detached/unreferenced.
    if (!virtio_gpu_setscanout((uint32_t)idx, 0, 0, 0, 0, 0))
    {
        DEBUG_PRINT("[VirtioGpu] failed to disable scanout\r\n");
        return false;
    }
    if (!virtio_gpu_detachbacking(old_id))
    {
        DEBUG_PRINT("[VirtioGpu] failed to detach backing\r\n");
        return false;
    }
    if (!virtio_gpu_unref_backing(old_id, old_phys, old_size))
    {
        DEBUG_PRINT("[VirtioGpu] failed to unref resource\r\n");
        return false;
    }

    memset(scanout, 0, sizeof(*scanout));
    return true;
}

static bool gpu_configure_scanout(int idx, const virtio_gpu_display_t *mode)
{
    if (idx < 0 || idx >= VIRTIO_GPU_MAX_SCANOUTS || mode == NULL)
        return false;

    uint32_t w = mode->r.width;
    uint32_t h = mode->r.height;
    size_t sz = 0;
    if (!gpu_fb_size(w, h, &sz))
    {
        DEBUG_PRINT("[VirtioGpu] invalid scanout dimensions\r\n");
        return false;
    }

    // Allocate and clear the new backing before tearing down the old scanout,
    // so an OOM leaves the current display intact.
    uintptr_t fbuf = physmem_alloc(0, 0, physmem_alloc_flags_data, sz);
    if (fbuf == PHYSMEM_NO_ALLOC)
    {
        DEBUG_PRINT("[VirtIO-GPU] Out of memory allocating framebuffer.\r\n");
        return false;
    }
    uint32_t *vaddr = (uint32_t *)vmem_phystovirt((intptr_t)fbuf, sz,
                                                  vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (vaddr == NULL)
    {
        physmem_free(fbuf, sz);
        return false;
    }
    memset(vaddr, 0, sz);

    if (device.scanouts[idx].resource_id != 0)
    {
        if (!gpu_scanout_release(idx))
        {
            physmem_free(fbuf, sz);
            return false;
        }
    }

    uint32_t n_res_id = __atomic_fetch_add(&device.resource_ids, 1, __ATOMIC_RELAXED);
    if (n_res_id == 0)
        n_res_id = __atomic_fetch_add(&device.resource_ids, 1, __ATOMIC_RELAXED);

    if (!virtio_gpu_create2d(n_res_id, VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM, w, h))
    {
        physmem_free(fbuf, sz);
        return false;
    }
    if (!virtio_gpu_attachbacking(n_res_id, fbuf, sz))
    {
        (void)virtio_gpu_unref(n_res_id);
        physmem_free(fbuf, sz);
        return false;
    }
    if (!virtio_gpu_setscanout((uint32_t)idx, n_res_id, 0, 0, w, h))
    {
        (void)virtio_gpu_detachbacking(n_res_id);
        if (!virtio_gpu_unref_backing(n_res_id, fbuf, sz))
            DEBUG_PRINT("[VirtioGpu] failed to defer framebuffer free\r\n");
        return false;
    }
    if (!virtio_gpu_transfertohost2d(n_res_id, 0, 0, 0, w, h) ||
        !virtio_gpu_flush(n_res_id, 0, 0, w, h))
    {
        (void)virtio_gpu_setscanout((uint32_t)idx, 0, 0, 0, 0, 0);
        (void)virtio_gpu_detachbacking(n_res_id);
        if (!virtio_gpu_unref_backing(n_res_id, fbuf, sz))
            DEBUG_PRINT("[VirtioGpu] failed to defer framebuffer free\r\n");
        return false;
    }

    device.scanouts[idx].x = 0;
    device.scanouts[idx].y = 0;
    device.scanouts[idx].w = w;
    device.scanouts[idx].h = h;
    device.scanouts[idx].phys_addr = fbuf;
    device.scanouts[idx].phys_size = sz;
    device.scanouts[idx].virt_addr = vaddr;
    device.scanouts[idx].resource_id = n_res_id;
    return true;
}

static bool gpu_process_display_info(void)
{
    virtio_gpu_display_t pmodes[VIRTIO_GPU_MAX_SCANOUTS];
    int state = 0;

    local_spinlock_lock(&device.display_lock);
    state = __atomic_load_n(&device.display_info_state, __ATOMIC_ACQUIRE);
    if (state == 1)
        memcpy(pmodes, device.pending_pmodes, sizeof(pmodes));
    if (state != 0)
        __atomic_store_n(&device.display_info_state, 0, __ATOMIC_RELEASE);
    local_spinlock_unlock(&device.display_lock);

    if (state == 0)
        return true;
    if (state < 0)
    {
        DEBUG_PRINT("[VirtioGpu] display info request failed\r\n");
        return false;
    }

    bool ok = true;
    for (int i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++)
    {
        if (pmodes[i].enabled)
        {
            if (!gpu_configure_scanout(i, &pmodes[i]))
                ok = false;
        }
        else if (device.scanouts[i].resource_id != 0)
        {
            if (!gpu_scanout_release(i))
                ok = false;
        }
    }
    return ok;
}

static void gpu_poll_cb(void *ctx)
{
    ctx = NULL;

    if (device.common_state == NULL || device.common_state->common_cfg == NULL)
        return;

    for (int i = 0; i < VIRTIO_GPU_VIRTQ_COUNT; i++)
    {
        virtio_accept_used(device.common_state, i);
    }

    // Process display info outside accept_used: the response handler only
    // snapshots the pmodes and frees its command buffers.
    if (__atomic_load_n(&device.display_info_state, __ATOMIC_ACQUIRE) != 0)
    {
        if (!gpu_process_display_info())
            DEBUG_PRINT("[VirtioGpu] display update failed\r\n");
    }

    virtio_gpu_config_t *cfg = (virtio_gpu_config_t *)device.common_state->dev_cfg;
    if (cfg != NULL && (cfg->events_read & VIRTIO_GPU_EVENT_DISPLAY))
    {
        DEBUG_PRINT("Display resized\r\n");
        cfg->events_clear = VIRTIO_GPU_EVENT_DISPLAY;
        if (!virtio_gpu_getdisplayinfo(virtio_gpu_displayinit_handler))
            DEBUG_PRINT("[VirtioGpu] failed to request display info\r\n");
    }
}

static void virtio_task_handler(void *arg)
{
    arg = NULL;
    virtio_run_poll_loop(&gpu_poll_state, gpu_poll_cb, NULL);
}

//Implement Display driver API
static int virtio_gpu_drv_getframebuffer(void *state, uintptr_t *addr)
{
    virtio_gpu_driver_state_t *st = (virtio_gpu_driver_state_t *)state;
    if (st == NULL || addr == NULL || st->scanouts[0].virt_addr == NULL)
        return -1;
    *addr = (uintptr_t)st->scanouts[0].virt_addr;

    return 0;
}

static int virtio_gpu_drv_getstatus(void *state, display_status_t *ans)
{
    state = NULL;
    if (ans == NULL)
        return -1;
    *ans = display_status_connected;
    return 0;
}

static int virtio_gpu_drv_getdisplayinfo(void *state, display_res_info_t *res, int *entcnt)
{
    virtio_gpu_driver_state_t *st = (virtio_gpu_driver_state_t *)state;
    if (st == NULL || entcnt == NULL)
        return -1;
    *entcnt = 1;
    if (res != NULL)
    {
        res->w_res = st->scanouts[0].w;
        res->h_res = st->scanouts[0].h;
        res->stride = 0;
        res->refresh_rate = 0;
    }
    return 0;
}

static int virtio_gpu_drv_flush(void *state)
{
    virtio_gpu_driver_state_t *st = (virtio_gpu_driver_state_t *)state;
    if (st == NULL || st->scanouts[0].resource_id == 0)
        return -1;
    if (!virtio_gpu_flush(st->scanouts[0].resource_id, 0, 0,
                          st->scanouts[0].w, st->scanouts[0].h))
        return -1;

    return 0;
}

//TODO: design Graphics driver API, filling command buffers in user space to submit to the driver
static display_desc_t display_config = {
    .display_name = "Virtio GPU Display",
    .connection = display_connection_unkn,
    .handlers = {
        .set_resolution = NULL,
        .set_brightness = NULL,
        .set_state = NULL,
        .get_framebuffer = virtio_gpu_drv_getframebuffer,
        .get_status = virtio_gpu_drv_getstatus,
        .get_displayinfo = virtio_gpu_drv_getdisplayinfo,
        .flush = virtio_gpu_drv_flush,
    },
    .features = display_features_hardware3d | display_features_autoresize | display_features_requireflip,
    .state = &device};

static void virtio_gpu_cleanup(void)
{
    if (device.common_state != NULL)
    {
        virtio_shutdown(device.common_state);
        device.common_state = NULL;
    }

    // After device reset no in-flight DMA can touch these backings.
    for (int i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++)
    {
        if (device.scanouts[i].phys_size != 0)
        {
            physmem_free(device.scanouts[i].phys_addr, device.scanouts[i].phys_size);
            memset(&device.scanouts[i], 0, sizeof(device.scanouts[i]));
        }
    }

    local_spinlock_lock(&pending_frees_lock);
    virtio_gpu_unref_backing_t *u = pending_frees;
    pending_frees = NULL;
    local_spinlock_unlock(&pending_frees_lock);
    while (u != NULL)
    {
        virtio_gpu_unref_backing_t *next = u->next;
        if (u->size != 0)
            physmem_free(u->phys, u->size);
        free(u);
        u = next;
    }

    void *cmd = NULL;
    void *resp = NULL;
    local_spinlock_lock(&device.display_lock);
    cmd = device.display_cmd_buf;
    resp = device.display_resp_buf;
    device.display_cmd_buf = NULL;
    device.display_resp_buf = NULL;
    local_spinlock_unlock(&device.display_lock);
    free(cmd);
    free(resp);

    for (int i = 0; i < VIRTIO_GPU_VIRTQ_COUNT; i++)
    {
        device.avail[i] = NULL;
        device.qlen[i] = 0;
    }
    virtio_poll_set_inited(&gpu_poll_state, 0);
    virtio_poll_set_signalled(&gpu_poll_state, 0);
}

int module_init(void *ecam)
{
    memset(&device, 0, sizeof(device));
    device.display_lock = 0;
    device.submit_lock = 0;
    pending_frees = NULL;
    pending_frees_lock = 0;
    virtio_poll_set_signalled(&gpu_poll_state, 0);
    virtio_poll_set_inited(&gpu_poll_state, 0);
    virtio_poll_set_poll_always(&gpu_poll_state, 1);
    gpu_poll_state.queue_avl = 0;

    if (ecam == NULL)
    {
        DEBUG_PRINT("[VirtioGpu] no device present\r\n");
        return 0;
    }

    DEBUG_PRINT("[VirtioGpu] initializing...\r\n");

    device.qstate[0] = device.controlq;
    device.qstate[1] = device.cursorq;
    memset(device.controlq, 0, sizeof(device.controlq));
    memset(device.cursorq, 0, sizeof(device.cursorq));
    device.avail_idx[0] = 0;
    device.avail_idx[1] = 0;
    device.used_idx[0] = 0;
    device.used_idx[1] = 0;

    device.common_state = virtio_initialize(ecam, intrpt_handler, device.qstate, device.avail_idx, device.used_idx);
    if (device.common_state == NULL)
    {
        DEBUG_PRINT("[VirtioGpu] virtio transport initialization failed\r\n");
        goto fail;
    }
    if (device.common_state->common_cfg == NULL || device.common_state->dev_cfg == NULL)
    {
        DEBUG_PRINT("[VirtioGpu] missing common or device config\r\n");
        goto fail;
    }

    device.resource_ids = 1;

    uint32_t features_lo = virtio_getfeatures(device.common_state, 0);
    uint32_t features_hi = virtio_getfeatures(device.common_state, 1);
    if ((features_hi & 1u) == 0)
    {
        DEBUG_PRINT("[VirtioGpu] VIRTIO_F_VERSION_1 not offered\r\n");
        goto fail;
    }

    device.virgl_mode = false;
    uint32_t want_lo = 0;
    if (features_lo & VIRTIO_GPU_F_VIRGL)
    {
        DEBUG_PRINT("[VirtioGpu] VirGL Support Enabled.\r\n");
        device.virgl_mode = true;
        want_lo = VIRTIO_GPU_F_VIRGL;
    }
    virtio_setfeatures(device.common_state, 1, 1u);
    virtio_setfeatures(device.common_state, 0, want_lo);

    if (!virtio_features_ok(device.common_state))
    {
        DEBUG_PRINT("[VirtioGpu] device rejected FEATURES_OK\r\n");
        goto fail;
    }

    //setup virtqueues
    for (int i = 0; i < VIRTIO_GPU_VIRTQ_COUNT; i++)
    {
        void *qbase = virtio_setupqueue(device.common_state, i, VIRTIO_GPU_VIRTQ_LEN);
        if (qbase == NULL)
        {
            DEBUG_PRINT("[VirtioGpu] queue setup failed\r\n");
            goto fail;
        }
        device.common_state->common_cfg->queue_select = (uint16_t)i;
        uint16_t qlen = device.common_state->common_cfg->queue_size;
        if (qlen == 0 || qlen > VIRTIO_GPU_VIRTQ_LEN)
        {
            DEBUG_PRINT("[VirtioGpu] invalid queue size\r\n");
            goto fail;
        }
        device.qlen[i] = qlen;
        device.avail[i] = (virtq_avail_t *)((uint8_t *)qbase + virtio_queue_avail_offset(qlen));
    }

    virtio_driver_ok(device.common_state);

    if (!virtio_gpu_getdisplayinfo(virtio_gpu_displayinit_handler))
    {
        DEBUG_PRINT("[VirtioGpu] failed to submit display info request\r\n");
        goto fail;
    }

    timer_timeout_t to;
    timer_timeout_start(&to, SEC(2));
    while (__atomic_load_n(&device.display_info_state, __ATOMIC_ACQUIRE) == 0)
    {
        virtio_accept_used(device.common_state, 0);
        virtio_accept_used(device.common_state, 1);
        if (__atomic_load_n(&device.display_info_state, __ATOMIC_ACQUIRE) != 0)
            break;
        if (timer_timeout_expired(&to))
        {
            DEBUG_PRINT("[VirtioGpu] display info timeout\r\n");
            break;
        }
        task_yield();
    }

    if (__atomic_load_n(&device.display_info_state, __ATOMIC_ACQUIRE) != 1)
    {
        DEBUG_PRINT("[VirtioGpu] display info initialization failed\r\n");
        goto fail;
    }
    if (!gpu_process_display_info())
    {
        DEBUG_PRINT("[VirtioGpu] scanout setup failed\r\n");
        goto fail;
    }
    if (device.scanouts[0].resource_id == 0)
    {
        DEBUG_PRINT("[VirtioGpu] no primary scanout available\r\n");
        goto fail;
    }

    if (display_register(&display_config) != 0)
    {
        DEBUG_PRINT("[VirtioGpu] display_register failed\r\n");
        goto fail;
    }

    cs_id ss_id = 0;
    if (task_create_kernel("virtio_gpu_0", task_permissions_kernel, &ss_id) != CS_OK)
    {
        DEBUG_PRINT("[VirtioGpu] task_create_kernel failed\r\n");
        display_unregister(&display_config);
        goto fail;
    }
    if (task_start_kernel(ss_id, virtio_task_handler, NULL) != CS_OK)
    {
        DEBUG_PRINT("[VirtioGpu] task_start_kernel failed\r\n");
        task_end_kernel(ss_id);
        display_unregister(&display_config);
        goto fail;
    }

    virtio_poll_set_inited(&gpu_poll_state, 1);

    return 0;

fail:
    virtio_gpu_cleanup();
    return 0;
}
