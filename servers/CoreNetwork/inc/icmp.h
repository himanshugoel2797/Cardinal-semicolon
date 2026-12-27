// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINALSEMI_CORENETWORK_ICMP_H
#define CARDINALSEMI_CORENETWORK_ICMP_H

#include <stdint.h>
#include <types.h>

#include "net_priv.h"
#include "ip.h"

#define ICMP_TYPE_ECHO_REPLY (0)
#define ICMP_TYPE_ECHO_REQUEST (8)

// Echo header: type, code, checksum, 16-bit id, 16-bit sequence.
#define ICMP_ECHO_HEADER_LEN (8)

typedef struct {
    uint8_t type;
    uint8_t code;
    uint16_t csum;
    uint8_t body[0];  // type-specific (for echo: 16-bit id, 16-bit seq, then data)
} PACKED icmp_t;

// `hdr_len` and `icmp_len` are the IPv4 header length and ICMP message length,
// already validated by the caller to lie within the received frame.
int icmp_ipv4_rx(interface_def_t *interface, const uint8_t *src_mac, ipv4_t *packet,
                 int hdr_len, int icmp_len);

// Build an ICMP echo message (type 8 = request, 0 = reply) with the given id,
// sequence and data into `out` (`out_cap` bytes), computing the ICMP checksum.
// Returns the message length (8 + len), or negative on bad args / too small.
int icmp_build_echo(uint8_t type, uint16_t id, uint16_t seq,
                    const void *data, int len, void *out, int out_cap);

// Send an ICMP echo request to `dst_ip_be` using ARP resolution for the next
// hop. Returns 0 on success, negative if the next-hop MAC is not yet known or
// transmission fails.
int icmp_send_echo(interface_def_t *interface, uint32_t dst_ip_be,
                   uint16_t id, uint16_t seq, const void *data, int len);

#endif
