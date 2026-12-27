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

// Case-insensitive comparison of the wire-encoded name at `off` in `buf`
// against `exp` (also wire-encoded). Follows compression pointers in `buf`.
static bool dns_name_equal(const uint8_t *buf, int len, int off,
                           const uint8_t *exp, int exp_len) {
    if (exp == NULL || exp_len <= 0)
        return false;
    int o = off;
    int eo = 0;
    int jumps = 0;
    for (;;) {
        if (o < 0 || o >= len)
            return false;
        uint8_t b = buf[o];
        if (b == 0)
            return eo < exp_len && exp[eo] == 0 && eo + 1 == exp_len;
        if ((b & 0xC0) == 0xC0) {
            if (o + 1 >= len)
                return false;
            uint16_t ptr = (uint16_t)(((uint16_t)(b & 0x3F) << 8) | buf[o + 1]);
            if (ptr >= (uint16_t)len || ++jumps > 16)
                return false;
            o = (int)ptr;
            continue;
        }
        if ((b & 0xC0) != 0 || b > 63)
            return false;
        if (o + 1 + (int)b > len)
            return false;
        if (eo >= exp_len || exp[eo] != b || eo + 1 + (int)b > exp_len)
            return false;
        for (int i = 0; i < (int)b; i++) {
            uint8_t c1 = buf[o + 1 + i];
            uint8_t c2 = exp[eo + 1 + i];
            if (c1 >= 'A' && c1 <= 'Z')
                c1 = (uint8_t)(c1 + ('a' - 'A'));
            if (c2 >= 'A' && c2 <= 'Z')
                c2 = (uint8_t)(c2 + ('a' - 'A'));
            if (c1 != c2)
                return false;
        }
        eo += 1 + (int)b;
        o += 1 + (int)b;
    }
}

static int dns_parse_answer_wire(const uint8_t *buf, int len, uint16_t qid,
                                 const uint8_t *exp_name, int exp_name_len,
                                 uint32_t *ip_out_be) {
    if (buf == NULL || ip_out_be == NULL || len < 12)
        return -1;
    if (dns_get_be16(buf + 0) != qid)
        return -1;

    uint16_t flags = dns_get_be16(buf + 2);
    if ((flags & 0x8000u) == 0)  // QR must be set (response)
        return -1;
    if ((flags & 0x7800u) != 0)  // opcode must be standard query (0)
        return -1;
    if ((flags & 0x000Fu) != 0)  // RCODE must be NOERROR (0)
        return -1;

    int qd = (int)dns_get_be16(buf + 4);
    int an = (int)dns_get_be16(buf + 6);
    if (qd != 1 || an == 0)
        return -1;

    int qname_off = 12;
    int qend = dns_skip_name(buf, len, qname_off);
    if (qend < 0 || qend + 4 > len)
        return -1;
    if (exp_name != NULL &&
        !dns_name_equal(buf, len, qname_off, exp_name, exp_name_len))
        return -1;
    uint16_t qtype = dns_get_be16(buf + qend);
    uint16_t qclass = dns_get_be16(buf + qend + 2);
    if (qtype != 1 || qclass != 1)  // A / IN
        return -1;

    int off = qend + 4;
    for (int i = 0; i < an; i++) {
        off = dns_skip_name(buf, len, off);
        if (off < 0 || off + 10 > len)
            return -1;
        uint16_t type = dns_get_be16(buf + off);
        uint16_t cls = dns_get_be16(buf + off + 2);
        uint16_t rdlen = dns_get_be16(buf + off + 8);
        int rdata = off + 10;
        if (rdata + (int)rdlen > len)
            return -1;
        if (type == 1 && cls == 1 && rdlen == 4) {  // IN A record
            memcpy(ip_out_be, buf + rdata, 4);
            return 0;
        }
        off = rdata + (int)rdlen;
    }
    return -1;
}

int dns_parse_answer(const uint8_t *buf, int len, uint16_t qid, uint32_t *ip_out_be) {
    return dns_parse_answer_wire(buf, len, qid, NULL, 0, ip_out_be);
}

int dns_parse_answer_for(const uint8_t *buf, int len, uint16_t qid,
                         const char *name, uint32_t *ip_out_be) {
    if (name == NULL)
        return -1;
    uint8_t wire[256];
    int wl = dns_encode_name(name, wire, (int)sizeof(wire));
    if (wl < 0)
        return -1;
    return dns_parse_answer_wire(buf, len, qid, wire, wl, ip_out_be);
}

// --- Synchronous resolver ----------------------------------------------------

typedef struct {
    int lock;
    volatile int done;
    int len;
    uint8_t buf[512];
    bool active;
    uint32_t gen;       // query generation token
    void *iface;
    uint32_t server_ip; // expected reply source, network order
    uint16_t sport;     // expected reply destination port
    uint16_t qid;
    int qname_len;
    uint8_t qname[256]; // expected question name in DNS wire format
} dns_rx_ctx_t;

// Per-query binding wrapper: ties the UDP handler to one query generation so a
// late callback from an old binding can never satisfy/overwrite a newer query.
typedef struct {
    dns_rx_ctx_t *ctx;
    uint32_t gen;
} dns_rx_binding_t;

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
    dns_rx_binding_t *binding = (dns_rx_binding_t *)ctx_v;
    (void)src_mac;
    if (binding == NULL || binding->ctx == NULL)
        return;
    dns_rx_ctx_t *ctx = binding->ctx;
    if (src_port != DNS_PORT || payload == NULL || len <= 0)
        return;
    if (len > (int)sizeof(ctx->buf))
        return;

    local_spinlock_lock(&ctx->lock);
    if (!ctx->active || binding->gen != ctx->gen || ctx->done ||
        iface != ctx->iface || src_ip != ctx->server_ip ||
        dst_port != ctx->sport) {
        local_spinlock_unlock(&ctx->lock);
        return;  // stale / spoofed / duplicate reply: do not overwrite buffer
    }
    uint32_t ip = 0;
    if (dns_parse_answer_wire((const uint8_t *)payload, len, ctx->qid,
                              ctx->qname, ctx->qname_len, &ip) != 0) {
        local_spinlock_unlock(&ctx->lock);
        return;
    }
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

    int qnlen = qlen - 12 - 4;
    if (qnlen <= 0 || qnlen > (int)sizeof(g_dns_rx.qname)) {
        dns_resolve_unlock();
        return -1;
    }

    int span = 20000;
    uint16_t sport = 0;
    int base = (int)(seq % (uint32_t)span);
    dns_rx_binding_t binding;
    binding.ctx = &g_dns_rx;
    binding.gen = seq;
    for (int k = 0; k < 16; k++) {
        uint16_t p = (uint16_t)(30000 + ((base + k) % span));
        if (udp_bind(p, dns_rx_handler, &binding) == 0) {
            sport = p;
            break;
        }
    }
    if (sport == 0) {
        dns_resolve_unlock();
        return -1;
    }

    local_spinlock_lock(&g_dns_rx.lock);
    g_dns_rx.active = true;
    g_dns_rx.gen = seq;
    g_dns_rx.iface = iface;
    g_dns_rx.server_ip = dns_ip;
    g_dns_rx.sport = sport;
    g_dns_rx.qid = qid;
    g_dns_rx.qname_len = qnlen;
    memcpy(g_dns_rx.qname, qbuf + 12, (size_t)qnlen);
    g_dns_rx.done = 0;
    g_dns_rx.len = 0;
    local_spinlock_unlock(&g_dns_rx.lock);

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
                int pr = dns_parse_answer_wire(g_dns_rx.buf, g_dns_rx.len, qid,
                                               g_dns_rx.qname,
                                               g_dns_rx.qname_len, &ip);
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
    local_spinlock_lock(&g_dns_rx.lock);
    g_dns_rx.active = false;
    g_dns_rx.done = 0;
    g_dns_rx.len = 0;
    g_dns_rx.gen = 0;
    local_spinlock_unlock(&g_dns_rx.lock);
    dns_resolve_unlock();
    return ret;
}
