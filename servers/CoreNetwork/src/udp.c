/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdlib.h>
#include <string.h>
#include <cardinal/local_spinlock.h>

#include "SysTaskMgr/task.h"

#include "udp.h"
#include "ip.h"
#include "checksum.h"
#include "dhcp.h"
#include "CoreNetwork/udp.h"

// UDP checksum covers a pseudo-header + the UDP segment (header, including the
// stored checksum field, + payload). A valid packet folds to zero, so there is
// no need to zero/restore the checksum field -- the packet is never mutated.
//
// All multi-byte IP/UDP fields sit in network byte order in memory, and
// net_csum_acc reads raw bytes; the internet-checksum byte-order property
// (RFC 1071) makes the fold-to-zero check endianness-independent. `avail` is the
// number of segment bytes actually received. A datagram whose on-wire UDP length
// exceeds the bytes available (or disagrees with the IPv4 payload length) is
// malformed and rejected, never clamped: clamping would verify the checksum over
// a different length than the sender summed.

static int udp_seg_len(const udp_t *udp, int avail) {
    if (avail < (int)sizeof(udp_t))  // fewer bytes than the header -> can't even
        return -1;                   // read udp->len without going out of bounds
    int seg_len = (int)TO_LE_FRM_BE_16(udp->len);
    if (seg_len < (int)sizeof(udp_t))  // shorter than the UDP header -> malformed
        return -1;
    if (seg_len > avail)               // truncated / lying length -> reject
        return -1;
    return seg_len;
}

// One's-complement sum over the IPv4/UDP pseudo-header (src ip, dst ip, zero,
// protocol, on-wire UDP length). `udp_len_be` is the UDP length field in network
// byte order -- the same value the sender summed. Shared by the rx verify path
// and the tx build path so they cannot drift.
static uint32_t udp_ipv4_pseudo_sum(uint32_t src_ip_be, uint32_t dst_ip_be,
                                    uint16_t udp_len_be) {
    uint8_t ph[12];
    memcpy(ph + 0, &src_ip_be, 4);   // network order in memory
    memcpy(ph + 4, &dst_ip_be, 4);
    ph[8] = 0;
    ph[9] = IP_PROTOCOL_UDP;
    memcpy(ph + 10, &udp_len_be, 2); // network order on-wire length
    return net_csum_acc(0, ph, sizeof(ph));
}

static int udp_ipv4_csum_ok(const ipv4_t *packet, const udp_t *udp, int seg_len) {
    uint32_t sum = udp_ipv4_pseudo_sum(packet->src_ip, packet->dst_ip, udp->len);
    sum = net_csum_acc(sum, udp, seg_len);
    return net_csum_fold(sum) == 0;
}

// --- Port binding table -------------------------------------------------------
//
// A small static table mapping a destination port to a handler. Protected by a
// spinlock (like the ARP cache); a matching handler is looked up under the lock
// and invoked after releasing it, so a handler is free to call back into
// udp_send_to / udp_bind / udp_unbind without self-deadlocking.
//
// Unbind lifetime / use-after-free safety:
// Each active callback has a small stack-allocated frame linked into its
// binding's `active` list (so it can be identified by task id). udp_unbind()
// marks the slot `bound = false` (stopping new dispatches) and waits until every
// callback except any invoked by the calling task itself has returned. Waiting
// for self would deadlock when a handler unbinds its own port, so that case
// leaves the slot in a draining state: the callback epilogue frees the slot once
// the last in-flight callback (including the self one) finishes. While draining,
// `used` remains true so the slot cannot be reused until the callback has fully
// returned and the caller can safely free its ctx. `unbind_waiters` keeps a
// slot reserved while a non-self unbind is waking up, so a rebind cannot race
// with the unbinder clearing the slot.

#define UDP_MAX_BINDINGS 16

typedef struct udp_callback_frame {
    struct udp_callback_frame *next;
    cs_id task;
} udp_callback_frame_t;

typedef struct {
    uint16_t port;       // host order
    bool used;           // slot occupied (bound or draining an in-flight callback)
    bool bound;          // accepting new dispatches
    udp_handler_t handler;
    void *ctx;
    int inflight;        // callbacks currently executing
    int unbind_waiters;  // udp_unbind callers draining this slot
    udp_callback_frame_t *active;  // stack frames of in-flight callbacks
} udp_binding_t;

static udp_binding_t udp_bindings[UDP_MAX_BINDINGS];
static int udp_bind_lock = 0;

static void udp_binding_clear_locked(udp_binding_t *b) {
    b->port = 0;
    b->used = false;
    b->bound = false;
    b->handler = NULL;
    b->ctx = NULL;
    b->inflight = 0;
    b->unbind_waiters = 0;
    b->active = NULL;
}

int udp_bind(uint16_t port, udp_handler_t handler, void *ctx) {
    if (port == 0 || handler == NULL)
        return -1;

    local_spinlock_lock(&udp_bind_lock);
    int slot = -1;
    for (int i = 0; i < UDP_MAX_BINDINGS; i++) {
        if (udp_bindings[i].used && udp_bindings[i].bound &&
            udp_bindings[i].port == port) {
            local_spinlock_unlock(&udp_bind_lock);  // already bound
            return -1;
        }
        if (!udp_bindings[i].used && slot < 0)
            slot = i;
    }
    if (slot < 0) {
        local_spinlock_unlock(&udp_bind_lock);      // table full
        return -1;
    }
    udp_bindings[slot].port = port;
    udp_bindings[slot].handler = handler;
    udp_bindings[slot].ctx = ctx;
    udp_bindings[slot].inflight = 0;
    udp_bindings[slot].unbind_waiters = 0;
    udp_bindings[slot].active = NULL;
    udp_bindings[slot].bound = true;
    udp_bindings[slot].used = true;
    local_spinlock_unlock(&udp_bind_lock);
    return 0;
}

int udp_unbind(uint16_t port) {
    local_spinlock_lock(&udp_bind_lock);
    int slot = -1;
    for (int i = 0; i < UDP_MAX_BINDINGS; i++) {
        if (udp_bindings[i].used && udp_bindings[i].bound &&
            udp_bindings[i].port == port) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        local_spinlock_unlock(&udp_bind_lock);
        return -1;
    }

    udp_binding_t *b = &udp_bindings[slot];
    b->bound = false;  // no new dispatch from here on
    b->unbind_waiters++;

    // Count callbacks belonging to the calling task (normally 0 or 1): we must
    // not wait for our own callback to return or self-unbind would deadlock.
    cs_id self = task_current();
    int self_inflight = 0;
    for (udp_callback_frame_t *f = b->active; f != NULL; f = f->next) {
        if (f->task == self)
            self_inflight++;
    }

    while (b->inflight > self_inflight) {
        local_spinlock_unlock(&udp_bind_lock);
        task_yield();
        local_spinlock_lock(&udp_bind_lock);
    }

    if (b->inflight == 0) {
        // All callbacks have returned (or this was not called from one).
        udp_binding_clear_locked(b);
    } else {
        // Called from inside a callback: leave the slot reserved and draining;
        // the callback epilogue clears it when the last callback returns.
        b->unbind_waiters--;
    }
    local_spinlock_unlock(&udp_bind_lock);
    return 0;
}

int udp_send_to(void *iface_v, uint32_t dst_ip, const uint8_t *dst_mac,
                uint16_t src_port, uint16_t dst_port,
                const void *payload, int len) {
    if (iface_v == NULL || dst_mac == NULL || len < 0)
        return -1;
    if (len > 0 && payload == NULL)
        return -1;
    if (len > IPV4_MAX_PAYLOAD - (int)sizeof(udp_t))
        return -1;

    interface_def_t *iface = (interface_def_t *)iface_v;
    interface_config_t cfg;
    interface_config_get(iface, &cfg);
    if (!cfg.configured || cfg.ip == 0)
        return -1;  // unconfigured interface has no source address

    // Capture the source address once so the checksum pseudo-header and the
    // IPv4 header are guaranteed to use the same value even if DHCP applies a
    // new lease concurrently.
    uint32_t src_ip = cfg.ip;
    int seg_len = (int)sizeof(udp_t) + len;

    uint8_t *buf = (uint8_t *)malloc((size_t)seg_len);
    if (buf == NULL)
        return -1;

    udp_t *udp = (udp_t *)buf;
    udp->src_port = TO_BE_FRM_LE_16(src_port);
    udp->dst_port = TO_BE_FRM_LE_16(dst_port);
    udp->len = TO_BE_FRM_LE_16((uint16_t)seg_len);
    udp->csum = 0;
    if (len > 0)
        memcpy(udp->body, payload, (size_t)len);

    uint32_t sum = udp_ipv4_pseudo_sum(src_ip, dst_ip, udp->len);
    uint16_t csum = net_csum_fold(net_csum_acc(sum, udp, seg_len));
    // A computed checksum of zero is transmitted as all-ones, since 0 on the wire
    // means "no checksum" for UDP-over-IPv4 (RFC 768).
    udp->csum = (csum == 0) ? 0xFFFF : csum;

    int ret = ipv4_tx_raw(iface, src_ip, dst_ip, dst_mac, IP_PROTOCOL_UDP,
                          buf, seg_len);

    free(buf);
    return ret;
}

int udp_ipv4_rx(interface_def_t *interface, const uint8_t *src_mac, ipv4_t *packet,
                int hdr_len, int len) {
    if (interface == NULL || packet == NULL || hdr_len < (int)sizeof(ipv4_t) ||
        len < 0)
        return 0;

    // The UDP header begins after the IPv4 header (hdr_len, which accounts for
    // options when ihl > 5), not at a fixed offset. The caller has validated
    // that hdr_len + len lies within the received frame.
    udp_t *udp = (udp_t *)((uint8_t *)packet + hdr_len);
    int seg_len = udp_seg_len(udp, len);
    if (seg_len < 0)
        return 0;  // malformed / truncated -> drop
    if (seg_len != len)
        return 0;  // UDP length must match the IPv4 payload length exactly

    uint16_t dst_port = TO_LE_FRM_BE_16(udp->dst_port);
    uint16_t src_port = TO_LE_FRM_BE_16(udp->src_port);

    // Local-delivery gate: accept only datagrams addressed to this configured
    // interface, limited broadcast (e.g. DHCP replies), or DHCP client port 68.
    interface_config_t cfg;
    interface_config_get(interface, &cfg);
    bool configured = cfg.configured && cfg.ip != 0;
    bool local = configured && packet->dst_ip == cfg.ip;
    bool broadcast = packet->dst_ip == IPV4_ADDR(255, 255, 255, 255);
    bool dhcp = dst_port == DHCP_CLIENT_PORT;
    // Only DHCP (port 68) may be delivered via limited broadcast or before the
    // interface has an address; other bound ports require the local IP.
    if (!local && !(dhcp && (broadcast || !configured)))
        return 0;

    // A transmitted checksum of 0 means "no checksum" for UDP-over-IPv4.
    if (udp->csum != 0 && !udp_ipv4_csum_ok(packet, udp, seg_len))
        return 0;  // bad checksum -> drop

    // Look up the bound handler under the lock, then release it before invoking
    // the handler (which may reply via udp_send_to / re-enter the table). Track
    // the callback with a stack frame so udp_unbind can wait for it.
    udp_callback_frame_t frame;
    frame.next = NULL;
    frame.task = task_current();

    udp_binding_t *binding = NULL;
    udp_handler_t handler = NULL;
    void *ctx = NULL;
    local_spinlock_lock(&udp_bind_lock);
    for (int i = 0; i < UDP_MAX_BINDINGS; i++) {
        if (udp_bindings[i].used && udp_bindings[i].bound &&
            udp_bindings[i].port == dst_port) {
            binding = &udp_bindings[i];
            handler = binding->handler;
            ctx = binding->ctx;
            binding->inflight++;
            frame.next = binding->active;
            binding->active = &frame;
            break;
        }
    }
    local_spinlock_unlock(&udp_bind_lock);

    if (binding != NULL) {
        int payload_len = seg_len - (int)sizeof(udp_t);
        handler(ctx, interface, packet->src_ip, src_mac, src_port, dst_port,
                udp->body, payload_len);

        local_spinlock_lock(&udp_bind_lock);
        udp_callback_frame_t **pp = &binding->active;
        while (*pp != NULL) {
            if (*pp == &frame) {
                *pp = frame.next;
                break;
            }
            pp = &(*pp)->next;
        }
        binding->inflight--;
        if (!binding->bound && binding->inflight == 0 &&
            binding->unbind_waiters == 0)
            udp_binding_clear_locked(binding);
        local_spinlock_unlock(&udp_bind_lock);
    }
    // No binding for this port -> drop silently.
    return 0;
}

static int udp_ipv6_csum_ok(const ipv6_t *packet, const udp_t *udp, int seg_len) {
    uint8_t ph[40];
    memcpy(ph + 0, packet->src_ip, 16);
    memcpy(ph + 16, packet->dst_ip, 16);
    // Upper-layer length is the sender's on-wire UDP length (RFC 8200 pseudo-
    // header), matching the IPv4 path.
    uint32_t ulen_be = TO_BE_FRM_LE_32((uint32_t)TO_LE_FRM_BE_16(udp->len));
    memcpy(ph + 32, &ulen_be, 4);         // upper-layer length, network order
    ph[36] = ph[37] = ph[38] = 0;
    ph[39] = IP_PROTOCOL_UDP;
    uint32_t sum = net_csum_acc(0, ph, sizeof(ph));
    sum = net_csum_acc(sum, udp, seg_len);
    return net_csum_fold(sum) == 0;
}

int udp_ipv6_rx(interface_def_t *interface, ipv6_t *packet, int len) {
    if (packet == NULL || len < 0)
        return 0;
    udp_t *udp = (udp_t *)packet->body;
    int seg_len = udp_seg_len(udp, len);
    if (seg_len < 0 || seg_len != len)
        return 0;  // malformed -> drop

    // Unlike IPv4, the UDP checksum is mandatory over IPv6.
    if (udp_ipv6_csum_ok(packet, udp, seg_len)) {
        DEBUG_PRINT("UDPv6!!\r\n");
        //From here, the packet gets queued into the destination udp port, if present
        //If not present, the packet is dropped
    }

    interface = NULL;
    return 0;
}
