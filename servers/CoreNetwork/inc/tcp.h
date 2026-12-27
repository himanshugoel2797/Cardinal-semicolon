// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINALSEMI_CORENETWORK_TCP_H
#define CARDINALSEMI_CORENETWORK_TCP_H

#include <stdint.h>
#include <types.h>

#include "net_priv.h"
#include "ip.h"

// TCP-over-IPv4 wire declarations and the private receive hook. The public
// connection API lives in servers/inc/CoreNetwork/tcp.h.
//
// The implementation is a small, freestanding IPv4 TCP stack ported from the
// June Lisp design (lisp/servers/corenetwork/tcp.clp): active/passive open,
// in-order delivery with out-of-order reassembly, cumulative ACKs, Go-Back-N
// timeout retransmission, FIN teardown with TIME-WAIT, and the pseudo-header
// checksum. Congestion control, SACK, window scaling and timestamps are omitted.

#define TCP_HEADER_LEN (20)
#define TCP_MSS (1460)
#define TCP_RCV_WND (16384)

// Flag bits in tcp_hdr_t.flags (byte 13 of the TCP header).
#define TCP_FLAG_FIN (0x01)
#define TCP_FLAG_SYN (0x02)
#define TCP_FLAG_RST (0x04)
#define TCP_FLAG_PSH (0x08)
#define TCP_FLAG_ACK (0x10)
#define TCP_FLAG_URG (0x20)

// Fixed 20-byte TCP header. `data_off` holds the header length in 32-bit words
// in its high nibble (the low nibble is reserved); use tcp_hdr_len() to decode
// it rather than relying on bitfield layout.
typedef struct {
    uint16_t src_port;   // network byte order
    uint16_t dst_port;   // network byte order
    uint32_t seq;        // network byte order
    uint32_t ack;        // network byte order
    uint8_t data_off;    // high nibble: header length in 32-bit words
    uint8_t flags;       // TCP_FLAG_*
    uint16_t window;     // network byte order
    uint16_t csum;       // pseudo-header + segment internet checksum
    uint16_t urgent;     // network byte order
} PACKED tcp_hdr_t;

// Decode the data offset field of a received TCP header into bytes.
static inline int tcp_hdr_len(const tcp_hdr_t *h) {
    return (int)(h->data_off >> 4) * 4;
}

// Compute the value to store in tcp_hdr_t.csum for a segment whose checksum
// field is currently zero (or, for verification, fold the returned value with
// the segment already containing its checksum: a valid segment folds to 0).
// `src_ip_be`/`dst_ip_be` are the IPv4 addresses in network byte order.
uint16_t tcp_ipv4_checksum(uint32_t src_ip_be, uint32_t dst_ip_be,
                           const void *segment, int seg_len);

// IPv4 receive hook, called by ipv4_rx() for IP_PROTOCOL_TCP datagrams.
// Validates the TCP checksum (pseudo-header + segment), bounds-checks header
// offsets against `payload_len`, and drives the connection state machine.
// Returns 0 (malformed/unknown segments are dropped or reset, never fatal).
int tcp_ipv4_rx(interface_def_t *interface, const uint8_t *src_mac,
                ipv4_t *packet, int hdr_len, int payload_len);

// --- Test hooks (inert in production unless explicitly enabled) -------------
//
// A test can capture outbound segments before they reach ipv4_tx_arp (e.g. to
// bridge two in-memory endpoints without ARP), and can drive the clock so
// retransmission/TIME-WAIT timeouts are deterministic without sleeping.
typedef void (*tcp_test_tx_fn)(void *ctx, interface_def_t *iface,
                               uint32_t src_ip_be, uint32_t dst_ip_be,
                               const uint8_t *segment, int len);

void tcp_test_set_tx_hook(tcp_test_tx_fn fn, void *ctx);
void tcp_test_set_time_ns(uint64_t ns);
void tcp_test_clear_time(void);

#endif
