// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cardinal/local_spinlock.h>

#include "SysTimer/timer.h"
#include "checksum.h"
#include "CoreNetwork/tcp.h"
#include "tcp.h"

// Port of the June Lisp corenetwork TCP implementation. See
// servers/inc/CoreNetwork/tcp.h for the public API and servers/CoreNetwork/inc/
// tcp.h for the wire layout. The stack keeps all state in bounded static
// tables (no dynamic connection allocation); per-connection send/receive/reorder
// buffers are heap-allocated and bounded.

#define TCP_MAX_CONNS 16
#define TCP_MAX_LISTENERS 8
#define TCP_MAX_OOO 16
#define TCP_MAX_OOO_BYTES TCP_RCV_WND
#define TCP_MAX_EVENTS 32
#define TCP_SND_BUF_MAX (65536)

#define TCP_RTO_INIT_NS (500000000ull)   // 500 ms
#define TCP_RTO_MAX_NS (8000000000ull)   // 8 s
#define TCP_MSL_NS (2000000000ull)       // 2 s; TIME-WAIT = 2*MSL
#define TCP_FALLBACK_TICK_NS (100000000ull)
#define TCP_MAX_RETRIES 8                // bounded retransmission attempts

enum {
    TCP_STATE_CLOSED = 0,
    TCP_STATE_LISTEN,
    TCP_STATE_SYN_SENT,
    TCP_STATE_SYN_RCVD,
    TCP_STATE_ESTABLISHED,
    TCP_STATE_CLOSE_WAIT,
    TCP_STATE_FIN_WAIT_1,
    TCP_STATE_FIN_WAIT_2,
    TCP_STATE_CLOSING,
    TCP_STATE_LAST_ACK,
    TCP_STATE_TIME_WAIT,
};

typedef struct {
    uint32_t seq;
    bool fin;
    uint8_t *data;
    int len;
} tcp_ooo_seg_t;

struct tcp_conn {
    bool used;
    bool is_listener;
    uint32_t gen;
    int state;
    interface_def_t *iface;
    tcp_event_fn cb;
    void *ctx;

    uint16_t lport;  // host byte order
    uint16_t rport;  // host byte order
    uint32_t rip;    // network byte order

    // Send side: sndq holds unacknowledged + unsent data from `dbase` onward.
    uint32_t iss;
    uint32_t snd_una;
    uint32_t snd_nxt;
    uint32_t snd_wnd;
    uint32_t dbase;
    uint8_t *sndq;
    int sndq_len;
    int sndq_cap;

    // Receive side: rxbuf holds in-order bytes not yet drained by tcp_recv.
    uint32_t rcv_nxt;
    uint8_t *rxbuf;
    int rxbuf_len;
    int rxbuf_cap;
    tcp_ooo_seg_t ooo[TCP_MAX_OOO];
    int ooo_count;
    int ooo_bytes;

    bool fin_queued;
    bool fin_sent;
    bool has_fin_seq;
    uint32_t fin_seq;

    uint64_t rto;
    uint64_t rtx_deadline;
    uint64_t tw_deadline;
    int rtx_attempts;

    bool closed_notified;
    bool error_notified;
    bool reap_pending;
    int ev_refs;  // queued/dispatching event references protecting this slot
};

typedef struct {
    tcp_conn_t *conn;
    uint32_t gen;
    int event;
} tcp_event_item_t;

typedef struct {
    tcp_event_item_t items[TCP_MAX_EVENTS];
    int count;
} tcp_evlist_t;

static tcp_conn_t tcp_conns[TCP_MAX_CONNS];
static tcp_conn_t tcp_listeners[TCP_MAX_LISTENERS];
static int tcp_lock = 0;
static uint32_t tcp_gen_counter = 1;
static uint32_t tcp_iss_counter = 1;
static uint16_t tcp_ephemeral_next = 49152;

// Test hooks.
static tcp_test_tx_fn tcp_tx_hook = NULL;
static void *tcp_tx_hook_ctx = NULL;
static bool tcp_clock_override = false;
static uint64_t tcp_clock_override_ns = 0;
static uint64_t tcp_fallback_time_ns = 0;

// --- sequence arithmetic (mod 2^32, wraparound-correct) ---------------------

static inline uint32_t seq_add(uint32_t a, uint32_t b) { return a + b; }
static inline uint32_t seq_sub(uint32_t a, uint32_t b) { return a - b; }

static inline bool seq_lt(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) < 0;
}

static inline bool seq_le(uint32_t a, uint32_t b) {
    return a == b || seq_lt(a, b);
}

// Public handles are opaque tokens encoding (generation, listener flag, slot)
// rather than raw pointers into the static tables. This prevents a stale
// tcp_conn_t* retained after close/reclaim from aliasing a new connection that
// reused the same slot. Tokens are never dereferenced; internal code resolves
// them under tcp_lock and checks the slot generation.
static tcp_conn_t *tcp_make_handle(int slot, bool is_listener, uint32_t gen) {
    uintptr_t v = ((uintptr_t)gen << 16) |
                  ((uintptr_t)(is_listener ? 1u : 0u) << 15) |
                  (uintptr_t)(slot & 0xFF);
    return (tcp_conn_t *)v;
}

static bool tcp_decode_handle(tcp_conn_t *handle, int *slot_out,
                              bool *is_listener_out, uint32_t *gen_out) {
    uintptr_t v = (uintptr_t)handle;
    if (v == 0)
        return false;
    int slot = (int)(v & 0xFFu);
    bool is_listener = ((v >> 15) & 1u) != 0;
    uint32_t gen = (uint32_t)(v >> 16);
    if (slot >= (is_listener ? TCP_MAX_LISTENERS : TCP_MAX_CONNS))
        return false;
    if (slot_out != NULL)
        *slot_out = slot;
    if (is_listener_out != NULL)
        *is_listener_out = is_listener;
    if (gen_out != NULL)
        *gen_out = gen;
    return true;
}

// --- clock -------------------------------------------------------------------

static uint64_t tcp_now_ns(void) {
    if (tcp_clock_override)
        return tcp_clock_override_ns;
    uint64_t t = timer_timestamp_ns();
    if (t == TIMER_NO_COUNTER)
        return tcp_fallback_time_ns;
    return t;
}

void tcp_test_set_time_ns(uint64_t ns) {
    local_spinlock_lock(&tcp_lock);
    tcp_clock_override = true;
    tcp_clock_override_ns = ns;
    local_spinlock_unlock(&tcp_lock);
}

void tcp_test_clear_time(void) {
    local_spinlock_lock(&tcp_lock);
    tcp_clock_override = false;
    tcp_clock_override_ns = 0;
    local_spinlock_unlock(&tcp_lock);
}

void tcp_test_set_tx_hook(tcp_test_tx_fn fn, void *ctx) {
    local_spinlock_lock(&tcp_lock);
    tcp_tx_hook = fn;
    tcp_tx_hook_ctx = ctx;
    local_spinlock_unlock(&tcp_lock);
}

// --- small bounded buffers ---------------------------------------------------

static bool buf_append(uint8_t **buf, int *len, int *cap, const uint8_t *data,
                       int n, int max_cap) {
    if (n <= 0)
        return true;
    if (*len > max_cap - n)
        return false;
    int need = *len + n;
    if (need > *cap) {
        int ncap = (*cap > 0) ? *cap : 256;
        while (ncap < need) {
            if (ncap > max_cap / 2) {
                ncap = max_cap;
                break;
            }
            ncap *= 2;
        }
        if (ncap > max_cap)
            ncap = max_cap;
        if (ncap < need)
            return false;
        uint8_t *nb = (uint8_t *)realloc(*buf, (size_t)ncap);
        if (nb == NULL)
            return false;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, data, (size_t)n);
    *len = need;
    return true;
}

static void buf_consume(uint8_t *buf, int *len, int n) {
    if (n <= 0 || n > *len)
        return;
    if (n < *len)
        memmove(buf, buf + n, (size_t)(*len - n));
    *len -= n;
}

// --- checksums ---------------------------------------------------------------

static uint32_t tcp_pseudo_acc(uint32_t src_ip_be, uint32_t dst_ip_be,
                               int seg_len) {
    uint8_t ph[12];
    memcpy(ph + 0, &src_ip_be, 4);
    memcpy(ph + 4, &dst_ip_be, 4);
    ph[8] = 0;
    ph[9] = IP_PROTOCOL_TCP;
    uint16_t len_be = TO_BE_FRM_LE_16((uint16_t)seg_len);
    memcpy(ph + 10, &len_be, 2);
    return net_csum_acc(0, ph, (int)sizeof(ph));
}

uint16_t tcp_ipv4_checksum(uint32_t src_ip_be, uint32_t dst_ip_be,
                           const void *segment, int seg_len) {
    if (seg_len < 0)
        return 0;
    uint32_t sum = tcp_pseudo_acc(src_ip_be, dst_ip_be, seg_len);
    sum = net_csum_acc(sum, segment, seg_len);
    return net_csum_fold(sum);
}

static bool tcp_ipv4_csum_valid(uint32_t src_ip_be, uint32_t dst_ip_be,
                                const void *segment, int seg_len) {
    uint32_t sum = tcp_pseudo_acc(src_ip_be, dst_ip_be, seg_len);
    sum = net_csum_acc(sum, segment, seg_len);
    return net_csum_fold(sum) == 0;
}

// --- connection/listener lookup ---------------------------------------------

static tcp_conn_t *tcp_conn_find_locked(interface_def_t *iface, uint16_t lport,
                                        uint32_t rip, uint16_t rport) {
    for (int i = 0; i < TCP_MAX_CONNS; i++) {
        tcp_conn_t *c = &tcp_conns[i];
        if (!c->used || c->is_listener || c->reap_pending)
            continue;
        if (c->iface == iface && c->lport == lport && c->rip == rip &&
            c->rport == rport)
            return c;
    }
    return NULL;
}

static tcp_conn_t *tcp_listener_find_locked(interface_def_t *iface,
                                            uint16_t port) {
    for (int i = 0; i < TCP_MAX_LISTENERS; i++) {
        tcp_conn_t *l = &tcp_listeners[i];
        if (l->used && l->is_listener && l->iface == iface && l->lport == port)
            return l;
    }
    return NULL;
}

static uint32_t tcp_next_gen_locked(void) {
    uint32_t g = tcp_gen_counter + 1;
    if (g == 0)
        g = 1;  // generation 0 would encode slot 0 as a NULL handle
    tcp_gen_counter = g;
    return g;
}

static tcp_conn_t *tcp_alloc_conn_locked(void) {
    for (int i = 0; i < TCP_MAX_CONNS; i++) {
        tcp_conn_t *c = &tcp_conns[i];
        if (!c->used) {
            memset(c, 0, sizeof(*c));
            c->used = true;
            c->gen = tcp_next_gen_locked();
            return c;
        }
    }
    return NULL;
}

static tcp_conn_t *tcp_conn_from_handle_locked(tcp_conn_t *handle) {
    int slot = 0;
    bool is_listener = false;
    uint32_t gen = 0;
    if (!tcp_decode_handle(handle, &slot, &is_listener, &gen) || is_listener)
        return NULL;
    tcp_conn_t *c = &tcp_conns[slot];
    if (!c->used || c->is_listener || c->gen != gen)
        return NULL;
    return c;
}

static tcp_conn_t *tcp_listener_from_handle_locked(tcp_conn_t *handle) {
    int slot = 0;
    bool is_listener = false;
    uint32_t gen = 0;
    if (!tcp_decode_handle(handle, &slot, &is_listener, &gen) || !is_listener)
        return NULL;
    tcp_conn_t *l = &tcp_listeners[slot];
    if (!l->used || !l->is_listener || l->gen != gen)
        return NULL;
    return l;
}

static void tcp_ooo_clear(tcp_conn_t *c) {
    for (int i = 0; i < c->ooo_count; i++) {
        if (c->ooo[i].data != NULL)
            free(c->ooo[i].data);
        c->ooo[i].data = NULL;
        c->ooo[i].len = 0;
    }
    c->ooo_count = 0;
    c->ooo_bytes = 0;
}

static void tcp_free_conn_buffers(tcp_conn_t *c) {
    if (c->sndq != NULL) {
        free(c->sndq);
        c->sndq = NULL;
    }
    c->sndq_len = 0;
    c->sndq_cap = 0;
    if (c->rxbuf != NULL) {
        free(c->rxbuf);
        c->rxbuf = NULL;
    }
    c->rxbuf_len = 0;
    c->rxbuf_cap = 0;
    tcp_ooo_clear(c);
}

static void tcp_reclaim_locked(void) {
    for (int i = 0; i < TCP_MAX_CONNS; i++) {
        tcp_conn_t *c = &tcp_conns[i];
        if (c->used && c->reap_pending && c->ev_refs == 0) {
            tcp_free_conn_buffers(c);
            memset(c, 0, sizeof(*c));
        }
    }
}

// --- events ------------------------------------------------------------------

static void tcp_ev_push(tcp_evlist_t *evs, tcp_conn_t *c, int event) {
    if (evs == NULL)
        return;
    if (event == TCP_EVENT_DATA) {
        // Coalesce consecutive DATA notifications for the same connection; the
        // bytes remain queued in rxbuf for tcp_recv().
        for (int i = evs->count - 1; i >= 0; i--) {
            if (evs->items[i].conn == c) {
                if (evs->items[i].event == TCP_EVENT_DATA)
                    return;
                break;
            }
        }
    } else if (event == TCP_EVENT_CLOSED) {
        if (c->closed_notified)
            return;
    } else if (event == TCP_EVENT_ERROR) {
        if (c->error_notified)
            return;
    }
    if (evs->count >= TCP_MAX_EVENTS)
        return;
    if (event == TCP_EVENT_CLOSED)
        c->closed_notified = true;
    else if (event == TCP_EVENT_ERROR)
        c->error_notified = true;
    tcp_event_item_t *it = &evs->items[evs->count++];
    it->conn = c;
    it->gen = c->gen;
    it->event = event;
    c->ev_refs++;
}

static void tcp_dispatch_events(tcp_evlist_t *evs) {
    if (evs == NULL || evs->count == 0)
        return;
    for (int i = 0; i < evs->count; i++) {
        tcp_conn_t *c = evs->items[i].conn;
        tcp_event_fn cb = NULL;
        void *ctx = NULL;
        bool valid = false;

        local_spinlock_lock(&tcp_lock);
        if (c->used && c->gen == evs->items[i].gen) {
            cb = c->cb;
            ctx = c->ctx;
            valid = true;
        }
        local_spinlock_unlock(&tcp_lock);

        if (valid && cb != NULL) {
            int slot = (int)(c - tcp_conns);
            cb(ctx, tcp_make_handle(slot, false, evs->items[i].gen),
               evs->items[i].event);
        }

        // Release the queued-event reference only after the callback returns
        // (or the item is skipped); reclaim then becomes safe.
        local_spinlock_lock(&tcp_lock);
        if (c->ev_refs > 0)
            c->ev_refs--;
        local_spinlock_unlock(&tcp_lock);
    }
}

static void tcp_post_process(tcp_evlist_t *evs) {
    tcp_dispatch_events(evs);
    local_spinlock_lock(&tcp_lock);
    tcp_reclaim_locked();
    local_spinlock_unlock(&tcp_lock);
}

// --- transmit path -----------------------------------------------------------

static uint16_t tcp_rcv_wnd(tcp_conn_t *c) {
    int avail = TCP_RCV_WND - c->rxbuf_len;
    if (avail < 0)
        avail = 0;
    if (avail > 65535)
        avail = 65535;
    return (uint16_t)avail;
}

static int tcp_build_segment(uint8_t *out, int out_cap, uint32_t src_ip_be,
                             uint32_t dst_ip_be, uint16_t sport, uint16_t dport,
                             uint32_t seq, uint32_t ack, uint8_t flags,
                             uint16_t window, const uint8_t *payload, int plen,
                             bool with_mss) {
    int hl = with_mss ? 24 : TCP_HEADER_LEN;
    if (plen < 0 || out_cap < hl || out_cap - hl < plen)
        return -1;

    memset(out, 0, (size_t)hl);
    tcp_hdr_t *h = (tcp_hdr_t *)out;
    h->src_port = TO_BE_FRM_LE_16(sport);
    h->dst_port = TO_BE_FRM_LE_16(dport);
    h->seq = TO_BE_FRM_LE_32(seq);
    h->ack = TO_BE_FRM_LE_32(ack);
    h->data_off = (uint8_t)((hl / 4) << 4);
    h->flags = flags;
    h->window = TO_BE_FRM_LE_16(window);
    h->csum = 0;
    h->urgent = 0;

    if (with_mss) {
        out[20] = 2;  // kind: MSS
        out[21] = 4;  // length
        uint16_t mss = TO_BE_FRM_LE_16((uint16_t)TCP_MSS);
        memcpy(out + 22, &mss, 2);
    }
    if (plen > 0 && payload != NULL)
        memcpy(out + hl, payload, (size_t)plen);

    h->csum = tcp_ipv4_checksum(src_ip_be, dst_ip_be, out, hl + plen);
    return hl + plen;
}

static void tcp_send_raw_locked(interface_def_t *iface, uint32_t dst_ip_be,
                                uint32_t src_ip_be, uint16_t sport,
                                uint16_t dport, uint32_t seq, uint32_t ack,
                                uint8_t flags, uint16_t window,
                                const uint8_t *payload, int plen,
                                bool with_mss) {
    uint8_t seg[TCP_HEADER_LEN + 4 + TCP_MSS];
    int slen = tcp_build_segment(seg, (int)sizeof(seg), src_ip_be, dst_ip_be,
                                 sport, dport, seq, ack, flags, window, payload,
                                 plen, with_mss);
    if (slen <= 0)
        return;
    if (tcp_tx_hook != NULL) {
        tcp_tx_hook(tcp_tx_hook_ctx, iface, src_ip_be, dst_ip_be, seg, slen);
    } else {
        ipv4_tx_arp(iface, dst_ip_be, IP_PROTOCOL_TCP, seg, slen);
    }
}

static void tcp_xmit(tcp_conn_t *c, uint32_t seq, uint32_t ack, uint8_t flags,
                     const uint8_t *payload, int plen, bool with_mss) {
    uint32_t src_ip_be = c->iface->ip;
    tcp_send_raw_locked(c->iface, c->rip, src_ip_be, c->lport, c->rport, seq,
                        ack, flags, tcp_rcv_wnd(c), payload, plen, with_mss);
}

// Send a RST for a segment that has no matching connection/listener, following
// RFC 793: if the offending segment carried ACK, reply RST with seq=their ack;
// otherwise reply RST+ACK with seq=0, ack=their seq + segment span.
static void tcp_send_rst_locked(interface_def_t *iface, uint32_t dst_ip_be,
                                uint16_t sport, uint16_t dport, uint32_t in_seq,
                                uint32_t in_ack, int in_paylen, bool synf,
                                bool finf, bool ackf) {
    uint32_t src_ip_be = iface->ip;
    if (ackf) {
        tcp_send_raw_locked(iface, dst_ip_be, src_ip_be, sport, dport, in_ack, 0,
                            TCP_FLAG_RST, 0, NULL, 0, false);
    } else {
        uint32_t span = (uint32_t)in_paylen + (synf ? 1u : 0u) +
                        (finf ? 1u : 0u);
        uint32_t rst_ack = seq_add(in_seq, span);
        tcp_send_raw_locked(iface, dst_ip_be, src_ip_be, sport, dport, 0, rst_ack,
                            TCP_FLAG_RST | TCP_FLAG_ACK, 0, NULL, 0, false);
    }
}

// --- retransmission timer ----------------------------------------------------

static void tcp_arm(tcp_conn_t *c, uint64_t now) {
    if (c->snd_una == c->snd_nxt) {
        c->rtx_deadline = 0;
    } else if (c->rtx_deadline == 0) {
        c->rtx_deadline = now + c->rto;
    }
}

static void tcp_rearm(tcp_conn_t *c, uint64_t now) {
    c->rtx_deadline = 0;
    tcp_arm(c, now);
}

// --- outbound data / FIN -----------------------------------------------------

static void tcp_output(tcp_conn_t *c, uint64_t now) {
    uint32_t dbase = c->dbase;
    uint32_t data_end = seq_add(dbase, (uint32_t)c->sndq_len);
    uint32_t win = c->snd_wnd;
    if (win == 0)
        win = 1;  // allow a one-byte zero-window probe
    uint32_t win_end = seq_add(c->snd_una, win);
    uint32_t limit = seq_lt(win_end, data_end) ? win_end : data_end;

    while (seq_lt(c->snd_nxt, limit)) {
        uint32_t avail = seq_sub(limit, c->snd_nxt);
        int n = (avail > (uint32_t)TCP_MSS) ? TCP_MSS : (int)avail;
        uint32_t off = seq_sub(c->snd_nxt, dbase);
        if (off > (uint32_t)c->sndq_len ||
            (uint32_t)n > (uint32_t)c->sndq_len - off)
            break;
        tcp_xmit(c, c->snd_nxt, c->rcv_nxt, TCP_FLAG_PSH | TCP_FLAG_ACK,
                 c->sndq + off, n, false);
        c->snd_nxt = seq_add(c->snd_nxt, (uint32_t)n);
    }

    if (c->fin_queued && !c->fin_sent && c->snd_nxt == data_end &&
        seq_lt(c->snd_nxt, win_end)) {
        c->fin_seq = c->snd_nxt;
        c->has_fin_seq = true;
        tcp_xmit(c, c->fin_seq, c->rcv_nxt, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0,
                 false);
        c->snd_nxt = seq_add(c->snd_nxt, 1);
        c->fin_sent = true;
    }
    tcp_arm(c, now);
}

// --- ACK processing ----------------------------------------------------------

static bool tcp_process_ack(tcp_conn_t *c, uint32_t ack, uint16_t window,
                            uint64_t now) {
    if (seq_lt(c->snd_una, ack) && seq_le(ack, c->snd_nxt)) {
        c->snd_wnd = window;
        bool fin_acked = c->has_fin_seq && seq_lt(c->fin_seq, ack);
        c->snd_una = ack;
        c->rtx_attempts = 0;
        c->rto = TCP_RTO_INIT_NS;
        uint32_t trim = seq_sub(ack, c->dbase);
        if (trim > 0) {
            // A combined data+FIN ACK advances past the FIN sequence too; clamp
            // the buffer consumption to the queued data length.
            int consume = (trim > (uint32_t)c->sndq_len) ? c->sndq_len
                                                         : (int)trim;
            if (consume > 0)
                buf_consume(c->sndq, &c->sndq_len, consume);
            c->dbase = ack;
        }
        tcp_rearm(c, now);
        return fin_acked;
    }
    // A pure window update is only trusted from an acceptable segment with an
    // ACK equal to snd_una.
    if (ack == c->snd_una)
        c->snd_wnd = window;
    return false;
}

// --- receive: out-of-order reassembly + in-order delivery --------------------

static void tcp_ooo_remove_at(tcp_conn_t *c, int idx) {
    if (idx < 0 || idx >= c->ooo_count)
        return;
    if (c->ooo[idx].data != NULL)
        free(c->ooo[idx].data);
    if (c->ooo_bytes >= c->ooo[idx].len)
        c->ooo_bytes -= c->ooo[idx].len;
    else
        c->ooo_bytes = 0;
    for (int i = idx; i < c->ooo_count - 1; i++)
        c->ooo[i] = c->ooo[i + 1];
    c->ooo_count--;
    c->ooo[c->ooo_count].data = NULL;
    c->ooo[c->ooo_count].len = 0;
    c->ooo[c->ooo_count].seq = 0;
    c->ooo[c->ooo_count].fin = false;
}

// Insert an out-of-order segment, merging/deduplicating any overlapping or
// adjacent entries. Bounded by both entry count and byte count; when full the
// highest-sequence entries are evicted (in-order data is delivered elsewhere
// and never needs an OOO slot).
static void tcp_ooo_insert(tcp_conn_t *c, uint32_t seq, bool fin,
                           const uint8_t *payload, int len) {
    if (len <= 0 && !fin)
        return;
    if (seq_lt(seq, c->rcv_nxt)) {
        uint32_t skip = seq_sub(c->rcv_nxt, seq);
        if (skip >= (uint32_t)len) {
            if (skip == (uint32_t)len && fin) {
                seq = c->rcv_nxt;
                len = 0;
            } else {
                return;
            }
        } else {
            payload += skip;
            len -= (int)skip;
            seq = c->rcv_nxt;
        }
    }
    if (len <= 0 && !fin)
        return;

    uint32_t new_data_end = seq_add(seq, (uint32_t)len);
    int first = -1;
    int last = -1;
    for (int i = 0; i < c->ooo_count; i++) {
        tcp_ooo_seg_t *e = &c->ooo[i];
        uint32_t e_data_end = seq_add(e->seq, (uint32_t)e->len);
        if (seq_le(e->seq, new_data_end) && seq_le(seq, e_data_end)) {
            if (first < 0)
                first = i;
            last = i;
        }
    }

    uint32_t c_start = seq;
    uint32_t c_data_end = new_data_end;
    uint32_t fin_pos = new_data_end;
    bool have_fin = fin;
    int merged = 0;
    if (first >= 0) {
        for (int i = first; i <= last; i++) {
            tcp_ooo_seg_t *e = &c->ooo[i];
            if (seq_lt(e->seq, c_start))
                c_start = e->seq;
            uint32_t ede = seq_add(e->seq, (uint32_t)e->len);
            if (seq_lt(c_data_end, ede))
                c_data_end = ede;
            if (e->fin) {
                if (!have_fin || seq_lt(fin_pos, ede)) {
                    fin_pos = ede;
                    have_fin = true;
                }
            }
            merged++;
        }
    }
    bool combined_fin = have_fin && fin_pos == c_data_end;
    uint32_t c_len32 = seq_sub(c_data_end, c_start);
    if (c_len32 > (uint32_t)TCP_MAX_OOO_BYTES)
        return;
    int c_len = (int)c_len32;

    uint8_t *buf = NULL;
    if (c_len > 0) {
        buf = (uint8_t *)malloc((size_t)c_len);
        if (buf == NULL)
            return;
        memset(buf, 0, (size_t)c_len);
    }
    if (len > 0 && payload != NULL) {
        size_t off = (size_t)seq_sub(seq, c_start);
        if (off + (size_t)len <= (size_t)c_len)
            memcpy(buf + off, payload, (size_t)len);
    }
    if (first >= 0) {
        for (int i = first; i <= last; i++) {
            tcp_ooo_seg_t *e = &c->ooo[i];
            if (e->len > 0 && e->data != NULL) {
                size_t off = (size_t)seq_sub(e->seq, c_start);
                if (off + (size_t)e->len <= (size_t)c_len)
                    memcpy(buf + off, e->data, (size_t)e->len);
            }
        }
        for (int i = 0; i < merged; i++)
            tcp_ooo_remove_at(c, first);
    }

    while (c->ooo_count >= TCP_MAX_OOO)
        tcp_ooo_remove_at(c, c->ooo_count - 1);
    while (c->ooo_count > 0 &&
           c->ooo_bytes + c_len > TCP_MAX_OOO_BYTES)
        tcp_ooo_remove_at(c, c->ooo_count - 1);
    if (c->ooo_bytes + c_len > TCP_MAX_OOO_BYTES) {
        free(buf);
        return;
    }

    int pos = 0;
    while (pos < c->ooo_count && seq_lt(c->ooo[pos].seq, c_start))
        pos++;
    for (int i = c->ooo_count; i > pos; i--)
        c->ooo[i] = c->ooo[i - 1];
    c->ooo[pos].seq = c_start;
    c->ooo[pos].fin = combined_fin;
    c->ooo[pos].data = buf;
    c->ooo[pos].len = c_len;
    c->ooo_count++;
    c->ooo_bytes += c_len;
}

// Deliver contiguous data from the reorder queue into rxbuf. Returns true if an
// in-order FIN was consumed; *got_data is set if any bytes were queued.
static bool tcp_ooo_deliver(tcp_conn_t *c, bool *got_data) {
    *got_data = false;
    while (c->ooo_count > 0) {
        tcp_ooo_seg_t *h = &c->ooo[0];
        uint32_t end = seq_add(h->seq, (uint32_t)(h->len + (h->fin ? 1 : 0)));
        if (seq_le(end, c->rcv_nxt)) {
            tcp_ooo_remove_at(c, 0);
            continue;
        }
        if (seq_lt(c->rcv_nxt, h->seq))
            break;  // gap: wait for the missing bytes

        uint32_t skip32 = seq_sub(c->rcv_nxt, h->seq);
        int skip = (skip32 > (uint32_t)h->len) ? h->len : (int)skip32;
        if (skip < h->len) {
            int remaining = h->len - skip;
            int avail = TCP_RCV_WND - c->rxbuf_len;
            if (avail <= 0)
                break;
            int take = (remaining > avail) ? avail : remaining;
            if (!buf_append(&c->rxbuf, &c->rxbuf_len, &c->rxbuf_cap,
                            h->data + skip, take, TCP_RCV_WND))
                break;
            c->rcv_nxt = seq_add(c->rcv_nxt, (uint32_t)take);
            *got_data = true;
            if (take < remaining) {
                int old_len = h->len;
                int new_len = remaining - take;
                memmove(h->data, h->data + skip + take, (size_t)new_len);
                h->seq = c->rcv_nxt;
                h->len = new_len;
                if (c->ooo_bytes >= old_len - new_len)
                    c->ooo_bytes -= old_len - new_len;
                else
                    c->ooo_bytes = 0;
                break;
            }
        }
        bool fin = h->fin;
        tcp_ooo_remove_at(c, 0);
        if (fin) {
            c->rcv_nxt = seq_add(c->rcv_nxt, 1);
            return true;
        }
    }
    return false;
}

static bool tcp_seq_in_rcv_window(tcp_conn_t *c, uint32_t seq) {
    uint16_t win = tcp_rcv_wnd(c);
    if (win == 0)
        return seq == c->rcv_nxt;
    uint32_t win_end = seq_add(c->rcv_nxt, (uint32_t)win);
    return seq_le(c->rcv_nxt, seq) && seq_lt(seq, win_end);
}

// Segment acceptability for data-bearing segments (including FIN). Left-edge
// overlap is allowed so retransmissions that start before rcv_nxt still make
// progress; pure ACK segments use tcp_seq_in_rcv_window() instead.
static bool tcp_seq_acceptable(tcp_conn_t *c, uint32_t seq, int paylen,
                               bool fin) {
    uint32_t len = (uint32_t)(paylen > 0 ? paylen : 0) + (fin ? 1u : 0u);
    if (len == 0)
        return tcp_seq_in_rcv_window(c, seq);
    uint16_t win = tcp_rcv_wnd(c);
    if (win == 0)
        return fin && paylen <= 0 && seq == c->rcv_nxt;
    uint32_t win_end = seq_add(c->rcv_nxt, (uint32_t)win);
    uint32_t seg_end = seq_add(seq, len);
    return seq_lt(seq, win_end) && seq_lt(c->rcv_nxt, seg_end);
}

static bool tcp_accept_segment(tcp_conn_t *c, uint32_t seq, bool fin,
                               const uint8_t *payload, int paylen,
                               tcp_evlist_t *evs) {
    bool got_data = false;
    bool finned = false;
    uint32_t data_seq = seq;
    int data_len = (paylen > 0) ? paylen : 0;
    const uint8_t *data_ptr = payload;
    bool seg_fin = fin;

    // Trim bytes left of rcv_nxt; keep FIN if it sits exactly at rcv_nxt.
    if (seq_lt(data_seq, c->rcv_nxt)) {
        uint32_t end = seq_add(data_seq, (uint32_t)data_len);
        if (seq_lt(end, c->rcv_nxt)) {
            data_len = 0;
            data_seq = c->rcv_nxt;
            if (!(seg_fin && end == c->rcv_nxt))
                seg_fin = false;
        } else if (end == c->rcv_nxt) {
            data_len = 0;
            data_seq = c->rcv_nxt;
        } else {
            uint32_t skip = seq_sub(c->rcv_nxt, data_seq);
            data_ptr += skip;
            data_len -= (int)skip;
            data_seq = c->rcv_nxt;
        }
    }

    // Clip the right edge to the advertised receive window.
    uint16_t win = tcp_rcv_wnd(c);
    uint32_t win_end = seq_add(c->rcv_nxt, (uint32_t)win);
    if (data_len > 0) {
        if (win == 0 || !seq_lt(data_seq, win_end)) {
            data_len = 0;
            seg_fin = false;
        } else {
            uint32_t max_span = seq_sub(win_end, data_seq);
            if ((uint32_t)data_len > max_span) {
                data_len = (int)max_span;
                seg_fin = false;
            }
        }
    }
    if (seg_fin && data_seq != c->rcv_nxt) {
        uint32_t fin_seq = seq_add(data_seq, (uint32_t)data_len);
        if (win == 0 || !seq_lt(fin_seq, win_end))
            seg_fin = false;
    }

    if (data_seq == c->rcv_nxt) {
        bool data_ok = true;
        if (data_len > 0) {
            if (buf_append(&c->rxbuf, &c->rxbuf_len, &c->rxbuf_cap,
                           data_ptr, data_len, TCP_RCV_WND)) {
                c->rcv_nxt = seq_add(c->rcv_nxt, (uint32_t)data_len);
                got_data = true;
            } else {
                data_ok = false;
            }
        }
        if (seg_fin && data_ok) {
            c->rcv_nxt = seq_add(c->rcv_nxt, 1);
            finned = true;
            tcp_ooo_clear(c);
        } else {
            bool dgot = false;
            finned = tcp_ooo_deliver(c, &dgot);
            if (dgot)
                got_data = true;
            if (finned)
                tcp_ooo_clear(c);
        }
    } else if (data_len > 0 || seg_fin) {
        tcp_ooo_insert(c, data_seq, seg_fin, data_ptr, data_len);
        bool dgot = false;
        finned = tcp_ooo_deliver(c, &dgot);
        if (dgot)
            got_data = true;
        if (finned)
            tcp_ooo_clear(c);
    } else {
        bool dgot = false;
        finned = tcp_ooo_deliver(c, &dgot);
        if (dgot)
            got_data = true;
        if (finned)
            tcp_ooo_clear(c);
    }

    // Cumulative ACK of everything received so far.
    tcp_xmit(c, c->snd_nxt, c->rcv_nxt, TCP_FLAG_ACK, NULL, 0, false);
    if (got_data)
        tcp_ev_push(evs, c, TCP_EVENT_DATA);
    return finned;
}

// --- state transitions -------------------------------------------------------

static void tcp_advance_after_ack(tcp_conn_t *c, bool fin_acked, uint64_t now) {
    if (!fin_acked)
        return;
    switch (c->state) {
        case TCP_STATE_FIN_WAIT_1:
            c->state = TCP_STATE_FIN_WAIT_2;
            c->tw_deadline = now + 2 * TCP_MSL_NS;
            break;
        case TCP_STATE_CLOSING:
            c->state = TCP_STATE_TIME_WAIT;
            c->tw_deadline = now + 2 * TCP_MSL_NS;
            break;
        case TCP_STATE_LAST_ACK:
            c->state = TCP_STATE_CLOSED;
            c->rtx_deadline = 0;
            c->reap_pending = true;
            break;
        default:
            break;
    }
}

static void tcp_on_peer_fin(tcp_conn_t *c, uint64_t now, tcp_evlist_t *evs) {
    switch (c->state) {
        case TCP_STATE_ESTABLISHED:
            c->state = TCP_STATE_CLOSE_WAIT;
            tcp_ev_push(evs, c, TCP_EVENT_CLOSED);
            break;
        case TCP_STATE_FIN_WAIT_1:
            c->state = TCP_STATE_CLOSING;
            tcp_ev_push(evs, c, TCP_EVENT_CLOSED);
            break;
        case TCP_STATE_FIN_WAIT_2:
            c->state = TCP_STATE_TIME_WAIT;
            c->tw_deadline = now + 2 * TCP_MSL_NS;
            tcp_ev_push(evs, c, TCP_EVENT_CLOSED);
            break;
        default:
            break;
    }
}

static void tcp_maybe_reap(tcp_conn_t *c) {
    if (c->state == TCP_STATE_CLOSED) {
        c->reap_pending = true;
        c->rtx_deadline = 0;
    }
}

static void tcp_abort_locked(tcp_conn_t *c, tcp_evlist_t *evs) {
    if (c->state != TCP_STATE_CLOSED && c->state != TCP_STATE_TIME_WAIT)
        tcp_ev_push(evs, c, TCP_EVENT_ERROR);
    c->state = TCP_STATE_CLOSED;
    c->rtx_deadline = 0;
    c->tw_deadline = 0;
    c->fin_queued = false;
    c->reap_pending = true;
}

// Retire a connection slot that is being replaced by a fresh passive open on
// the same 4-tuple (e.g. a reconnect from a TIME_WAIT/CLOSE_WAIT state).
static void tcp_recycle_locked(tcp_conn_t *c) {
    if (c->ev_refs == 0) {
        tcp_free_conn_buffers(c);
        memset(c, 0, sizeof(*c));
    } else {
        c->state = TCP_STATE_CLOSED;
        c->rtx_deadline = 0;
        c->tw_deadline = 0;
        c->fin_queued = false;
        c->reap_pending = true;
    }
}

// --- connection creation -----------------------------------------------------

static uint32_t tcp_gen_iss_locked(void) {
    uint32_t t = (uint32_t)tcp_now_ns();
    uint32_t mixed = tcp_iss_counter++ * 2654435761u;
    return t ^ mixed;
}

static uint16_t tcp_alloc_port_locked(interface_def_t *iface) {
    for (int tries = 0; tries < 16000; tries++) {
        uint16_t p = tcp_ephemeral_next;
        if (tcp_ephemeral_next >= 65151)
            tcp_ephemeral_next = 49152;
        else
            tcp_ephemeral_next++;

        bool in_use = false;
        for (int i = 0; i < TCP_MAX_CONNS; i++) {
            tcp_conn_t *c = &tcp_conns[i];
            if (c->used && !c->is_listener && c->iface == iface &&
                c->lport == p) {
                in_use = true;
                break;
            }
        }
        if (!in_use) {
            for (int i = 0; i < TCP_MAX_LISTENERS; i++) {
                tcp_conn_t *l = &tcp_listeners[i];
                if (l->used && l->iface == iface && l->lport == p) {
                    in_use = true;
                    break;
                }
            }
        }
        if (!in_use)
            return p;
    }
    return 0;
}

static void tcp_open_passive_locked(tcp_conn_t *l, interface_def_t *iface,
                                    uint32_t rip, uint16_t rport, uint32_t seq,
                                    uint16_t window, uint64_t now) {
    tcp_conn_t *c = tcp_alloc_conn_locked();
    if (c == NULL)
        return;

    c->is_listener = false;
    c->state = TCP_STATE_SYN_RCVD;
    c->iface = iface;
    c->cb = l->cb;
    c->ctx = l->ctx;
    c->lport = l->lport;
    c->rport = rport;
    c->rip = rip;

    uint32_t iss = tcp_gen_iss_locked();
    c->iss = iss;
    c->snd_una = iss;
    c->snd_nxt = seq_add(iss, 1);
    c->dbase = seq_add(iss, 1);
    c->snd_wnd = window;
    c->rcv_nxt = seq_add(seq, 1);
    c->rto = TCP_RTO_INIT_NS;

    tcp_xmit(c, iss, c->rcv_nxt, TCP_FLAG_SYN | TCP_FLAG_ACK, NULL, 0, true);
    tcp_arm(c, now);
}

// --- the rx state machine ----------------------------------------------------

static void tcp_handle_conn_locked(tcp_conn_t *c, bool synf, bool ackf,
                                   bool finf, bool rstf, uint32_t seq,
                                   uint32_t ack, uint16_t window,
                                   const uint8_t *payload, int paylen,
                                   uint64_t now, tcp_evlist_t *evs) {
    if (rstf) {
        // RFC 5961: in synchronized states accept only a RST whose sequence
        // exactly matches rcv_nxt; during active open require the ACK of our
        // SYN. Everything else is stale/spoofed and ignored.
        bool acceptable = false;
        if (c->state == TCP_STATE_SYN_SENT)
            acceptable = ackf && ack == c->snd_nxt;
        else
            acceptable = (seq == c->rcv_nxt);
        if (acceptable)
            tcp_abort_locked(c, evs);
        return;
    }

    if (c->state == TCP_STATE_SYN_SENT) {
        if (synf && ackf && seq_lt(c->iss, ack) &&
            seq_le(ack, c->snd_nxt)) {
            c->rcv_nxt = seq_add(seq, 1);
            c->snd_una = ack;
            c->snd_wnd = window;
            c->rtx_attempts = 0;
            c->rto = TCP_RTO_INIT_NS;
            c->state = TCP_STATE_ESTABLISHED;
            tcp_rearm(c, now);
            tcp_xmit(c, c->snd_nxt, c->rcv_nxt, TCP_FLAG_ACK, NULL, 0, false);
            tcp_ev_push(evs, c, TCP_EVENT_CONNECTED);
            if (paylen > 0 || finf) {
                bool finned = tcp_accept_segment(
                    c, seq_add(seq, 1), finf, payload, paylen, evs);
                if (finned)
                    tcp_on_peer_fin(c, now, evs);
            }
            tcp_output(c, now);
            tcp_maybe_reap(c);
        }
        return;
    }

    if (synf) {
        if (c->state == TCP_STATE_SYN_RCVD && !ackf &&
            seq == seq_sub(c->rcv_nxt, 1)) {
            // Duplicate SYN during passive open: retransmit SYN-ACK and reset
            // the retransmission deadline.
            tcp_xmit(c, c->iss, c->rcv_nxt, TCP_FLAG_SYN | TCP_FLAG_ACK, NULL, 0,
                     true);
            c->rtx_deadline = now + c->rto;
            return;
        }
        // SYN in a synchronized state: challenge ACK rather than resetting the
        // live connection.
        tcp_xmit(c, c->snd_nxt, c->rcv_nxt, TCP_FLAG_ACK, NULL, 0, false);
        return;
    }

    if (c->state == TCP_STATE_SYN_RCVD) {
        if (ackf && seq == c->rcv_nxt && seq_lt(c->snd_una, ack) &&
            seq_le(ack, c->snd_nxt)) {
            tcp_process_ack(c, ack, window, now);
            c->rtx_attempts = 0;
            c->state = TCP_STATE_ESTABLISHED;
            tcp_ev_push(evs, c, TCP_EVENT_ACCEPTED);
            if (paylen > 0 || finf) {
                bool finned =
                    tcp_accept_segment(c, seq, finf, payload, paylen, evs);
                if (finned)
                    tcp_on_peer_fin(c, now, evs);
            }
            tcp_output(c, now);
            tcp_maybe_reap(c);
        }
        return;
    }

    // ESTABLISHED and all closing states. Pure ACK segments must have their
    // sequence strictly inside the receive window; data-bearing segments may
    // overlap the left edge. Drop unacceptable segments before any ACK or state
    // processing.
    bool data_bearing = (paylen > 0 || finf);
    bool seg_ok = data_bearing
                      ? tcp_seq_acceptable(c, seq, paylen, finf)
                      : tcp_seq_in_rcv_window(c, seq);
    if (!seg_ok) {
        if (data_bearing)
            tcp_xmit(c, c->snd_nxt, c->rcv_nxt, TCP_FLAG_ACK, NULL, 0, false);
        return;
    }
    if (ackf) {
        bool fin_acked = tcp_process_ack(c, ack, window, now);
        tcp_advance_after_ack(c, fin_acked, now);
    }
    if (data_bearing && c->state != TCP_STATE_CLOSED) {
        bool finned = tcp_accept_segment(c, seq, finf, payload, paylen, evs);
        if (finned)
            tcp_on_peer_fin(c, now, evs);
    }
    tcp_output(c, now);
    tcp_maybe_reap(c);
}

// --- public API --------------------------------------------------------------

void tcp_init(void) {
    local_spinlock_lock(&tcp_lock);
    for (int i = 0; i < TCP_MAX_CONNS; i++) {
        if (tcp_conns[i].used)
            tcp_free_conn_buffers(&tcp_conns[i]);
        memset(&tcp_conns[i], 0, sizeof(tcp_conns[i]));
    }
    for (int i = 0; i < TCP_MAX_LISTENERS; i++)
        memset(&tcp_listeners[i], 0, sizeof(tcp_listeners[i]));
    // Keep tcp_gen_counter monotonic across tcp_init() so handles retained
    // from before a re-init cannot alias newly allocated connections.
    tcp_iss_counter = 1;
    tcp_ephemeral_next = 49152;
    tcp_tx_hook = NULL;
    tcp_tx_hook_ctx = NULL;
    tcp_clock_override = false;
    tcp_clock_override_ns = 0;
    tcp_fallback_time_ns = 0;
    local_spinlock_unlock(&tcp_lock);
}

tcp_conn_t *tcp_listen(interface_def_t *iface, uint16_t port,
                       tcp_event_fn cb, void *ctx) {
    if (iface == NULL || port == 0)
        return NULL;
    local_spinlock_lock(&tcp_lock);
    if (tcp_listener_find_locked(iface, port) != NULL) {
        local_spinlock_unlock(&tcp_lock);
        return NULL;
    }
    tcp_conn_t *l = NULL;
    for (int i = 0; i < TCP_MAX_LISTENERS; i++) {
        if (!tcp_listeners[i].used) {
            l = &tcp_listeners[i];
            break;
        }
    }
    if (l == NULL) {
        local_spinlock_unlock(&tcp_lock);
        return NULL;
    }
    memset(l, 0, sizeof(*l));
    l->used = true;
    l->is_listener = true;
    l->gen = tcp_next_gen_locked();
    l->state = TCP_STATE_LISTEN;
    l->iface = iface;
    l->lport = port;
    l->cb = cb;
    l->ctx = ctx;
    int slot = (int)(l - tcp_listeners);
    tcp_conn_t *handle = tcp_make_handle(slot, true, l->gen);
    local_spinlock_unlock(&tcp_lock);
    return handle;
}

tcp_conn_t *tcp_connect(interface_def_t *iface, uint32_t dst_ip_be,
                        uint16_t dst_port, tcp_event_fn cb, void *ctx) {
    if (iface == NULL || dst_port == 0)
        return NULL;
    local_spinlock_lock(&tcp_lock);
    tcp_conn_t *c = tcp_alloc_conn_locked();
    if (c == NULL) {
        local_spinlock_unlock(&tcp_lock);
        return NULL;
    }
    uint16_t lport = tcp_alloc_port_locked(iface);
    if (lport == 0) {
        memset(c, 0, sizeof(*c));
        local_spinlock_unlock(&tcp_lock);
        return NULL;
    }
    c->is_listener = false;
    c->state = TCP_STATE_SYN_SENT;
    c->iface = iface;
    c->cb = cb;
    c->ctx = ctx;
    c->lport = lport;
    c->rport = dst_port;
    c->rip = dst_ip_be;

    uint32_t iss = tcp_gen_iss_locked();
    c->iss = iss;
    c->snd_una = iss;
    c->snd_nxt = seq_add(iss, 1);
    c->dbase = seq_add(iss, 1);
    c->snd_wnd = TCP_RCV_WND;
    c->rto = TCP_RTO_INIT_NS;

    uint64_t now = tcp_now_ns();
    tcp_xmit(c, iss, 0, TCP_FLAG_SYN, NULL, 0, true);
    tcp_arm(c, now);
    int slot = (int)(c - tcp_conns);
    tcp_conn_t *handle = tcp_make_handle(slot, false, c->gen);
    local_spinlock_unlock(&tcp_lock);
    return handle;
}

int tcp_send(tcp_conn_t *conn, const void *data, int len) {
    if (conn == NULL || len < 0 || (data == NULL && len > 0))
        return -1;

    tcp_evlist_t evs;
    evs.count = 0;
    local_spinlock_lock(&tcp_lock);
    tcp_conn_t *c = tcp_conn_from_handle_locked(conn);
    if (c == NULL || c->reap_pending) {
        local_spinlock_unlock(&tcp_lock);
        return -1;
    }
    if (len == 0) {
        local_spinlock_unlock(&tcp_lock);
        return 0;
    }
    if (c->state != TCP_STATE_ESTABLISHED &&
        c->state != TCP_STATE_CLOSE_WAIT) {
        local_spinlock_unlock(&tcp_lock);
        return -1;
    }
    if (!buf_append(&c->sndq, &c->sndq_len, &c->sndq_cap,
                    (const uint8_t *)data, len, TCP_SND_BUF_MAX)) {
        local_spinlock_unlock(&tcp_lock);
        return -1;
    }
    tcp_output(c, tcp_now_ns());
    local_spinlock_unlock(&tcp_lock);
    tcp_post_process(&evs);
    return 0;
}

int tcp_recv(tcp_conn_t *conn, void *buf, int len) {
    if (conn == NULL || len < 0 || (buf == NULL && len > 0))
        return -1;

    int copied = 0;
    tcp_evlist_t evs;
    evs.count = 0;
    local_spinlock_lock(&tcp_lock);
    tcp_conn_t *c = tcp_conn_from_handle_locked(conn);
    if (c == NULL) {
        local_spinlock_unlock(&tcp_lock);
        return -1;
    }
    if (len == 0) {
        local_spinlock_unlock(&tcp_lock);
        return 0;
    }
    int n = (c->rxbuf_len < len) ? c->rxbuf_len : len;
    if (n > 0) {
        memcpy(buf, c->rxbuf, (size_t)n);
        buf_consume(c->rxbuf, &c->rxbuf_len, n);
        copied = n;
    }
    // Draining rxbuf may unblock out-of-order data (and a queued FIN).
    bool got_data = false;
    bool finned = tcp_ooo_deliver(c, &got_data);
    if (got_data)
        tcp_ev_push(&evs, c, TCP_EVENT_DATA);
    if (finned)
        tcp_on_peer_fin(c, tcp_now_ns(), &evs);
    if ((copied > 0 || got_data || finned) &&
        c->state != TCP_STATE_CLOSED) {
        // Advertise the newly opened window / cumulative progress.
        tcp_xmit(c, c->snd_nxt, c->rcv_nxt, TCP_FLAG_ACK, NULL, 0, false);
    }
    local_spinlock_unlock(&tcp_lock);
    tcp_post_process(&evs);
    return copied;
}

int tcp_close(tcp_conn_t *conn) {
    if (conn == NULL)
        return -1;

    tcp_evlist_t evs;
    evs.count = 0;
    local_spinlock_lock(&tcp_lock);

    // Listener handle?
    tcp_conn_t *l = tcp_listener_from_handle_locked(conn);
    if (l != NULL) {
        l->used = false;
        l->is_listener = false;
        local_spinlock_unlock(&tcp_lock);
        return 0;
    }

    tcp_conn_t *c = tcp_conn_from_handle_locked(conn);
    if (c == NULL) {
        local_spinlock_unlock(&tcp_lock);
        return -1;
    }
    if (c->reap_pending) {
        local_spinlock_unlock(&tcp_lock);
        return 0;
    }

    uint64_t now = tcp_now_ns();
    switch (c->state) {
        case TCP_STATE_ESTABLISHED:
            c->fin_queued = true;
            c->state = TCP_STATE_FIN_WAIT_1;
            tcp_output(c, now);
            break;
        case TCP_STATE_CLOSE_WAIT:
            c->fin_queued = true;
            c->state = TCP_STATE_LAST_ACK;
            tcp_output(c, now);
            break;
        case TCP_STATE_SYN_SENT:
        case TCP_STATE_SYN_RCVD:
            c->state = TCP_STATE_CLOSED;
            c->rtx_deadline = 0;
            c->reap_pending = true;
            break;
        default:
            break;
    }
    local_spinlock_unlock(&tcp_lock);
    tcp_post_process(&evs);
    return 0;
}

void tcp_tick(void) {
    tcp_evlist_t evs;
    evs.count = 0;

    local_spinlock_lock(&tcp_lock);
    if (!tcp_clock_override && timer_timestamp_ns() == TIMER_NO_COUNTER)
        tcp_fallback_time_ns += TCP_FALLBACK_TICK_NS;
    uint64_t now = tcp_now_ns();

    for (int i = 0; i < TCP_MAX_CONNS; i++) {
        tcp_conn_t *c = &tcp_conns[i];
        if (!c->used || c->is_listener || c->reap_pending)
            continue;
        if (c->tw_deadline != 0 && now >= c->tw_deadline) {
            c->tw_deadline = 0;
            c->rtx_deadline = 0;
            c->state = TCP_STATE_CLOSED;
            c->reap_pending = true;
            continue;
        }
        if (c->state == TCP_STATE_CLOSED) {
            c->reap_pending = true;
            continue;
        }
        if (c->state == TCP_STATE_TIME_WAIT)
            continue;
        if (c->rtx_deadline != 0 && now >= c->rtx_deadline) {
            if (++c->rtx_attempts > TCP_MAX_RETRIES) {
                tcp_abort_locked(c, &evs);
                continue;
            }
            uint64_t next_rto = c->rto * 2;
            if (next_rto > TCP_RTO_MAX_NS)
                next_rto = TCP_RTO_MAX_NS;
            c->rto = next_rto;

            if (seq_lt(c->snd_una, seq_add(c->iss, 1))) {
                if (c->state == TCP_STATE_SYN_SENT) {
                    tcp_xmit(c, c->iss, 0, TCP_FLAG_SYN, NULL, 0, true);
                } else if (c->state == TCP_STATE_SYN_RCVD) {
                    tcp_xmit(c, c->iss, c->rcv_nxt,
                             TCP_FLAG_SYN | TCP_FLAG_ACK, NULL, 0, true);
                }
            } else {
                c->snd_nxt = c->snd_una;  // Go-Back-N rewind
                if (c->has_fin_seq && seq_le(c->snd_una, c->fin_seq))
                    c->fin_sent = false;
                tcp_output(c, now);
            }
            c->rtx_deadline = now + c->rto;
        }
    }
    local_spinlock_unlock(&tcp_lock);
    tcp_post_process(&evs);
}

int tcp_ipv4_rx(interface_def_t *interface, const uint8_t *src_mac,
                ipv4_t *packet, int hdr_len, int payload_len) {
    (void)src_mac;
    if (interface == NULL || packet == NULL)
        return 0;
    if (hdr_len < (int)sizeof(ipv4_t) || hdr_len > 60)
        return 0;
    if (payload_len < TCP_HEADER_LEN)
        return 0;

    uint8_t *seg = (uint8_t *)packet + hdr_len;
    tcp_hdr_t *th = (tcp_hdr_t *)seg;
    int doff = tcp_hdr_len(th);
    if (doff < TCP_HEADER_LEN || doff > payload_len)
        return 0;
    if (!tcp_ipv4_csum_valid(packet->src_ip, packet->dst_ip, seg, payload_len))
        return 0;

    uint16_t sport = TO_LE_FRM_BE_16(th->src_port);
    uint16_t dport = TO_LE_FRM_BE_16(th->dst_port);
    if (sport == 0 || dport == 0)
        return 0;
    uint32_t seq = TO_LE_FRM_BE_32(th->seq);
    uint32_t ack = TO_LE_FRM_BE_32(th->ack);
    uint16_t window = TO_LE_FRM_BE_16(th->window);
    uint8_t flags = th->flags;
    bool synf = (flags & TCP_FLAG_SYN) != 0;
    bool ackf = (flags & TCP_FLAG_ACK) != 0;
    bool finf = (flags & TCP_FLAG_FIN) != 0;
    bool rstf = (flags & TCP_FLAG_RST) != 0;
    int paylen = payload_len - doff;
    const uint8_t *payload = seg + doff;

    tcp_evlist_t evs;
    evs.count = 0;

    local_spinlock_lock(&tcp_lock);
    uint64_t now = tcp_now_ns();
    tcp_conn_t *c =
        tcp_conn_find_locked(interface, dport, packet->src_ip, sport);
    if (c != NULL) {
        bool recycled = false;
        if (synf && !ackf && !rstf &&
            (c->state == TCP_STATE_TIME_WAIT ||
             c->state == TCP_STATE_CLOSE_WAIT)) {
            tcp_conn_t *l = tcp_listener_find_locked(interface, dport);
            bool newer = (c->state == TCP_STATE_CLOSE_WAIT) ||
                         seq_lt(seq_sub(c->rcv_nxt, 1), seq);
            if (l != NULL && newer) {
                tcp_recycle_locked(c);
                tcp_open_passive_locked(l, interface, packet->src_ip, sport,
                                        seq, window, now);
                recycled = true;
            }
        }
        if (!recycled)
            tcp_handle_conn_locked(c, synf, ackf, finf, rstf, seq, ack, window,
                                   payload, paylen, now, &evs);
    } else if (synf && !ackf && !rstf) {
        tcp_conn_t *l = tcp_listener_find_locked(interface, dport);
        if (l != NULL) {
            tcp_open_passive_locked(l, interface, packet->src_ip, sport, seq,
                                    window, now);
        } else {
            tcp_send_rst_locked(interface, packet->src_ip, dport, sport, seq,
                                ack, paylen, synf, finf, ackf);
        }
    } else if (!rstf) {
        tcp_send_rst_locked(interface, packet->src_ip, dport, sport, seq, ack,
                            paylen, synf, finf, ackf);
    }
    local_spinlock_unlock(&tcp_lock);

    tcp_post_process(&evs);
    return 0;
}
