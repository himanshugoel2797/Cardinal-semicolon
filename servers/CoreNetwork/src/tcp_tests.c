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
}
