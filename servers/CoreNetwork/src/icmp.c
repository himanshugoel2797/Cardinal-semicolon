/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdlib.h>
#include <string.h>

#include "icmp.h"
#include "ip.h"
#include "checksum.h"

int icmp_build_echo(uint8_t type, uint16_t id, uint16_t seq,
                    const void *data, int len, void *out, int out_cap) {
    if (out == NULL || len < 0 || out_cap < 8 + len)
        return -1;
    if (len > 0 && data == NULL)
        return -1;

    uint8_t *msg = (uint8_t *)out;
    memset(msg, 0, 8);
    msg[0] = type;
    msg[1] = 0;  // code
    msg[4] = (uint8_t)(id >> 8);
    msg[5] = (uint8_t)id;
    msg[6] = (uint8_t)(seq >> 8);
    msg[7] = (uint8_t)seq;
    if (len > 0)
        memcpy(msg + 8, data, (size_t)len);

    uint16_t csum = net_checksum16(msg, 8 + len);
    memcpy(msg + 2, &csum, sizeof(csum));
    return 8 + len;
}

int icmp_send_echo(interface_def_t *interface, uint32_t dst_ip_be,
                   uint16_t id, uint16_t seq, const void *data, int len) {
    if (interface == NULL || len < 0)
        return -1;
    if (len > 0 && data == NULL)
        return -1;
    if (8 + len > 65535 - (int)sizeof(ipv4_t))
        return -1;

    int total = 8 + len;
    uint8_t *msg = (uint8_t *)malloc((size_t)total);
    if (msg == NULL)
        return -1;

    int built = icmp_build_echo(ICMP_TYPE_ECHO_REQUEST, id, seq, data, len, msg, total);
    if (built < 0) {
        free(msg);
        return -1;
    }

    int ret = ipv4_tx_arp(interface, dst_ip_be, IP_PROTOCOL_ICMP, msg, built);
    free(msg);
    return ret;
}

int icmp_ipv4_rx(interface_def_t *interface, const uint8_t *src_mac, ipv4_t *packet,
                 int hdr_len, int icmp_len) {
    // Only handle datagrams addressed to this interface.
    if (packet->dst_ip != interface->ip)
        return 0;

    if (icmp_len < (int)sizeof(icmp_t))
        return 0;

    // The ICMP message begins after the IPv4 header (hdr_len, which accounts for
    // options when ihl > 5), not at a fixed offset. The caller has validated
    // that hdr_len + icmp_len lies within the received frame.
    icmp_t *icmp = (icmp_t *)((uint8_t *)packet + hdr_len);

    if (net_checksum16(icmp, icmp_len) != 0)
        return 0;  // corrupt ICMP message

    if (icmp->type != ICMP_TYPE_ECHO_REQUEST)
        return 0;

    // Build the echo reply: identical body (id/seq/data) with the type flipped
    // and the checksum recomputed.
    uint8_t *reply = (uint8_t *)malloc(icmp_len);
    if (reply == NULL)
        return -1;

    memcpy(reply, icmp, icmp_len);
    icmp_t *reply_icmp = (icmp_t *)reply;
    reply_icmp->type = ICMP_TYPE_ECHO_REPLY;
    reply_icmp->code = 0;
    reply_icmp->csum = 0;
    reply_icmp->csum = net_checksum16(reply, icmp_len);

    int ret = ipv4_tx(interface, packet->src_ip, src_mac, IP_PROTOCOL_ICMP, reply, icmp_len);

    free(reply);
    return ret;
}
