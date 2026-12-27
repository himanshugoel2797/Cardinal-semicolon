// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "SysTest/test.h"

#include "CoreNetwork/driver.h"
#include "CoreNetwork/net.h"
#include "CoreNetwork/tcp.h"

#include "checksum.h"
#include "net_priv.h"
#include "ip.h"
#include "tcp.h"

// --- test plumbing -----------------------------------------------------------

#define TEST_CAP_Q 128
#define TEST_SEG_MAX 1600

typedef struct {
    interface_def_t *iface;
    uint32_t src_ip;
    uint32_t dst_ip;
    int len;
    uint8_t seg[TEST_SEG_MAX];
} cap_seg_t;

static cap_seg_t g_cap_q[TEST_CAP_Q];
static int g_cap_head;
static int g_cap_tail;
static int g_cap_count;

static const uint8_t g_test_src_mac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};

static void cap_reset(void) {
    g_cap_head = 0;
    g_cap_tail = 0;
    g_cap_count = 0;
    memset(g_cap_q, 0, sizeof(g_cap_q));
}

static void test_tx_hook(void *ctx, interface_def_t *iface, uint32_t src_ip,
                         uint32_t dst_ip, const uint8_t *seg, int len) {
    (void)ctx;
    if (g_cap_count >= TEST_CAP_Q)
        return;
    if (len <= 0 || len > TEST_SEG_MAX)
        return;
    cap_seg_t *e = &g_cap_q[g_cap_tail];
    e->iface = iface;
    e->src_ip = src_ip;
    e->dst_ip = dst_ip;
    e->len = len;
    memcpy(e->seg, seg, (size_t)len);
    g_cap_tail = (g_cap_tail + 1) % TEST_CAP_Q;
    g_cap_count++;
}

static void init_iface(interface_def_t *iface, uint32_t ip, uint8_t mac_id) {
    memset(iface, 0, sizeof(*iface));
    iface->type = network_device_type_ethernet;
    iface->ip = ip;
    iface->mac[0] = 0x52;
    iface->mac[1] = 0x54;
    iface->mac[2] = 0x00;
    iface->mac[3] = 0x00;
    iface->mac[4] = 0x00;
    iface->mac[5] = mac_id;
}

static void tcp_test_begin(void) {
    tcp_init();
    cap_reset();
    tcp_test_set_tx_hook(test_tx_hook, NULL);
    tcp_test_set_time_ns(1000000000ull);  // deterministic base time
}

static void tcp_test_end(void) {
    tcp_init();
}

static int build_ipv4_tcp(uint8_t *buf, int buf_cap, uint32_t sip, uint32_t dip,
                          const uint8_t *seg, int seg_len) {
    if (seg_len < 0 || buf_cap < (int)sizeof(ipv4_t) + seg_len)
        return 0;
    memset(buf, 0, sizeof(ipv4_t));
    ipv4_t *ip = (ipv4_t *)buf;
    ip->version = 4;
    ip->ihl = 5;
    ip->total_len =
        TO_BE_FRM_LE_16((uint16_t)((int)sizeof(ipv4_t) + seg_len));
    ip->ttl = 64;
    ip->protocol = IP_PROTOCOL_TCP;
    ip->src_ip = sip;
    ip->dst_ip = dip;
    ip->hdr_csum = 0;
    ip->hdr_csum = net_checksum16(ip, (int)sizeof(ipv4_t));
    memcpy(buf + sizeof(ipv4_t), seg, (size_t)seg_len);
    return (int)sizeof(ipv4_t) + seg_len;
}

static int make_tcp_seg(uint8_t *seg, int seg_cap, uint16_t sport,
                        uint16_t dport, uint32_t seq, uint32_t ack,
                        uint8_t flags, uint16_t window, const void *payload,
                        int plen, uint32_t sip, uint32_t dip) {
    int hl = TCP_HEADER_LEN;
    if (plen < 0 || seg_cap < hl + plen)
        return 0;
    memset(seg, 0, (size_t)hl);
    tcp_hdr_t *h = (tcp_hdr_t *)seg;
    h->src_port = TO_BE_FRM_LE_16(sport);
    h->dst_port = TO_BE_FRM_LE_16(dport);
    h->seq = TO_BE_FRM_LE_32(seq);
    h->ack = TO_BE_FRM_LE_32(ack);
    h->data_off = (uint8_t)((hl / 4) << 4);
    h->flags = flags;
    h->window = TO_BE_FRM_LE_16(window);
    h->csum = 0;
    if (plen > 0 && payload != NULL)
        memcpy(seg + hl, payload, (size_t)plen);
    h->csum = tcp_ipv4_checksum(sip, dip, seg, hl + plen);
    return hl + plen;
}

static void feed_seg(interface_def_t *iface, uint32_t sip, uint32_t dip,
                     const uint8_t *seg, int seg_len, int payload_len_override) {
    uint8_t pkt[sizeof(ipv4_t) + TEST_SEG_MAX];
    int total = build_ipv4_tcp(pkt, (int)sizeof(pkt), sip, dip, seg, seg_len);
    if (total <= 0)
        return;
    ipv4_t *ip = (ipv4_t *)pkt;
    int plen = (payload_len_override >= 0) ? payload_len_override : seg_len;
    tcp_ipv4_rx(iface, g_test_src_mac, ip, (int)sizeof(ipv4_t), plen);
}

static int pump_one(interface_def_t *iface_a, interface_def_t *iface_b) {
    if (g_cap_count == 0)
        return 0;
    cap_seg_t *e = &g_cap_q[g_cap_head];
    uint8_t seg_copy[TEST_SEG_MAX];
    int slen = e->len;
    uint32_t sip = e->src_ip;
    uint32_t dip = e->dst_ip;
    if (slen <= 0 || slen > TEST_SEG_MAX)
        return -1;
    memcpy(seg_copy, e->seg, (size_t)slen);
    g_cap_head = (g_cap_head + 1) % TEST_CAP_Q;
    g_cap_count--;

    interface_def_t *rx_if = (dip == iface_b->ip) ? iface_b : iface_a;
    uint8_t pkt[sizeof(ipv4_t) + TEST_SEG_MAX];
    int total = build_ipv4_tcp(pkt, (int)sizeof(pkt), sip, dip, seg_copy, slen);
    if (total <= 0)
        return -1;
    tcp_ipv4_rx(rx_if, g_test_src_mac, (ipv4_t *)pkt, (int)sizeof(ipv4_t),
                slen);
    return 1;
}

static int pump_all(interface_def_t *iface_a, interface_def_t *iface_b,
                    int max_steps) {
    int steps = 0;
    while (g_cap_count > 0 && steps < max_steps) {
        if (pump_one(iface_a, iface_b) <= 0)
            break;
        steps++;
    }
    return steps;
}

// --- endpoint callback -------------------------------------------------------

typedef struct {
    int connected;
    int accepted;
    int data;
    int closed;
    int error;
    int rx_len;
    uint8_t rx[4096];
    tcp_conn_t *conn;
} test_ep_t;

static void test_ep_cb(void *ctx, tcp_conn_t *conn, int event) {
    test_ep_t *ep = (test_ep_t *)ctx;
    if (ep == NULL)
        return;
    switch (event) {
        case TCP_EVENT_CONNECTED:
            ep->connected++;
            ep->conn = conn;
            break;
        case TCP_EVENT_ACCEPTED:
            ep->accepted++;
            ep->conn = conn;
            break;
        case TCP_EVENT_DATA: {
            ep->data++;
            int space = (int)sizeof(ep->rx) - ep->rx_len;
            if (space > 0) {
                int n = tcp_recv(conn, ep->rx + ep->rx_len, space);
                if (n > 0)
                    ep->rx_len += n;
            }
            break;
        }
        case TCP_EVENT_CLOSED:
            ep->closed++;
            break;
        case TCP_EVENT_ERROR:
            ep->error++;
            break;
        default:
            break;
    }
}

static void test_nodrain_cb(void *ctx, tcp_conn_t *conn, int event) {
    test_ep_t *ep = (test_ep_t *)ctx;
    if (ep == NULL)
        return;
    switch (event) {
        case TCP_EVENT_CONNECTED:
            ep->connected++;
            ep->conn = conn;
            break;
        case TCP_EVENT_ACCEPTED:
            ep->accepted++;
            ep->conn = conn;
            break;
        case TCP_EVENT_DATA:
            ep->data++;
            break;
        case TCP_EVENT_CLOSED:
            ep->closed++;
            break;
        case TCP_EVENT_ERROR:
            ep->error++;
            break;
        default:
            break;
    }
}

static void raw_send(interface_def_t *iface, uint16_t sport, uint16_t dport,
                     uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window,
                     const void *payload, int plen) {
    uint32_t cip = IPV4_ADDR(10, 0, 0, 1);
    uint8_t seg[TEST_SEG_MAX];
    int slen = make_tcp_seg(seg, (int)sizeof(seg), sport, dport, seq, ack,
                            flags, window, payload, plen, cip, iface->ip);
    if (slen > 0)
        feed_seg(iface, cip, iface->ip, seg, slen, -1);
}

// Establish a passive connection driven by hand-built client segments. Returns
// the accepted connection handle; optionally the listener handle and server
// ISN are returned via out params.
static tcp_conn_t *raw_connect_server(interface_def_t *iface, uint16_t port,
                                      uint16_t cport, uint32_t cseq,
                                      tcp_event_fn cb, test_ep_t *ep,
                                      uint32_t *srv_iss_out,
                                      tcp_conn_t **listener_out) {
    tcp_conn_t *listener = tcp_listen(iface, port, cb, ep);
    if (listener_out != NULL)
        *listener_out = listener;
    if (listener == NULL)
        return NULL;

    raw_send(iface, cport, port, cseq, 0, TCP_FLAG_SYN, 4096, NULL, 0);
    uint32_t iss = 0;
    if (g_cap_count >= 1) {
        cap_seg_t *r = &g_cap_q[g_cap_head];
        if (r->len >= TCP_HEADER_LEN) {
            tcp_hdr_t *h = (tcp_hdr_t *)r->seg;
            iss = TO_LE_FRM_BE_32(h->seq);
        }
    }
    cap_reset();
    raw_send(iface, cport, port, cseq + 1, iss + 1, TCP_FLAG_ACK, 4096, NULL,
             0);
    cap_reset();
    if (srv_iss_out != NULL)
        *srv_iss_out = iss;
    return ep->conn;
}

// --- tests -------------------------------------------------------------------

// Checksum build/validate: a manually built segment's checksum must make the
// pseudo-header + segment fold to zero (and a single flipped bit must fail);
// tcp_connect's generated SYN must carry a valid checksum and MSS option.
static void test_tcp_checksum(test_ctx_t *ctx) {
    uint32_t sip = IPV4_ADDR(10, 0, 0, 1);
    uint32_t dip = IPV4_ADDR(10, 0, 0, 2);
    uint8_t seg[TCP_HEADER_LEN];
    memset(seg, 0, sizeof(seg));
    tcp_hdr_t *h = (tcp_hdr_t *)seg;
    h->src_port = TO_BE_FRM_LE_16(1234);
    h->dst_port = TO_BE_FRM_LE_16(80);
    h->seq = TO_BE_FRM_LE_32(0x11223344u);
    h->ack = TO_BE_FRM_LE_32(0x55667788u);
    h->data_off = (uint8_t)((TCP_HEADER_LEN / 4) << 4);
    h->flags = TCP_FLAG_SYN;
    h->window = TO_BE_FRM_LE_16(4096);
    h->csum = 0;

    uint16_t c = tcp_ipv4_checksum(sip, dip, seg, TCP_HEADER_LEN);
    h->csum = c;

    uint8_t ph[12];
    memcpy(ph + 0, &sip, 4);
    memcpy(ph + 4, &dip, 4);
    ph[8] = 0;
    ph[9] = IP_PROTOCOL_TCP;
    uint16_t len_be = TO_BE_FRM_LE_16((uint16_t)TCP_HEADER_LEN);
    memcpy(ph + 10, &len_be, 2);

    uint32_t sum = net_csum_acc(0, ph, (int)sizeof(ph));
    sum = net_csum_acc(sum, seg, TCP_HEADER_LEN);
    TEST_CHECK_MSG(ctx, net_csum_fold(sum) == 0,
                   "tcp checksum did not fold to zero");

    h->seq ^= TO_BE_FRM_LE_32(1u);
    sum = net_csum_acc(0, ph, (int)sizeof(ph));
    sum = net_csum_acc(sum, seg, TCP_HEADER_LEN);
    TEST_CHECK_MSG(ctx, net_csum_fold(sum) != 0,
                   "corrupted tcp segment still validated");

    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0,1), 1);
    tcp_test_begin();
    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    uint32_t dst = IPV4_ADDR(10, 0, 0, 2);
    tcp_conn_t *conn = tcp_connect(&iface, dst, 80, test_ep_cb, &ep);
    TEST_CHECK(ctx, conn != NULL);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    if (g_cap_count >= 1) {
        cap_seg_t *s = &g_cap_q[g_cap_head];
        TEST_CHECK_EQ_U(ctx, s->len, 24);
        if (s->len >= 24) {
            tcp_hdr_t *sh = (tcp_hdr_t *)s->seg;
            TEST_CHECK_EQ_U(ctx, sh->flags, TCP_FLAG_SYN);
            TEST_CHECK_EQ_U(ctx, tcp_hdr_len(sh), 24);
            TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_16(sh->dst_port), 80);
            TEST_CHECK_EQ_U(ctx, s->seg[20], 2);  // MSS option kind
            TEST_CHECK_EQ_U(ctx, s->seg[21], 4);  // MSS option length
            uint16_t mss_be = 0;
            memcpy(&mss_be, s->seg + 22, 2);
            TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_16(mss_be), TCP_MSS);

            uint8_t ph2[12];
            memcpy(ph2 + 0, &s->src_ip, 4);
            memcpy(ph2 + 4, &s->dst_ip, 4);
            ph2[8] = 0;
            ph2[9] = IP_PROTOCOL_TCP;
            uint16_t l2 = TO_BE_FRM_LE_16((uint16_t)s->len);
            memcpy(ph2 + 10, &l2, 2);
            uint32_t sm = net_csum_acc(0, ph2, (int)sizeof(ph2));
            sm = net_csum_acc(sm, s->seg, s->len);
            TEST_CHECK_MSG(ctx, net_csum_fold(sm) == 0,
                           "built SYN checksum did not validate");
        }
    }
    tcp_test_end();
}

// Header parse/bounds rejection: short/truncated headers, invalid data offsets
// and bad checksums must be dropped without transmitting; a valid SYN to a
// closed port must produce a well-formed RST+ACK.
static void test_tcp_header_bounds(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 2), 2);
    uint32_t client_ip = IPV4_ADDR(10, 0, 0, 1);
    tcp_test_begin();

    uint8_t seg[64];
    int slen = make_tcp_seg(seg, (int)sizeof(seg), 1234, 80, 100, 0,
                            TCP_FLAG_SYN, 4096, NULL, 0, client_ip,
                            iface.ip);
    TEST_CHECK(ctx, slen == TCP_HEADER_LEN);

    // payload_len shorter than the TCP header.
    feed_seg(&iface, client_ip, iface.ip, seg, slen, TCP_HEADER_LEN - 1);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 0);

    // Truncated IPv4 header length.
    {
        uint8_t pkt[sizeof(ipv4_t) + 64];
        build_ipv4_tcp(pkt, (int)sizeof(pkt), client_ip, iface.ip, seg, slen);
        tcp_ipv4_rx(&iface, g_test_src_mac, (ipv4_t *)pkt,
                    (int)sizeof(ipv4_t) - 1, slen);
        TEST_CHECK_EQ_U(ctx, g_cap_count, 0);
    }

    // data offset < 20 (4 words) with a checksum that otherwise matches.
    {
        uint8_t bad[64];
        memcpy(bad, seg, (size_t)slen);
        tcp_hdr_t *bh = (tcp_hdr_t *)bad;
        bh->data_off = (uint8_t)(4 << 4);
        bh->csum = 0;
        bh->csum = tcp_ipv4_checksum(client_ip, iface.ip, bad, slen);
        feed_seg(&iface, client_ip, iface.ip, bad, slen, -1);
        TEST_CHECK_EQ_U(ctx, g_cap_count, 0);
    }

    // data offset past the end of the segment.
    {
        uint8_t bad[64];
        memcpy(bad, seg, (size_t)slen);
        tcp_hdr_t *bh = (tcp_hdr_t *)bad;
        bh->data_off = (uint8_t)(6 << 4);  // 24 bytes > 20-byte payload_len
        bh->csum = 0;
        bh->csum = tcp_ipv4_checksum(client_ip, iface.ip, bad, slen);
        feed_seg(&iface, client_ip, iface.ip, bad, slen, -1);
        TEST_CHECK_EQ_U(ctx, g_cap_count, 0);
    }

    // Bad checksum.
    {
        uint8_t bad[64];
        memcpy(bad, seg, (size_t)slen);
        bad[16] ^= 0xFF;
        feed_seg(&iface, client_ip, iface.ip, bad, slen, -1);
        TEST_CHECK_EQ_U(ctx, g_cap_count, 0);
    }

    // Valid SYN to an unbound port: RST+ACK with seq=0, ack=seq+1.
    feed_seg(&iface, client_ip, iface.ip, seg, slen, -1);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    if (g_cap_count >= 1) {
        cap_seg_t *r = &g_cap_q[g_cap_head];
        TEST_CHECK(ctx, r->len >= TCP_HEADER_LEN);
        if (r->len >= TCP_HEADER_LEN) {
            tcp_hdr_t *rh = (tcp_hdr_t *)r->seg;
            TEST_CHECK_EQ_U(ctx, rh->flags, TCP_FLAG_RST | TCP_FLAG_ACK);
            TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_16(rh->src_port), 80);
            TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_16(rh->dst_port), 1234);
            TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(rh->seq), 0);
            TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(rh->ack), 101);
            uint8_t ph[12];
            memcpy(ph + 0, &r->src_ip, 4);
            memcpy(ph + 4, &r->dst_ip, 4);
            ph[8] = 0;
            ph[9] = IP_PROTOCOL_TCP;
            uint16_t l2 = TO_BE_FRM_LE_16((uint16_t)r->len);
            memcpy(ph + 10, &l2, 2);
            uint32_t sm = net_csum_acc(0, ph, (int)sizeof(ph));
            sm = net_csum_acc(sm, r->seg, r->len);
            TEST_CHECK_MSG(ctx, net_csum_fold(sm) == 0,
                           "RST+ACK checksum did not validate");
        }
    }
    tcp_test_end();
}

// Malformed packets must be rejected even on a listened port (bad checksum,
// truncated header, lying data offset), while the valid handshake completes and
// a RST aborts the established connection with ERROR.
static void test_tcp_malformed_reject(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 2), 2);
    uint32_t client_ip = IPV4_ADDR(10, 0, 0, 1);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    tcp_conn_t *listener = tcp_listen(&iface, 80, test_ep_cb, &ep);
    TEST_CHECK(ctx, listener != NULL);

    uint8_t seg[64];
    int slen = make_tcp_seg(seg, (int)sizeof(seg), 1234, 80, 100, 0,
                            TCP_FLAG_SYN, 4096, NULL, 0, client_ip,
                            iface.ip);

    // Bad checksum SYN -> dropped, no SYN-ACK.
    {
        uint8_t bad[64];
        memcpy(bad, seg, (size_t)slen);
        bad[16] ^= 0xFF;
        feed_seg(&iface, client_ip, iface.ip, bad, slen, -1);
        TEST_CHECK_EQ_U(ctx, g_cap_count, 0);
        TEST_CHECK_EQ_U(ctx, ep.accepted, 0);
    }

    // Truncated SYN -> dropped.
    feed_seg(&iface, client_ip, iface.ip, seg, slen, TCP_HEADER_LEN - 1);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 0);

    // Valid SYN -> SYN-ACK emitted, not yet accepted.
    feed_seg(&iface, client_ip, iface.ip, seg, slen, -1);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    uint32_t server_iss = 0;
    if (g_cap_count >= 1) {
        cap_seg_t *r = &g_cap_q[g_cap_head];
        if (r->len >= TCP_HEADER_LEN) {
            tcp_hdr_t *rh = (tcp_hdr_t *)r->seg;
            TEST_CHECK_EQ_U(ctx, rh->flags, TCP_FLAG_SYN | TCP_FLAG_ACK);
            TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(rh->ack), 101);
            server_iss = TO_LE_FRM_BE_32(rh->seq);
        }
    }
    TEST_CHECK_EQ_U(ctx, ep.accepted, 0);
    cap_reset();

    uint8_t ack_seg[64];
    int ack_len = make_tcp_seg(ack_seg, (int)sizeof(ack_seg), 1234, 80, 101,
                               server_iss + 1, TCP_FLAG_ACK, 4096, NULL, 0,
                               client_ip, iface.ip);
    // Bad checksum final ACK -> ignored.
    {
        uint8_t bad[64];
        memcpy(bad, ack_seg, (size_t)ack_len);
        bad[16] ^= 0xFF;
        feed_seg(&iface, client_ip, iface.ip, bad, ack_len, -1);
        TEST_CHECK_EQ_U(ctx, ep.accepted, 0);
    }
    // Bad data offset final ACK -> ignored.
    {
        uint8_t bad[64];
        memcpy(bad, ack_seg, (size_t)ack_len);
        tcp_hdr_t *bh = (tcp_hdr_t *)bad;
        bh->data_off = (uint8_t)(4 << 4);
        bh->csum = 0;
        bh->csum = tcp_ipv4_checksum(client_ip, iface.ip, bad, ack_len);
        feed_seg(&iface, client_ip, iface.ip, bad, ack_len, -1);
        TEST_CHECK_EQ_U(ctx, ep.accepted, 0);
    }
    // Valid final ACK -> ACCEPTED.
    feed_seg(&iface, client_ip, iface.ip, ack_seg, ack_len, -1);
    TEST_CHECK_EQ_U(ctx, ep.accepted, 1);
    TEST_CHECK(ctx, ep.conn != NULL);
    cap_reset();

    // RST on the established connection -> ERROR and reaped.
    uint8_t rst_seg[64];
    int rst_len = make_tcp_seg(rst_seg, (int)sizeof(rst_seg), 1234, 80, 101,
                               server_iss + 1, TCP_FLAG_RST, 0, NULL, 0,
                               client_ip, iface.ip);
    feed_seg(&iface, client_ip, iface.ip, rst_seg, rst_len, -1);
    TEST_CHECK_EQ_U(ctx, ep.error, 1);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 0);
    tcp_test_end();
}

// Loopback handshake, segmented data transfer, reply, and full FIN teardown
// between two in-memory endpoints bridged by the TX capture hook.
static void test_tcp_loopback_transfer(test_ctx_t *ctx) {
    interface_def_t iface_a;
    interface_def_t iface_b;
    init_iface(&iface_a, IPV4_ADDR(10, 0, 0, 1), 1);
    init_iface(&iface_b, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t cli;
    test_ep_t srv;
    memset(&cli, 0, sizeof(cli));
    memset(&srv, 0, sizeof(srv));

    tcp_conn_t *listener = tcp_listen(&iface_b, 8080, test_ep_cb, &srv);
    TEST_CHECK(ctx, listener != NULL);
    tcp_conn_t *cli_conn =
        tcp_connect(&iface_a, iface_b.ip, 8080, test_ep_cb, &cli);
    TEST_CHECK(ctx, cli_conn != NULL);

    pump_all(&iface_a, &iface_b, 32);
    TEST_CHECK_EQ_U(ctx, cli.connected, 1);
    TEST_CHECK_EQ_U(ctx, srv.accepted, 1);
    TEST_CHECK(ctx, srv.conn != NULL);
    if (srv.conn == NULL) {
        tcp_test_end();
        return;
    }

    // 3000 bytes -> 3 segments at MSS 1460; verify reassembly/ordering.
    uint8_t txbuf[3000];
    for (int i = 0; i < (int)sizeof(txbuf); i++)
        txbuf[i] = (uint8_t)(i * 7 + 3);
    TEST_CHECK_EQ_U(ctx, tcp_send(cli_conn, txbuf, (int)sizeof(txbuf)), 0);
    pump_all(&iface_a, &iface_b, 128);
    TEST_CHECK_EQ_U(ctx, srv.rx_len, (int)sizeof(txbuf));
    if (srv.rx_len == (int)sizeof(txbuf))
        TEST_CHECK_MSG(ctx, memcmp(srv.rx, txbuf, sizeof(txbuf)) == 0,
                       "server reassembled data does not match client send");

    // Server -> client reply.
    const char *reply = "pong-from-server";
    int reply_len = (int)strlen(reply);
    TEST_CHECK_EQ_U(ctx, tcp_send(srv.conn, reply, reply_len), 0);
    pump_all(&iface_a, &iface_b, 64);
    TEST_CHECK_EQ_U(ctx, cli.rx_len, reply_len);
    if (cli.rx_len == reply_len)
        TEST_CHECK_MSG(ctx, memcmp(cli.rx, reply, (size_t)reply_len) == 0,
                       "client received a corrupted reply");

    // Client active close -> server sees peer FIN (CLOSED, CLOSE_WAIT).
    TEST_CHECK_EQ_U(ctx, tcp_close(cli_conn), 0);
    pump_all(&iface_a, &iface_b, 64);
    TEST_CHECK_EQ_U(ctx, srv.closed, 1);
    TEST_CHECK_EQ_U(ctx, cli.closed, 0);

    // Server close -> FIN completes, client enters TIME-WAIT with CLOSED.
    TEST_CHECK_EQ_U(ctx, tcp_close(srv.conn), 0);
    pump_all(&iface_a, &iface_b, 64);
    TEST_CHECK_EQ_U(ctx, cli.closed, 1);
    TEST_CHECK_EQ_U(ctx, srv.error, 0);
    TEST_CHECK_EQ_U(ctx, cli.error, 0);

    // TIME-WAIT expires on tick after 2*MSL; the slot is reclaimed.
    tcp_test_set_time_ns(1000000000ull + 10000000000ull);
    tcp_tick();
    TEST_CHECK_EQ_U(ctx, tcp_send(cli_conn, "x", 1), (uint64_t)-1);
    TEST_CHECK_EQ_U(ctx, cli.closed, 1);
    tcp_test_end();
}

// Timeout retransmission: a dropped data segment is re-emitted after the RTO
// fires on tcp_tick, and the transfer then completes.
static void test_tcp_retransmit(test_ctx_t *ctx) {
    interface_def_t iface_a;
    interface_def_t iface_b;
    init_iface(&iface_a, IPV4_ADDR(10, 0, 0, 1), 1);
    init_iface(&iface_b, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t cli;
    test_ep_t srv;
    memset(&cli, 0, sizeof(cli));
    memset(&srv, 0, sizeof(srv));
    tcp_conn_t *listener = tcp_listen(&iface_b, 8081, test_ep_cb, &srv);
    TEST_CHECK(ctx, listener != NULL);
    tcp_conn_t *cli_conn =
        tcp_connect(&iface_a, iface_b.ip, 8081, test_ep_cb, &cli);
    TEST_CHECK(ctx, cli_conn != NULL);
    pump_all(&iface_a, &iface_b, 32);
    TEST_CHECK_EQ_U(ctx, cli.connected, 1);
    TEST_CHECK_EQ_U(ctx, srv.accepted, 1);

    cap_reset();
    const char *msg = "abcdef";
    int mlen = (int)strlen(msg);
    TEST_CHECK_EQ_U(ctx, tcp_send(cli_conn, msg, mlen), 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);

    // Drop the original data segment.
    cap_reset();

    // Before the RTO expires, tick must not retransmit.
    tcp_test_set_time_ns(1000000000ull + 100000000ull);
    tcp_tick();
    TEST_CHECK_EQ_U(ctx, g_cap_count, 0);

    // After the RTO (500 ms) expires, tick retransmits the unacked data.
    tcp_test_set_time_ns(1000000000ull + 600000000ull);
    tcp_tick();
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    if (g_cap_count >= 1) {
        cap_seg_t *r = &g_cap_q[g_cap_head];
        TEST_CHECK(ctx, r->len >= TCP_HEADER_LEN + mlen);
        if (r->len >= TCP_HEADER_LEN + mlen) {
            tcp_hdr_t *rh = (tcp_hdr_t *)r->seg;
            int hl = tcp_hdr_len(rh);
            TEST_CHECK_EQ_U(ctx, hl, TCP_HEADER_LEN);
            TEST_CHECK_MSG(ctx, memcmp(r->seg + hl, msg, (size_t)mlen) == 0,
                           "retransmitted segment payload does not match");
        }
    }

    // Deliver the retransmission; transfer completes.
    pump_all(&iface_a, &iface_b, 32);
    TEST_CHECK_EQ_U(ctx, srv.rx_len, mlen);
    if (srv.rx_len == mlen)
        TEST_CHECK_MSG(ctx, memcmp(srv.rx, msg, (size_t)mlen) == 0,
                       "retransmitted data was not delivered correctly");
    tcp_test_end();
}

static void test_tcp_stale_rst(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    uint32_t iss = 0;
    tcp_conn_t *conn = raw_connect_server(&iface, 9001, 4000, 100, test_ep_cb,
                                          &ep, &iss, NULL);
    TEST_CHECK(ctx, conn != NULL);
    if (conn == NULL) {
        tcp_test_end();
        return;
    }
    TEST_CHECK_EQ_U(ctx, ep.accepted, 1);
    cap_reset();

    // Stale (old) and out-of-window (future) RSTs must be ignored.
    raw_send(&iface, 4000, 9001, 100, iss + 1, TCP_FLAG_RST, 0, NULL, 0);
    raw_send(&iface, 4000, 9001, 105, iss + 1, TCP_FLAG_RST, 0, NULL, 0);
    TEST_CHECK_EQ_U(ctx, ep.error, 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 0);
    TEST_CHECK_EQ_U(ctx, tcp_send(conn, "x", 1), 0);
    cap_reset();

    // Exact rcv_nxt RST is accepted.
    raw_send(&iface, 4000, 9001, 101, iss + 1, TCP_FLAG_RST, 0, NULL, 0);
    TEST_CHECK_EQ_U(ctx, ep.error, 1);
    tcp_test_end();
}

static void test_tcp_old_ack_window(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    uint32_t iss = 0;
    tcp_conn_t *conn = raw_connect_server(&iface, 9002, 4000, 100, test_ep_cb,
                                          &ep, &iss, NULL);
    TEST_CHECK(ctx, conn != NULL);
    if (conn == NULL) {
        tcp_test_end();
        return;
    }
    cap_reset();

    // In-window ACK sets the peer window to 100.
    raw_send(&iface, 4000, 9002, 101, iss + 1, TCP_FLAG_ACK, 100, NULL, 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 0);
    // An old-sequence ACK must not update snd_wnd even though ack == snd_una.
    raw_send(&iface, 4000, 9002, 100, iss + 1, TCP_FLAG_ACK, 50000, NULL, 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 0);

    uint8_t data[300];
    memset(data, 'A', sizeof(data));
    TEST_CHECK_EQ_U(ctx, tcp_send(conn, data, (int)sizeof(data)), 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    if (g_cap_count >= 1) {
        cap_seg_t *r = &g_cap_q[g_cap_head];
        TEST_CHECK_EQ_U(ctx, r->len, TCP_HEADER_LEN + 100);
        if (r->len >= TCP_HEADER_LEN) {
            tcp_hdr_t *h = (tcp_hdr_t *)r->seg;
            TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(h->seq), iss + 1);
        }
    }
    tcp_test_end();
}

static void test_tcp_retransmit_abort(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 1), 1);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    tcp_conn_t *conn = tcp_connect(&iface, IPV4_ADDR(10, 0, 0, 9), 80,
                                   test_ep_cb, &ep);
    TEST_CHECK(ctx, conn != NULL);
    if (conn == NULL) {
        tcp_test_end();
        return;
    }
    TEST_CHECK_EQ_U(ctx, ep.connected, 0);

    uint64_t base = 1000000000ull;
    for (int i = 0; i < 20 && ep.error == 0; i++) {
        tcp_test_set_time_ns(base + (uint64_t)(i + 1) * 10000000000ull);
        tcp_tick();
        cap_reset();
    }
    TEST_CHECK_EQ_U(ctx, ep.error, 1);
    TEST_CHECK_EQ_U(ctx, tcp_send(conn, "x", 1), (uint64_t)-1);
    tcp_test_end();
}

static void test_tcp_stale_handle(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 1), 1);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    tcp_conn_t *c1 = tcp_connect(&iface, IPV4_ADDR(10, 0, 0, 9), 80,
                                 test_ep_cb, &ep);
    TEST_CHECK(ctx, c1 != NULL);
    if (c1 == NULL) {
        tcp_test_end();
        return;
    }
    cap_reset();
    TEST_CHECK_EQ_U(ctx, tcp_close(c1), 0);
    tcp_conn_t *c2 = tcp_connect(&iface, IPV4_ADDR(10, 0, 0, 9), 80,
                                 test_ep_cb, &ep);
    TEST_CHECK(ctx, c2 != NULL);
    TEST_CHECK(ctx, c2 != c1);
    uint8_t b = 0;
    TEST_CHECK_EQ_U(ctx, tcp_send(c1, "x", 1), (uint64_t)-1);
    TEST_CHECK_EQ_U(ctx, tcp_recv(c1, &b, 1), (uint64_t)-1);
    TEST_CHECK_EQ_U(ctx, tcp_close(c1), (uint64_t)-1);

    // Re-initialising the stack must not let old handles alias new slots.
    tcp_init();
    cap_reset();
    tcp_test_set_tx_hook(test_tx_hook, NULL);
    tcp_test_set_time_ns(1000000000ull);
    tcp_conn_t *c3 = tcp_connect(&iface, IPV4_ADDR(10, 0, 0, 9), 80,
                                 test_ep_cb, &ep);
    TEST_CHECK(ctx, c3 != NULL);
    TEST_CHECK(ctx, c3 != c2);
    TEST_CHECK_EQ_U(ctx, tcp_send(c2, "x", 1), (uint64_t)-1);
    tcp_test_end();
}

static void test_tcp_syn_retransmit(test_ctx_t *ctx) {
    interface_def_t iface_a;
    interface_def_t iface_b;
    init_iface(&iface_a, IPV4_ADDR(10, 0, 0, 1), 1);
    init_iface(&iface_b, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t cli;
    memset(&cli, 0, sizeof(cli));
    tcp_conn_t *cc =
        tcp_connect(&iface_a, iface_b.ip, 9010, test_ep_cb, &cli);
    TEST_CHECK(ctx, cc != NULL);
    if (cc == NULL) {
        tcp_test_end();
        return;
    }
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    uint32_t syn_seq = 0;
    if (g_cap_count >= 1) {
        tcp_hdr_t *h = (tcp_hdr_t *)g_cap_q[g_cap_head].seg;
        syn_seq = TO_LE_FRM_BE_32(h->seq);
    }
    cap_reset();
    uint64_t base = 1000000000ull;
    tcp_test_set_time_ns(base + 100000000ull);
    tcp_tick();
    TEST_CHECK_EQ_U(ctx, g_cap_count, 0);
    tcp_test_set_time_ns(base + 600000000ull);
    tcp_tick();
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    if (g_cap_count >= 1) {
        tcp_hdr_t *h = (tcp_hdr_t *)g_cap_q[g_cap_head].seg;
        TEST_CHECK_EQ_U(ctx, h->flags, TCP_FLAG_SYN);
        TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(h->seq), syn_seq);
    }
    cap_reset();
    TEST_CHECK_EQ_U(ctx, tcp_close(cc), 0);
    cap_reset();

    test_ep_t srv;
    memset(&srv, 0, sizeof(srv));
    tcp_conn_t *listener = tcp_listen(&iface_b, 9011, test_ep_cb, &srv);
    TEST_CHECK(ctx, listener != NULL);
    raw_send(&iface_b, 4000, 9011, 200, 0, TCP_FLAG_SYN, 4096, NULL, 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    uint32_t siss = 0;
    if (g_cap_count >= 1) {
        tcp_hdr_t *h = (tcp_hdr_t *)g_cap_q[g_cap_head].seg;
        TEST_CHECK_EQ_U(ctx, h->flags, TCP_FLAG_SYN | TCP_FLAG_ACK);
        TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(h->ack), 201);
        siss = TO_LE_FRM_BE_32(h->seq);
    }
    cap_reset();

    // Duplicate SYN during SYN_RCVD re-sends the SYN-ACK.
    raw_send(&iface_b, 4000, 9011, 200, 0, TCP_FLAG_SYN, 4096, NULL, 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    if (g_cap_count >= 1) {
        tcp_hdr_t *h = (tcp_hdr_t *)g_cap_q[g_cap_head].seg;
        TEST_CHECK_EQ_U(ctx, h->flags, TCP_FLAG_SYN | TCP_FLAG_ACK);
        TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(h->seq), siss);
        TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(h->ack), 201);
    }
    cap_reset();

    // Timeout retransmits SYN-ACK as well.
    tcp_test_set_time_ns(base + 1200000000ull);
    tcp_tick();
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    if (g_cap_count >= 1) {
        tcp_hdr_t *h = (tcp_hdr_t *)g_cap_q[g_cap_head].seg;
        TEST_CHECK_EQ_U(ctx, h->flags, TCP_FLAG_SYN | TCP_FLAG_ACK);
        TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(h->seq), siss);
        TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(h->ack), 201);
    }
    tcp_test_end();
}

static void test_tcp_ooo_reorder(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    uint32_t iss = 0;
    tcp_conn_t *conn = raw_connect_server(&iface, 9020, 4000, 100, test_ep_cb,
                                          &ep, &iss, NULL);
    TEST_CHECK(ctx, conn != NULL);
    if (conn == NULL) {
        tcp_test_end();
        return;
    }
    cap_reset();

    raw_send(&iface, 4000, 9020, 107, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "world!", 6);
    TEST_CHECK_EQ_U(ctx, ep.data, 0);
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 0);
    cap_reset();
    // Duplicate OOO segment is deduplicated.
    raw_send(&iface, 4000, 9020, 107, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "world!", 6);
    TEST_CHECK_EQ_U(ctx, ep.data, 0);
    cap_reset();

    raw_send(&iface, 4000, 9020, 101, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "hello ", 6);
    TEST_CHECK_EQ_U(ctx, ep.data, 1);
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 12);
    if (ep.rx_len == 12)
        TEST_CHECK_MSG(ctx, memcmp(ep.rx, "hello world!", 12) == 0,
                       "reordered data did not reassemble");
    cap_reset();

    // Overlapping OOO entries merge: 117 "wxy" + 118 "xyz" -> "wxyz".
    raw_send(&iface, 4000, 9020, 118, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "xyz", 3);
    raw_send(&iface, 4000, 9020, 117, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "wxy", 3);
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 12);
    cap_reset();
    raw_send(&iface, 4000, 9020, 113, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "0123", 4);
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 20);
    if (ep.rx_len == 20)
        TEST_CHECK_MSG(ctx, memcmp(ep.rx, "hello world!0123wxyz", 20) == 0,
                       "overlapping OOO data did not merge");
    cap_reset();

    // Old duplicate data is dropped.
    raw_send(&iface, 4000, 9020, 101, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "hello ", 6);
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 20);
    tcp_test_end();
}

static void test_tcp_ooo_full(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    uint32_t iss = 0;
    tcp_conn_t *conn = raw_connect_server(&iface, 9021, 4000, 200, test_ep_cb,
                                          &ep, &iss, NULL);
    TEST_CHECK(ctx, conn != NULL);
    if (conn == NULL) {
        tcp_test_end();
        return;
    }
    cap_reset();

    // Fill all 16 OOO slots with bytes beyond the missing seq 201.
    for (int i = 0; i < 16; i++) {
        uint8_t ch = (uint8_t)('a' + i);
        raw_send(&iface, 4000, 9021, 202u + (uint32_t)i, iss + 1,
                 TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, &ch, 1);
        cap_reset();
    }
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 0);

    // Missing in-order byte must still be delivered directly, draining all OOO.
    uint8_t first = '0';
    raw_send(&iface, 4000, 9021, 201, iss + 1, TCP_FLAG_PSH | TCP_FLAG_ACK,
             4096, &first, 1);
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 17);
    if (ep.rx_len == 17) {
        TEST_CHECK_EQ_U(ctx, ep.rx[0], '0');
        for (int i = 0; i < 16; i++)
            TEST_CHECK_EQ_U(ctx, ep.rx[1 + i], (uint64_t)('a' + i));
    }
    tcp_test_end();
}

static void test_tcp_seq_wrap(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    uint32_t iss = 0;
    tcp_conn_t *conn = raw_connect_server(&iface, 9022, 4000, 0xFFFFFFFEu,
                                          test_ep_cb, &ep, &iss, NULL);
    TEST_CHECK(ctx, conn != NULL);
    if (conn == NULL) {
        tcp_test_end();
        return;
    }
    cap_reset();

    // rcv_nxt is 0xFFFFFFFF; 2 bytes wrap it to 1.
    raw_send(&iface, 4000, 9022, 0xFFFFFFFFu, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "AB", 2);
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 2);
    if (ep.rx_len == 2)
        TEST_CHECK_MSG(ctx, memcmp(ep.rx, "AB", 2) == 0, "wrap data wrong");
    cap_reset();

    // OOO at seq 3 with gap at seq 1.
    raw_send(&iface, 4000, 9022, 3u, iss + 1, TCP_FLAG_PSH | TCP_FLAG_ACK,
             4096, "EF", 2);
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 2);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    if (g_cap_count >= 1) {
        tcp_hdr_t *h = (tcp_hdr_t *)g_cap_q[g_cap_head].seg;
        TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(h->ack), 1);
    }
    cap_reset();
    raw_send(&iface, 4000, 9022, 1u, iss + 1, TCP_FLAG_PSH | TCP_FLAG_ACK,
             4096, "CD", 2);
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 6);
    if (ep.rx_len == 6)
        TEST_CHECK_MSG(ctx, memcmp(ep.rx, "ABCDEF", 6) == 0,
                       "wrapped reassembly wrong");
    cap_reset();

    // Old sequence before the wrap must be rejected.
    raw_send(&iface, 4000, 9022, 0xFFFFFFFEu, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "XX", 2);
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 6);
    tcp_test_end();
}

static void test_tcp_zero_window(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    uint32_t iss = 0;
    tcp_conn_t *conn = raw_connect_server(&iface, 9023, 4000, 100,
                                          test_nodrain_cb, &ep, &iss, NULL);
    TEST_CHECK(ctx, conn != NULL);
    if (conn == NULL) {
        tcp_test_end();
        return;
    }
    cap_reset();

    static uint8_t zdata[TCP_RCV_WND];
    static uint8_t zout[TCP_RCV_WND];
    for (int i = 0; i < TCP_RCV_WND; i++)
        zdata[i] = (uint8_t)(i * 13 + 1);
    uint32_t base_seq = 101;
    int off = 0;
    while (off < TCP_RCV_WND) {
        int chunk = TCP_RCV_WND - off;
        if (chunk > TCP_MSS)
            chunk = TCP_MSS;
        raw_send(&iface, 4000, 9023, base_seq + (uint32_t)off, iss + 1,
                 TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, zdata + off, chunk);
        off += chunk;
    }
    cap_reset();

    // Receive window is now zero: extra data must be dropped and ACKed.
    uint32_t next_seq = base_seq + (uint32_t)TCP_RCV_WND;
    int data_events = ep.data;
    raw_send(&iface, 4000, 9023, next_seq, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "EXTRA", 5);
    TEST_CHECK_EQ_U(ctx, ep.data, data_events);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    if (g_cap_count >= 1) {
        tcp_hdr_t *h = (tcp_hdr_t *)g_cap_q[g_cap_head].seg;
        TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_16(h->window), 0);
    }
    cap_reset();

    // Draining rxbuf reopens the window; retransmitted bytes are accepted.
    int n = tcp_recv(conn, zout, TCP_RCV_WND);
    TEST_CHECK_EQ_U(ctx, n, TCP_RCV_WND);
    if (n == TCP_RCV_WND)
        TEST_CHECK_MSG(ctx, memcmp(zout, zdata, TCP_RCV_WND) == 0,
                       "zero-window buffered data mismatch");
    cap_reset();
    raw_send(&iface, 4000, 9023, next_seq, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "EXTRA", 5);
    uint8_t tail[5];
    int tn = tcp_recv(conn, tail, 5);
    TEST_CHECK_EQ_U(ctx, tn, 5);
    if (tn == 5)
        TEST_CHECK_MSG(ctx, memcmp(tail, "EXTRA", 5) == 0,
                       "post-zero-window data mismatch");
    tcp_test_end();
}

static void test_tcp_combined_fin_ack(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    uint32_t iss = 0;
    tcp_conn_t *conn = raw_connect_server(&iface, 9024, 4000, 100, test_ep_cb,
                                          &ep, &iss, NULL);
    TEST_CHECK(ctx, conn != NULL);
    if (conn == NULL) {
        tcp_test_end();
        return;
    }
    cap_reset();
    TEST_CHECK_EQ_U(ctx, tcp_send(conn, "abc", 3), 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    cap_reset();
    TEST_CHECK_EQ_U(ctx, tcp_close(conn), 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    if (g_cap_count >= 1) {
        tcp_hdr_t *h = (tcp_hdr_t *)g_cap_q[g_cap_head].seg;
        TEST_CHECK_EQ_U(ctx, h->flags, TCP_FLAG_FIN | TCP_FLAG_ACK);
        TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(h->seq), iss + 4);
    }
    cap_reset();

    // Single ACK acknowledges both the 3 data bytes and the FIN.
    raw_send(&iface, 4000, 9024, 101, iss + 5, TCP_FLAG_ACK, 4096, NULL, 0);
    cap_reset();
    tcp_test_set_time_ns(1000000000ull + 1000000000ull);
    tcp_tick();
    TEST_CHECK_EQ_U(ctx, g_cap_count, 0);

    // Peer FIN completes the close into TIME_WAIT.
    raw_send(&iface, 4000, 9024, 101, iss + 5, TCP_FLAG_FIN | TCP_FLAG_ACK,
             4096, NULL, 0);
    TEST_CHECK_EQ_U(ctx, ep.closed, 1);
    cap_reset();
    tcp_test_set_time_ns(1000000000ull + 10000000000ull);
    tcp_tick();
    uint8_t b = 0;
    TEST_CHECK_EQ_U(ctx, tcp_recv(conn, &b, 1), (uint64_t)-1);
    tcp_test_end();
}

static void test_tcp_listener_close(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    uint32_t iss = 0;
    tcp_conn_t *listener = NULL;
    tcp_conn_t *conn = raw_connect_server(&iface, 9025, 4000, 100, test_ep_cb,
                                          &ep, &iss, &listener);
    TEST_CHECK(ctx, conn != NULL);
    TEST_CHECK(ctx, listener != NULL);
    if (conn == NULL || listener == NULL) {
        tcp_test_end();
        return;
    }
    TEST_CHECK_EQ_U(ctx, ep.accepted, 1);
    TEST_CHECK_EQ_U(ctx, tcp_close(listener), 0);
    TEST_CHECK_EQ_U(ctx, tcp_close(listener), (uint64_t)-1);

    // Existing accepted connection keeps working after listener close.
    cap_reset();
    raw_send(&iface, 4000, 9025, 101, iss + 1,
             TCP_FLAG_PSH | TCP_FLAG_ACK, 4096, "hi", 2);
    TEST_CHECK_EQ_U(ctx, ep.rx_len, 2);
    cap_reset();

    // New connection to the closed listener gets RST+ACK.
    raw_send(&iface, 4001, 9025, 500, 0, TCP_FLAG_SYN, 4096, NULL, 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    if (g_cap_count >= 1) {
        tcp_hdr_t *h = (tcp_hdr_t *)g_cap_q[g_cap_head].seg;
        TEST_CHECK_EQ_U(ctx, h->flags, TCP_FLAG_RST | TCP_FLAG_ACK);
    }
    TEST_CHECK_EQ_U(ctx, ep.accepted, 1);
    tcp_test_end();
}

static void test_tcp_time_wait_reconnect(test_ctx_t *ctx) {
    interface_def_t iface;
    init_iface(&iface, IPV4_ADDR(10, 0, 0, 2), 2);
    tcp_test_begin();

    test_ep_t ep;
    memset(&ep, 0, sizeof(ep));
    uint32_t iss1 = 0;
    tcp_conn_t *listener = NULL;
    tcp_conn_t *srv1 = raw_connect_server(&iface, 9026, 4000, 100, test_ep_cb,
                                          &ep, &iss1, &listener);
    TEST_CHECK(ctx, srv1 != NULL);
    TEST_CHECK(ctx, listener != NULL);
    if (srv1 == NULL || listener == NULL) {
        tcp_test_end();
        return;
    }
    TEST_CHECK_EQ_U(ctx, ep.accepted, 1);
    cap_reset();

    // Server closes, client ACKs FIN, then sends its own FIN -> TIME_WAIT.
    TEST_CHECK_EQ_U(ctx, tcp_close(srv1), 0);
    cap_reset();
    raw_send(&iface, 4000, 9026, 101, iss1 + 2, TCP_FLAG_ACK, 4096, NULL, 0);
    raw_send(&iface, 4000, 9026, 101, iss1 + 2, TCP_FLAG_FIN | TCP_FLAG_ACK,
             4096, NULL, 0);
    TEST_CHECK_EQ_U(ctx, ep.closed, 1);
    cap_reset();

    // Reconnect from the same 4-tuple with a newer SYN recycles TIME_WAIT.
    raw_send(&iface, 4000, 9026, 1000, 0, TCP_FLAG_SYN, 4096, NULL, 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    uint32_t iss2 = 0;
    if (g_cap_count >= 1) {
        tcp_hdr_t *h = (tcp_hdr_t *)g_cap_q[g_cap_head].seg;
        TEST_CHECK_EQ_U(ctx, h->flags, TCP_FLAG_SYN | TCP_FLAG_ACK);
        TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(h->ack), 1001);
        iss2 = TO_LE_FRM_BE_32(h->seq);
    }
    cap_reset();
    raw_send(&iface, 4000, 9026, 1001, iss2 + 1, TCP_FLAG_ACK, 4096, NULL, 0);
    TEST_CHECK_EQ_U(ctx, ep.accepted, 2);
    tcp_conn_t *srv2 = ep.conn;
    TEST_CHECK(ctx, srv2 != NULL);
    TEST_CHECK(ctx, srv2 != srv1);
    cap_reset();

    // Peer FIN moves the new connection to CLOSE_WAIT; reconnect again.
    raw_send(&iface, 4000, 9026, 1001, iss2 + 1, TCP_FLAG_FIN | TCP_FLAG_ACK,
             4096, NULL, 0);
    TEST_CHECK_EQ_U(ctx, ep.closed, 2);
    cap_reset();
    raw_send(&iface, 4000, 9026, 2000, 0, TCP_FLAG_SYN, 4096, NULL, 0);
    TEST_CHECK_EQ_U(ctx, g_cap_count, 1);
    uint32_t iss3 = 0;
    if (g_cap_count >= 1) {
        tcp_hdr_t *h = (tcp_hdr_t *)g_cap_q[g_cap_head].seg;
        TEST_CHECK_EQ_U(ctx, h->flags, TCP_FLAG_SYN | TCP_FLAG_ACK);
        TEST_CHECK_EQ_U(ctx, TO_LE_FRM_BE_32(h->ack), 2001);
        iss3 = TO_LE_FRM_BE_32(h->seq);
    }
    cap_reset();
    raw_send(&iface, 4000, 9026, 2001, iss3 + 1, TCP_FLAG_ACK, 4096, NULL, 0);
    TEST_CHECK_EQ_U(ctx, ep.accepted, 3);
    TEST_CHECK(ctx, ep.conn != srv2);
    tcp_test_end();
}

void corenetwork_tcp_register_tests(void) {
    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_checksum",
            .fn = test_tcp_checksum,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_header_bounds",
            .fn = test_tcp_header_bounds,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_malformed_reject",
            .fn = test_tcp_malformed_reject,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_loopback_transfer",
            .fn = test_tcp_loopback_transfer,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_retransmit",
            .fn = test_tcp_retransmit,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_stale_rst",
            .fn = test_tcp_stale_rst,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_old_ack_window",
            .fn = test_tcp_old_ack_window,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_retransmit_abort",
            .fn = test_tcp_retransmit_abort,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_stale_handle",
            .fn = test_tcp_stale_handle,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_syn_retransmit",
            .fn = test_tcp_syn_retransmit,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_ooo_reorder",
            .fn = test_tcp_ooo_reorder,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_ooo_full",
            .fn = test_tcp_ooo_full,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_seq_wrap",
            .fn = test_tcp_seq_wrap,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_zero_window",
            .fn = test_tcp_zero_window,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_combined_fin_ack",
            .fn = test_tcp_combined_fin_ack,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_listener_close",
            .fn = test_tcp_listener_close,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }

    {
        test_def_t t = {
            .suite = "CoreNetwork",
            .name = "tcp_time_wait_reconnect",
            .fn = test_tcp_time_wait_reconnect,
            .run = TEST_RUN_INLINE,
            .flags = TEST_FLAG_NONE,
        };
        test_register(&t);
    }
}
