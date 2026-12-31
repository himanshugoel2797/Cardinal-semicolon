// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>
#include <cardinal/local_spinlock.h>

#include "boot_information.h"
#include "CoreNetwork/udp.h"
#include "CoreNetwork/rdt.h"
#include "SysIPC/ipc.h"
#include "SysTaskMgr/task.h"
#include "corenetwork_iface.h"

// CoreNetDebug -- an optional, cmdline-gated network debug endpoint built on the
// general UDP + RDT facilities CoreNetwork exports. It gives a swap-free, far-
// faster-than-serial way to poke the running OS:
//
//   UDP 1337 (echo)   : every datagram is bounced straight back to the sender.
//                       Liveness + round-trip latency.
//   UDP 1338 (upload) : a reliable named-blob receiver (RDT). On completion the
//                       blob is summarized + digested to the debug console so a
//                       host tool can confirm integrity end-to-end.
//
// It is inert unless the kernel command line carries "cardinal.netdbg" -- this
// is a remote attack surface, so it is opt-in just like the serial debug shell.

#define NETDBG_ECHO_PORT 1337
#define NETDBG_UPLOAD_PORT 1338
#define NETDBG_CAP_CACHE 8

// SysIPC capabilities are owned by task_current(), and the UDP RX handler runs
// in the network driver's task context rather than module_init's task. Cache one
// "corenetwork" capability per task so the per-datagram echo path does not do a
// lookup/release on every packet. The first lookup for a driver task lazily
// allocates that task's capability table (SysIPC does this outside ipc_lock).
// If the cache is full, fall back to a transient lookup/release.
typedef struct {
    cs_id task;
    ipc_cap_t cap;
} netdbg_cap_entry_t;

static netdbg_cap_entry_t netdbg_caps[NETDBG_CAP_CACHE];
static int netdbg_caps_lock = 0;

static ipc_cap_t netdbg_acquire_corenetwork_cap(bool *cached) {
    *cached = false;
    cs_id tid = task_current();
    if (tid == 0)
        return IPC_CAP_INVALID;

    local_spinlock_lock(&netdbg_caps_lock);
    for (int i = 0; i < NETDBG_CAP_CACHE; i++) {
        if (netdbg_caps[i].cap != IPC_CAP_INVALID &&
            netdbg_caps[i].task == tid) {
            ipc_cap_t cap = netdbg_caps[i].cap;
            local_spinlock_unlock(&netdbg_caps_lock);
            *cached = true;
            return cap;
        }
    }
    local_spinlock_unlock(&netdbg_caps_lock);

    ipc_cap_t cap = IPC_CAP_INVALID;
    if (ipc_endpoint_lookup("corenetwork", &cap) != CS_OK)
        return IPC_CAP_INVALID;

    local_spinlock_lock(&netdbg_caps_lock);
    // Another context for the same task may have populated the cache while the
    // lock was dropped for the lookup; reuse that one and release the duplicate.
    for (int i = 0; i < NETDBG_CAP_CACHE; i++) {
        if (netdbg_caps[i].cap != IPC_CAP_INVALID &&
            netdbg_caps[i].task == tid) {
            ipc_cap_t existing = netdbg_caps[i].cap;
            local_spinlock_unlock(&netdbg_caps_lock);
            (void)ipc_cap_release(cap);
            *cached = true;
            return existing;
        }
    }
    for (int i = 0; i < NETDBG_CAP_CACHE; i++) {
        if (netdbg_caps[i].cap == IPC_CAP_INVALID) {
            netdbg_caps[i].task = tid;
            netdbg_caps[i].cap = cap;
            local_spinlock_unlock(&netdbg_caps_lock);
            *cached = true;
            return cap;
        }
    }
    local_spinlock_unlock(&netdbg_caps_lock);
    return cap;  // caller releases after this transient use
}

static void echo_handler(void *ctx, void *iface, uint32_t src_ip,
                         const uint8_t *src_mac, uint16_t src_port,
                         uint16_t dst_port, const void *payload, int len) {
    (void)ctx;
    if (iface == NULL || src_mac == NULL)
        return;
    if (len < 0)
        len = 0;
    if (len > 0 && payload == NULL)
        return;

    // Bounce the payload back to where it came from through the CoreNetwork
    // SysIPC service interface (generated client stub + dispatch table). In
    // stage 1 this still runs in kernel space; the same call becomes a real
    // cross-address-space IPC when CoreNetwork moves to its own task.
    bool cached = false;
    ipc_cap_t cap = netdbg_acquire_corenetwork_cap(&cached);
    if (cap == IPC_CAP_INVALID) {
        DEBUG_PRINT("[CoreNetDebug] corenetwork endpoint unavailable\r\n");
        return;
    }

    corenetwork_udp_send_req_t req;
    memset(&req, 0, sizeof(req));
    req.iface = (uint64_t)(uintptr_t)iface;
    req.dst_ip = src_ip;
    memcpy(req.dst_mac, src_mac, 6);
    req.src_port = dst_port;
    req.dst_port = src_port;

    if (len > (int)sizeof(req.payload))
        len = (int)sizeof(req.payload);
    req.payload_len = (uint16_t)len;
    if (len > 0)
        memcpy(req.payload, payload, (size_t)len);

    corenetwork_udp_send_rep_t rep;
    memset(&rep, 0, sizeof(rep));
    cs_error err = corenetwork_udp_send(cap, &req, &rep);
    if (err != CS_OK || rep.status != 0) {
        DEBUG_PRINT("[CoreNetDebug] udp_send via SysIPC failed\r\n");
    }
    if (!cached)
        (void)ipc_cap_release(cap);
}

static void on_upload(void *ctx, void *iface, uint32_t src_ip,
                      const uint8_t *src_mac, uint16_t src_port,
                      const char *name, void *data, int len) {
    (void)ctx;
    (void)iface;
    (void)src_ip;
    (void)src_mac;
    (void)src_port;

    // A small order-sensitive digest so the host can confirm the blob arrived
    // intact (not just at the right length). Cheap and dependency-free.
    uint32_t digest = 2166136261u;  // FNV-1a basis
    const uint8_t *p = (const uint8_t *)data;
    if (len < 0)
        len = 0;
    if (p != NULL) {
        for (int i = 0; i < len; i++) {
            digest ^= p[i];
            digest *= 16777619u;
        }
    }

    char tmp[16];
    // Fixed-width 8-digit lowercase hex, formatted from the unsigned value so
    // negative int conversions can never affect the output (e.g. 0x0000abcd).
    static const char hex_digits[] = "0123456789abcdef";
    char hex[9];
    hex[8] = '\0';
    uint32_t v = digest;
    for (int i = 7; i >= 0; i--) {
        hex[i] = hex_digits[v & 0xFu];
        v >>= 4;
    }
    DEBUG_PRINT("[CoreNetDebug] upload complete: name='");
    DEBUG_PRINT(name != NULL ? name : "(null)");
    DEBUG_PRINT("' len=");
    DEBUG_PRINT(itoa(len, tmp, 10));
    DEBUG_PRINT(" digest=0x");
    DEBUG_PRINT(hex);
    DEBUG_PRINT("\r\n");
}

int module_init() {
    CardinalBootInfo *bi = GetBootInfo();
    if (bi == NULL || strstr(bi->Cmdline, "cardinal.netdbg") == NULL)
        return 0;  // not requested -> stay inert

    if (udp_bind(NETDBG_ECHO_PORT, echo_handler, NULL) != 0) {
        DEBUG_PRINT("[CoreNetDebug] failed to bind echo port\r\n");
        return 0;
    }

    if (rdt_listen(NETDBG_UPLOAD_PORT, on_upload, NULL) != 0) {
        DEBUG_PRINT("[CoreNetDebug] failed to listen on upload port\r\n");
        udp_unbind(NETDBG_ECHO_PORT);
        return 0;
    }

    DEBUG_PRINT("[CoreNetDebug] enabled (echo 1337, upload 1338)\r\n");
    return 0;
}
