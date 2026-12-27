// Copyright (c) 2018 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINALSEMI_CORENETWORK_IP_H
#define CARDINALSEMI_CORENETWORK_IP_H

#include <stdint.h>
#include <types.h>

#include "net_priv.h"

#define IP_PROTOCOL_ICMP (1)
#define IP_PROTOCOL_TCP (6)
#define IP_PROTOCOL_UDP (17)

// Largest IPv4 datagram we emit over Ethernet (the 1500-byte MTU) and the
// largest upper-layer payload that fits in it with a 20-byte IPv4 header.
#define IPV4_MAX_PACKET_LEN (ETHERNET_MTU)
#define IPV4_MAX_PAYLOAD (IPV4_MAX_PACKET_LEN - 20)

typedef struct {
    uint8_t ihl : 4;        //Header length in 32-bit words; >=5 accepted (5 = no options)
    uint8_t version : 4;    //Value: 4
    uint8_t ecn : 2;        //Congestion Notification - Not supported
    uint8_t dscp : 6;       //TODO:
    uint16_t total_len;
    uint16_t ident;
    uint16_t fragment_off : 13;
    uint16_t flags : 3;
    uint8_t ttl;
    uint8_t protocol;
    uint16_t hdr_csum;
    uint32_t src_ip;
    uint32_t dst_ip;
    uint8_t body[0];
} PACKED ipv4_t;

typedef struct {
    uint32_t version_traffic_flow;
    uint16_t payload_len;
    uint8_t protocol;
    uint8_t ttl;
    uint8_t src_ip [16];
    uint8_t dst_ip [16];
    uint8_t body[0];
} PACKED ipv6_t;

int ipv4_rx(interface_def_t *interface, const uint8_t *src_mac, void *packet, int len);
int ipv6_rx(interface_def_t *interface, const uint8_t *src_mac, void *packet, int len);

// Choose the next hop for `dst_ip_be`: the destination itself when it is on
// the interface's directly-connected subnet, otherwise the configured gateway
// (0 if none).
uint32_t route_next_hop(interface_def_t *interface, uint32_t dst_ip_be);

// Build an IPv4 packet with an explicit source address and transmit it to
// `dst_mac`. Used for DHCP (0.0.0.0 source) and by ipv4_tx(). Returns 0 on
// success, negative on failure.
int ipv4_tx_raw(interface_def_t *interface, uint32_t src_ip_be, uint32_t dst_ip_be,
                const uint8_t *dst_mac, uint8_t protocol, const void *payload, int len);

// Build an IPv4 packet carrying `payload` (`payload_len` bytes of an upper-layer
// protocol such as ICMP) and transmit it to `dst_ip`/`dst_mac`. The header
// checksum is computed here; the caller is responsible for any upper-layer
// checksum inside `payload`. Returns 0 on success, negative on failure.
int ipv4_tx(interface_def_t *interface, uint32_t dst_ip, const uint8_t *dst_mac,
            uint8_t protocol, const void *payload, int payload_len);

// Resolve the next hop for `dst_ip_be` via the ARP cache and transmit an IPv4
// packet to it. On an ARP miss this broadcasts an ARP request and returns a
// negative value so the caller can retry once the reply is learned. Returns 0
// on success, negative on failure/unresolved.
int ipv4_tx_arp(interface_def_t *interface, uint32_t dst_ip_be,
                uint8_t protocol, const void *payload, int len);

#endif
