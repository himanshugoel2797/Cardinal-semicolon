// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINALSEMI_CORENETWORK_DHCP_H
#define CARDINALSEMI_CORENETWORK_DHCP_H

#include <stdint.h>
#include <stdbool.h>

#include "net_priv.h"

#define DHCP_CLIENT_PORT (68)
#define DHCP_SERVER_PORT (67)

#define DHCP_MAGIC_COOKIE (0x63825363u)
#define DHCP_FLAG_BROADCAST (0x8000u)

#define DHCP_BOOTREQUEST (1)
#define DHCP_BOOTREPLY (2)

// BOOTP fixed header including the 4-byte magic cookie; options follow.
#define DHCP_HDR_LEN (240)

#define DHCP_MSG_DISCOVER (1)
#define DHCP_MSG_OFFER (2)
#define DHCP_MSG_REQUEST (3)
#define DHCP_MSG_ACK (5)
#define DHCP_MSG_NAK (6)

#define DHCP_OPT_PAD (0)
#define DHCP_OPT_SUBNET (1)
#define DHCP_OPT_ROUTER (3)
#define DHCP_OPT_DNS (6)
#define DHCP_OPT_REQ_IP (50)
#define DHCP_OPT_LEASE (51)
#define DHCP_OPT_MSGTYPE (53)
#define DHCP_OPT_SERVER_ID (54)
#define DHCP_OPT_PARAM (55)
#define DHCP_OPT_END (255)

// Parsed DHCP reply. All IPv4 fields are network byte order; lease is seconds.
typedef struct {
    uint8_t msg_type;   // DHCP_MSG_* (0 = absent)
    uint32_t yiaddr;    // offered/assigned client address
    uint32_t server_id; // option 54 (0 = absent)
    uint32_t netmask;   // option 1
    uint32_t gateway;   // option 3
    uint32_t dns;       // option 6 (first server)
    uint32_t lease;     // option 51, seconds
} dhcp_parse_result_t;

// Pure packet builder: encode a DHCP message of `msg_type` for `mac`/`xid`
// into `out` (`out_cap` bytes). `ciaddr`, `req_ip` and `server_id` are optional
// (NULL to omit) network-order IPv4 pointers. `broadcast` sets the BOOTP
// broadcast flag. Returns the message length, or negative on bad args.
int dhcp_build(uint8_t msg_type, const uint8_t mac[6], uint32_t xid,
               const uint32_t *ciaddr, const uint32_t *req_ip,
               const uint32_t *server_id, bool broadcast,
               uint8_t *out, int out_cap);

// Pure reply parser: validate `pl` (len bytes) as a DHCP reply for `xid`/`mac`
// and extract the recognised options. Returns 0 on success (a message type was
// present), negative if malformed / not for us / no message type.
int dhcp_parse(const uint8_t *pl, int len, uint32_t xid, const uint8_t mac[6],
               dhcp_parse_result_t *out);

// Pure reply-expectation check used by the DHCP client RX path. `want_mask` is
// a bitmask of acceptable DHCP message types (bit N set for message type N).
// `expect_server_id` and `expect_yiaddr` are 0 when unconstrained. An ACK must
// carry exactly `expect_yiaddr` when `yiaddr_required` is set, or either 0 or
// `expect_yiaddr` otherwise (renewal). Returns true when the reply is acceptable.
bool dhcp_reply_matches(const dhcp_parse_result_t *r, uint8_t want_mask,
                        uint32_t expect_server_id, uint32_t expect_yiaddr,
                        bool yiaddr_required);

// True when the kernel command line requests DHCP ("cardinal.dhcp").
bool dhcp_enabled(void);

// Start the background DHCP client for `iface` (idempotent). Binds UDP port 68
// and drives DISCOVER/OFFER/REQUEST/ACK (and lease renewal) in a kernel task.
// Returns 0 if the client task was started (or already running), negative on
// failure.
int dhcp_start(interface_def_t *iface);

#endif
