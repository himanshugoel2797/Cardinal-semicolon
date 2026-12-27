/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdint.h>
#include <string.h>
#include <types.h>
#include <cardinal/local_spinlock.h>

#include "SysTaskMgr/task.h"
#include "SysTimer/timer.h"

#include "dns.h"
#include "ip.h"
#include "arp.h"
#include "CoreNetwork/udp.h"

// --- Pure encode / parse helpers --------------------------------------------

static void dns_put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint16_t dns_get_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

int dns_encode_name(const char *name, uint8_t *out, int out_cap) {
    if (name == NULL || out == NULL || out_cap <= 0)
        return -1;
    if (name[0] == '\0')
        return -1;

    int pos = 0;
    const char *p = name;
    for (;;) {
        const char *label = p;
        while (*p != '\0' && *p != '.')
            p++;
        int l = (int)(p - label);
        if (l <= 0 || l > 63)
            return -1;  // empty (leading/double/trailing dot) or oversized label
        if (pos + 1 + l + 1 > out_cap)
            return -1;  // need room for the length byte and final terminator
        out[pos++] = (uint8_t)l;
        memcpy(out + pos, label, (size_t)l);
        pos += l;
        if (*p == '.') {
            p++;
            if (*p == '\0')
                return -1;  // trailing dot -> empty final label
            continue;
        }
        break;
    }
    if (pos + 1 > out_cap)
        return -1;
    out[pos++] = 0;
    if (pos > 255)
        return -1;
    return pos;
}

int dns_build_query(uint16_t qid, const char *name, uint8_t *out, int out_cap) {
    if (out == NULL || out_cap < 12 + 1 + 4)
        return -1;
    int qn = dns_encode_name(name, out + 12, out_cap - 12 - 4);
    if (qn < 0)
        return -1;
    int total = 12 + qn + 4;
    if (total > out_cap)
        return -1;

    memset(out, 0, 12);
    dns_put_be16(out + 0, qid);
    dns_put_be16(out + 2, 0x0100);  // flags: RD (recursion desired)
    dns_put_be16(out + 4, 1);       // QDCOUNT = 1
    int o = 12 + qn;
    dns_put_be16(out + o, 1);       // QTYPE = A
    dns_put_be16(out + o + 2, 1);   // QCLASS = IN
    return total;
}

// Offset just past the name at `off`: walk labels to a zero terminator, or a
// 2-byte compression pointer (top two bits set). Returns -1 if malformed.
static int dns_skip_name(const uint8_t *buf, int len, int off) {
    int o = off;
    while (o < len) {
        uint8_t b = buf[o];
        if (b == 0)
            return o + 1;
        if ((b & 0xC0) == 0xC0)
            return (o + 2 <= len) ? o + 2 : -1;
        if ((b & 0xC0) != 0 || b > 63)
            return -1;
        if (o + 1 + (int)b > len)
            return -1;
        o += 1 + (int)b;
    }
    return -1;
}

int dns_parse_answer(const uint8_t *buf, int len, uint16_t qid, uint32_t *ip_out_be) {
    if (buf == NULL || ip_out_be == NULL || len < 12)
        return -1;
    if (dns_get_be16(buf + 0) != qid)
        return -1;
    int qd = (int)dns_get_be16(buf + 4);
    int an = (int)dns_get_be16(buf + 6);
    if (an == 0)
        return -1;

    int off = 12;
    for (int i = 0; i < qd; i++) {
        off = dns_skip_name(buf, len, off);
        if (off < 0 || off + 4 > len)
            return -1;
        off += 4;
    }

    for (int i = 0; i < an; i++) {
        off = dns_skip_name(buf, len, off);
        if (off < 0 || off + 10 > len)
            return -1;
        uint16_t type = dns_get_be16(buf + off);
        uint16_t rdlen = dns_get_be16(buf + off + 8);
        int rdata = off + 10;
        if (rdata + (int)rdlen > len)
            return -1;
        if (type == 1 && rdlen == 4) {  // A record
            memcpy(ip_out_be, buf + rdata, 4);
            return 0;
        }
        off = rdata + (int)rdlen;
    }
    return -1;
}

// --- Synchronous resolver ----------------------------------------------------

typedef struct {
    int lock;
    volatile int done;
    int len;
    uint8_t buf[512];
} dns_rx_ctx_t;

static dns_rx_ctx_t g_dns_rx;
static uint32_t g_dns_seq;
static int g_dns_seq_lock = 0;

// The resolver uses one shared receive context/port binding, so serialize
// dns_resolve() calls. Wait with task_sleep rather than spinning on a lock:
// resolution blocks for up to several seconds while awaiting a reply.
static int g_dns_busy = 0;

static void dns_resolve_lock(void) {
    while (__sync_lock_test_and_set(&g_dns_busy, 1))
        task_sleep(task_current(), MS(5));
}

static void dns_resolve_unlock(void) {
    __sync_lock_release(&g_dns_busy);
}

static void dns_rx_handler(void *ctx_v, void *iface, uint32_t src_ip,
                           const uint8_t *src_mac, uint16_t src_port,
                           uint16_t dst_port, const void *payload, int len) {
    dns_rx_ctx_t *ctx = (dns_rx_ctx_t *)ctx_v;
    (void)iface;
    (void)src_ip;
    (void)src_mac;
    (void)dst_port;
    if (ctx == NULL || src_port != DNS_PORT || payload == NULL || len <= 0)
        return;
    if (len > (int)sizeof(ctx->buf))
        return;
    local_spinlock_lock(&ctx->lock);
    memcpy(ctx->buf, payload, (size_t)len);
    ctx->len = len;
    ctx->done = 1;
    local_spinlock_unlock(&ctx->lock);
}

static uint64_t dns_now_ns(void) {
    uint64_t t = timer_timestamp_ns();
    return t == TIMER_NO_COUNTER ? 0 : t;
}

static void dns_sleep_ms(uint64_t ms) {
    task_sleep(task_current(), ms * 1000000ull);
}

static uint32_t dns_next_seq(void) {
    local_spinlock_lock(&g_dns_seq_lock);
    uint32_t s = ++g_dns_seq;
    local_spinlock_unlock(&g_dns_seq_lock);
    return s;
}

int dns_resolve(interface_def_t *iface, const char *name, uint32_t *ip_out_be) {
    if (iface == NULL || name == NULL || ip_out_be == NULL)
        return -1;

    dns_resolve_lock();

    uint32_t dns_ip = iface->dns[0] != 0 ? iface->dns[0] : IPV4_ADDR(10, 0, 2, 3);
    uint32_t next_hop = route_next_hop(iface, dns_ip);
    if (next_hop == 0) {
        dns_resolve_unlock();
        return -1;
    }

    uint8_t dst_mac[6];
    bool have_mac = false;
    for (int t = 0; t < 4; t++) {
        if (arp_resolve(iface, next_hop, dst_mac) == 0) {
            have_mac = true;
            break;
        }
        dns_sleep_ms(250);
    }
    if (!have_mac) {
        dns_resolve_unlock();
        return -1;
    }

    uint8_t qbuf[512];
    uint32_t seq = dns_next_seq();
    uint64_t now = dns_now_ns();
    uint16_t qid = (uint16_t)((seq * 2654435761u) ^ (uint32_t)(now >> 16));
    int qlen = dns_build_query(qid, name, qbuf, (int)sizeof(qbuf));
    if (qlen < 0) {
        dns_resolve_unlock();
        return -1;
    }

    int span = 20000;
    uint16_t sport = 0;
    int base = (int)(seq % (uint32_t)span);
    for (int k = 0; k < 16; k++) {
        uint16_t p = (uint16_t)(30000 + ((base + k) % span));
        if (udp_bind(p, dns_rx_handler, &g_dns_rx) == 0) {
            sport = p;
            break;
        }
    }
    if (sport == 0) {
        dns_resolve_unlock();
        return -1;
    }

    int ret = -1;
    for (int t = 0; t < 3 && ret < 0; t++) {
        local_spinlock_lock(&g_dns_rx.lock);
        g_dns_rx.done = 0;
        g_dns_rx.len = 0;
        local_spinlock_unlock(&g_dns_rx.lock);

        if (udp_send_to(iface, dns_ip, dst_mac, sport, DNS_PORT, qbuf, qlen) != 0)
            continue;

        uint64_t timeout = SEC(1) << t;  // 1s, 2s, 4s
        uint64_t start = dns_now_ns();
        bool timed = start != 0;
        int max_iters = (int)(timeout / MS(20)) + 1;
        for (int i = 0; i < max_iters; i++) {
            int done;
            local_spinlock_lock(&g_dns_rx.lock);
            done = g_dns_rx.done;
            if (done) {
                uint32_t ip = 0;
                int pr = dns_parse_answer(g_dns_rx.buf, g_dns_rx.len, qid, &ip);
                g_dns_rx.done = 0;
                local_spinlock_unlock(&g_dns_rx.lock);
                if (pr == 0) {
                    *ip_out_be = ip;
                    ret = 0;
                    break;
                }
            } else {
                local_spinlock_unlock(&g_dns_rx.lock);
            }
            if (timed) {
                uint64_t now2 = dns_now_ns();
                if (now2 == 0 || now2 - start >= timeout)
                    break;
            }
            dns_sleep_ms(20);
        }
    }

    udp_unbind(sport);
    dns_resolve_unlock();
    return ret;
}
