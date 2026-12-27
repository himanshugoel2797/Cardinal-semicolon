/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>
#include <cardinal/local_spinlock.h>

#include "boot_information.h"
#include "SysTaskMgr/task.h"
#include "SysTimer/timer.h"

#include "dhcp.h"
#include "ip.h"
#include "udp.h"
#include "CoreNetwork/udp.h"
#include "checksum.h"

// --- Pure wire helpers -------------------------------------------------------

static void put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

int dhcp_build(uint8_t msg_type, const uint8_t mac[6], uint32_t xid,
               const uint32_t *ciaddr, const uint32_t *req_ip,
               const uint32_t *server_id, bool broadcast,
               uint8_t *out, int out_cap) {
    if (mac == NULL || out == NULL)
        return -1;

    int optlen = 3 + (req_ip != NULL ? 6 : 0) + (server_id != NULL ? 6 : 0) + 6 + 1;
    int total = DHCP_HDR_LEN + optlen;
    if (out_cap < total)
        return -1;

    memset(out, 0, (size_t)total);
    out[0] = DHCP_BOOTREQUEST;
    out[1] = 1;  // htype = ethernet
    out[2] = 6;  // hlen = 6
    put_be32(out + 4, xid);
    if (broadcast)
        put_be16(out + 10, DHCP_FLAG_BROADCAST);
    if (ciaddr != NULL)
        memcpy(out + 12, ciaddr, 4);
    memcpy(out + 28, mac, 6);  // chaddr (first 6 of 16 bytes; rest zero)
    put_be32(out + 236, DHCP_MAGIC_COOKIE);

    int o = DHCP_HDR_LEN;
    out[o++] = DHCP_OPT_MSGTYPE;
    out[o++] = 1;
    out[o++] = msg_type;
    if (req_ip != NULL) {
        out[o++] = DHCP_OPT_REQ_IP;
        out[o++] = 4;
        memcpy(out + o, req_ip, 4);
        o += 4;
    }
    if (server_id != NULL) {
        out[o++] = DHCP_OPT_SERVER_ID;
        out[o++] = 4;
        memcpy(out + o, server_id, 4);
        o += 4;
    }
    out[o++] = DHCP_OPT_PARAM;
    out[o++] = 4;
    out[o++] = DHCP_OPT_SUBNET;
    out[o++] = DHCP_OPT_ROUTER;
    out[o++] = DHCP_OPT_DNS;
    out[o++] = DHCP_OPT_LEASE;
    out[o++] = DHCP_OPT_END;
    return o;
}

int dhcp_parse(const uint8_t *pl, int len, uint32_t xid, const uint8_t mac[6],
               dhcp_parse_result_t *out) {
    if (pl == NULL || mac == NULL || out == NULL)
        return -1;
    if (len < DHCP_HDR_LEN)
        return -1;
    if (pl[0] != DHCP_BOOTREPLY)
        return -1;
    if (get_be32(pl + 236) != DHCP_MAGIC_COOKIE)
        return -1;
    if (get_be32(pl + 4) != xid)
        return -1;
    if (memcmp(pl + 28, mac, 6) != 0)
        return -1;

    dhcp_parse_result_t r;
    memset(&r, 0, sizeof(r));
    memcpy(&r.yiaddr, pl + 16, 4);

    int off = DHCP_HDR_LEN;
    while (off < len) {
        uint8_t code = pl[off];
        if (code == DHCP_OPT_END)
            break;
        if (code == DHCP_OPT_PAD) {
            off++;
            continue;
        }
        if (off + 1 >= len)
            break;  // missing length byte
        uint8_t l = pl[off + 1];
        if (off + 2 + (int)l > len)
            break;  // declared length runs past buffer
        const uint8_t *v = pl + off + 2;
        switch (code) {
        case DHCP_OPT_MSGTYPE:
            if (l >= 1)
                r.msg_type = v[0];
            break;
        case DHCP_OPT_SUBNET:
            if (l >= 4)
                memcpy(&r.netmask, v, 4);
            break;
        case DHCP_OPT_ROUTER:
            if (l >= 4)
                memcpy(&r.gateway, v, 4);
            break;
        case DHCP_OPT_DNS:
            if (l >= 4)
                memcpy(&r.dns, v, 4);
            break;
        case DHCP_OPT_LEASE:
            if (l >= 4)
                r.lease = get_be32(v);
            break;
        case DHCP_OPT_SERVER_ID:
            if (l >= 4)
                memcpy(&r.server_id, v, 4);
            break;
        default:
            break;
        }
        off += 2 + (int)l;
    }

    if (r.msg_type == 0)
        return -1;
    *out = r;
    return 0;
}

bool dhcp_reply_matches(const dhcp_parse_result_t *r, uint8_t want_mask,
                        uint32_t expect_server_id, uint32_t expect_yiaddr,
                        bool yiaddr_required) {
    if (r == NULL || r->msg_type == 0 || r->msg_type >= 8)
        return false;
    if ((want_mask & (uint8_t)(1u << r->msg_type)) == 0)
        return false;
    if (expect_server_id != 0 && r->server_id != expect_server_id)
        return false;
    if (r->msg_type == DHCP_MSG_ACK && expect_yiaddr != 0) {
        if (yiaddr_required) {
            if (r->yiaddr != expect_yiaddr)
                return false;
        } else if (r->yiaddr != 0 && r->yiaddr != expect_yiaddr) {
            return false;
        }
    }
    return true;
}

// --- Async DHCP client -------------------------------------------------------
//
// One independent client state/task per interface. Port 68 is a single global
// UDP binding (the stack dispatches by destination port), so the bound handler
// looks up the client whose interface matches the packet's interface handle.

#define DHCP_WANT_OFFER ((uint8_t)(1u << DHCP_MSG_OFFER))
#define DHCP_WANT_ACK_NAK \
    ((uint8_t)((1u << DHCP_MSG_ACK) | (1u << DHCP_MSG_NAK)))
// Clamp lease arithmetic so seconds->nanoseconds never overflows uint64_t.
#define DHCP_MAX_LEASE_SEC (30u * 24u * 3600u)

typedef struct dhcp_client {
    struct dhcp_client *next;
    interface_def_t *iface;
    int lock;
    uint32_t xid;
    uint8_t mac[6];
    uint8_t want_mask;          // bitmask of acceptable DHCP message types
    uint32_t expect_server_id;  // 0 = unconstrained
    uint32_t expect_yiaddr;     // 0 = unconstrained
    bool yiaddr_required;       // ACK must match expect_yiaddr exactly
    uint32_t expect_gen;        // bumped on every expectation change
    bool have;
    dhcp_parse_result_t res;
    uint8_t src_mac[6];
    int refs;                   // in-flight RX handler references (g_clients_lock)
    bool listed;                // linked in g_clients (g_clients_lock)
} dhcp_client_t;

static dhcp_client_t *g_clients = NULL;
static int g_clients_lock = 0;
static bool g_port_bound = false;

static uint64_t dhcp_now_ns(void) {
    uint64_t t = timer_timestamp_ns();
    return t == TIMER_NO_COUNTER ? 0 : t;
}

static void dhcp_sleep_ns(uint64_t ns) {
    if (ns == 0)
        return;
    task_sleep(task_current(), ns);
}

static void dhcp_sleep_ms(uint64_t ms) {
    dhcp_sleep_ns(ms * 1000000ull);
}

static uint32_t dhcp_next_xid(const uint8_t mac[6]) {
    static uint32_t ctr;
    static int lock = 0;
    local_spinlock_lock(&lock);
    ctr++;
    uint32_t c = ctr;
    local_spinlock_unlock(&lock);
    uint32_t base = ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) |
                    ((uint32_t)mac[4] << 8) | (uint32_t)mac[5];
    return base ^ (c * 2654435761u);
}

static void dhcp_set_expect(dhcp_client_t *cl, uint32_t xid,
                            const uint8_t mac[6], uint8_t want_mask,
                            uint32_t expect_server_id, uint32_t expect_yiaddr,
                            bool yiaddr_required) {
    local_spinlock_lock(&cl->lock);
    cl->xid = xid;
    memcpy(cl->mac, mac, 6);
    cl->want_mask = want_mask;
    cl->expect_server_id = expect_server_id;
    cl->expect_yiaddr = expect_yiaddr;
    cl->yiaddr_required = yiaddr_required;
    cl->expect_gen++;
    cl->have = false;
    local_spinlock_unlock(&cl->lock);
}

static bool dhcp_take_result(dhcp_client_t *cl, dhcp_parse_result_t *out,
                             uint8_t mac_out[6]) {
    bool got = false;
    local_spinlock_lock(&cl->lock);
    if (cl->have) {
        *out = cl->res;
        if (mac_out != NULL)
            memcpy(mac_out, cl->src_mac, 6);
        cl->have = false;
        got = true;
    }
    local_spinlock_unlock(&cl->lock);
    return got;
}

// Acquire a reference to the client for `iface`. The RX handler holds this
// reference until it finishes, so a failed dhcp_start() can unlink and free the
// client without racing an in-flight handler.
static dhcp_client_t *dhcp_client_get(interface_def_t *iface) {
    dhcp_client_t *found = NULL;
    local_spinlock_lock(&g_clients_lock);
    for (dhcp_client_t *c = g_clients; c != NULL; c = c->next) {
        if (c->listed && c->iface == iface) {
            c->refs++;
            found = c;
            break;
        }
    }
    local_spinlock_unlock(&g_clients_lock);
    return found;
}

static void dhcp_client_put(dhcp_client_t *cl) {
    if (cl == NULL)
        return;
    bool do_free = false;
    local_spinlock_lock(&g_clients_lock);
    if (cl->refs > 0)
        cl->refs--;
    if (cl->refs == 0 && !cl->listed)
        do_free = true;
    local_spinlock_unlock(&g_clients_lock);
    if (do_free)
        free(cl);
}

static void dhcp_rx_handler(void *ctx, void *iface, uint32_t src_ip,
                            const uint8_t *src_mac, uint16_t src_port,
                            uint16_t dst_port, const void *payload, int len) {
    (void)ctx;
    (void)src_ip;
    (void)dst_port;
    if (src_port != DHCP_SERVER_PORT)
        return;
    if (payload == NULL || len <= 0)
        return;

    // DHCP port 68 is shared by every interface; attribute the reply to the
    // client whose interface received it.
    dhcp_client_t *cl = dhcp_client_get((interface_def_t *)iface);
    if (cl == NULL)
        return;

    uint32_t xid;
    uint8_t mac[6];
    uint8_t want_mask;
    uint32_t expect_server_id, expect_yiaddr, gen;
    bool yiaddr_required;
    local_spinlock_lock(&cl->lock);
    xid = cl->xid;
    memcpy(mac, cl->mac, 6);
    want_mask = cl->want_mask;
    expect_server_id = cl->expect_server_id;
    expect_yiaddr = cl->expect_yiaddr;
    yiaddr_required = cl->yiaddr_required;
    gen = cl->expect_gen;
    local_spinlock_unlock(&cl->lock);

    if (want_mask == 0) {
        dhcp_client_put(cl);
        return;
    }

    dhcp_parse_result_t r;
    if (dhcp_parse((const uint8_t *)payload, len, xid, mac, &r) != 0 ||
        !dhcp_reply_matches(&r, want_mask, expect_server_id, expect_yiaddr,
                            yiaddr_required)) {
        dhcp_client_put(cl);
        return;
    }

    // Re-check the expectation generation before storing: the task may have
    // moved on to a new xid/request while we were parsing this packet.
    local_spinlock_lock(&cl->lock);
    if (cl->expect_gen == gen && cl->xid == xid) {
        cl->res = r;
        if (src_mac != NULL)
            memcpy(cl->src_mac, src_mac, 6);
        else
            memset(cl->src_mac, 0, 6);
        cl->have = true;
    }
    local_spinlock_unlock(&cl->lock);
    dhcp_client_put(cl);
}

static int dhcp_send_udp(interface_def_t *iface, uint32_t src_ip, uint32_t dst_ip,
                         const uint8_t *dst_mac, const void *payload, int len) {
    if (iface == NULL || dst_mac == NULL || payload == NULL || len < 0)
        return -1;
    if (len > 65535 - (int)sizeof(udp_t))
        return -1;

    int seg_len = (int)sizeof(udp_t) + len;
    uint8_t *seg = (uint8_t *)malloc((size_t)seg_len);
    if (seg == NULL)
        return -1;

    udp_t *udp = (udp_t *)seg;
    udp->src_port = TO_BE_FRM_LE_16(DHCP_CLIENT_PORT);
    udp->dst_port = TO_BE_FRM_LE_16(DHCP_SERVER_PORT);
    udp->len = TO_BE_FRM_LE_16((uint16_t)seg_len);
    udp->csum = 0;
    memcpy(udp->body, payload, (size_t)len);

    uint8_t ph[12];
    memcpy(ph + 0, &src_ip, 4);
    memcpy(ph + 4, &dst_ip, 4);
    ph[8] = 0;
    ph[9] = IP_PROTOCOL_UDP;
    memcpy(ph + 10, &udp->len, 2);
    uint32_t sum = net_csum_acc(0, ph, sizeof(ph));
    sum = net_csum_acc(sum, seg, seg_len);
    uint16_t csum = net_csum_fold(sum);
    udp->csum = (csum == 0) ? 0xFFFF : csum;

    int ret = ipv4_tx_raw(iface, src_ip, dst_ip, dst_mac, IP_PROTOCOL_UDP, seg, seg_len);
    free(seg);
    return ret;
}

static bool dhcp_wait_reply(dhcp_client_t *cl, uint64_t timeout_ns,
                            dhcp_parse_result_t *out, uint8_t mac_out[6]) {
    uint64_t start = dhcp_now_ns();
    bool timed = start != 0;
    int max_iters = (int)(timeout_ns / MS(20)) + 1;
    for (int i = 0; i < max_iters; i++) {
        if (dhcp_take_result(cl, out, mac_out))
            return true;
        if (timed) {
            uint64_t now = dhcp_now_ns();
            if (now == 0 || now - start >= timeout_ns)
                break;
        }
        dhcp_sleep_ms(20);
    }
    return dhcp_take_result(cl, out, mac_out);
}

static int dhcp_exchange(dhcp_client_t *cl, uint32_t xid, uint8_t msg_type,
                         const uint32_t *ciaddr, const uint32_t *req_ip,
                         const uint32_t *server_id, bool broadcast,
                         uint32_t src_ip, uint32_t dst_ip, const uint8_t *dst_mac,
                         uint8_t want_mask, uint32_t expect_server_id,
                         uint32_t expect_yiaddr, bool yiaddr_required,
                         dhcp_parse_result_t *out, uint8_t server_mac[6]) {
    interface_def_t *iface = cl->iface;
    uint8_t buf[576];
    int len = dhcp_build(msg_type, iface->mac, xid, ciaddr, req_ip, server_id,
                         broadcast, buf, (int)sizeof(buf));
    if (len < 0)
        return -1;

    for (int t = 0; t < 5; t++) {
        dhcp_set_expect(cl, xid, iface->mac, want_mask, expect_server_id,
                        expect_yiaddr, yiaddr_required);
        if (dhcp_send_udp(iface, src_ip, dst_ip, dst_mac, buf, len) == 0) {
            uint64_t timeout = SEC(1) << (t > 3 ? 3 : t);
            if (dhcp_wait_reply(cl, timeout, out, server_mac))
                return 0;
        }
    }
    return -1;
}

static void dhcp_apply_lease(interface_def_t *iface, const dhcp_parse_result_t *ack,
                             bool renew) {
    local_spinlock_lock(&iface->config_lock);
    uint32_t new_ip = ack->yiaddr != 0 ? ack->yiaddr : iface->ip;
    if (new_ip == 0) {
        // Never mark an interface configured/bound with the 0.0.0.0 sentinel.
        iface->ip = 0;
        iface->dhcp_bound = false;
        iface->configured = false;
        local_spinlock_unlock(&iface->config_lock);
        return;
    }

    iface->ip = new_ip;
    if (ack->netmask != 0)
        iface->netmask = ack->netmask;
    else if (!renew)
        iface->netmask = IPV4_ADDR(255, 255, 255, 0);

    if (ack->gateway != 0)
        iface->gateway = ack->gateway;
    else if (!renew)
        iface->gateway = 0;

    if (ack->dns != 0) {
        iface->dns[0] = ack->dns;
        iface->dns[1] = 0;
    } else if (!renew) {
        iface->dns[0] = 0;
        iface->dns[1] = 0;
    }

    iface->dhcp_bound = true;
    iface->configured = true;
    local_spinlock_unlock(&iface->config_lock);
}

// Drop the DHCP-assigned configuration when a lease is lost so the interface
// becomes unconfigured (and the stack stops sourcing traffic from a stale
// address) until a fresh DISCOVER/REQUEST succeeds.
static void dhcp_clear_lease(interface_def_t *iface) {
    local_spinlock_lock(&iface->config_lock);
    iface->ip = 0;
    iface->netmask = IPV4_ADDR(255, 255, 255, 0);
    iface->gateway = 0;
    iface->dns[0] = 0;
    iface->dns[1] = 0;
    iface->dhcp_bound = false;
    iface->configured = false;
    local_spinlock_unlock(&iface->config_lock);
}

static void dhcp_print_ip(uint32_t ip) {
    const uint8_t *b = (const uint8_t *)&ip;
    char tmp[8];
    for (int i = 0; i < 4; i++) {
        if (i > 0)
            DEBUG_PRINT(".");
        DEBUG_PRINT(itoa((int)b[i], tmp, 10));
    }
}

static void dhcp_log_bound(interface_def_t *iface, const dhcp_parse_result_t *ack,
                           uint32_t lease) {
    interface_config_t cfg;
    interface_config_get(iface, &cfg);
    char tmp[16];
    DEBUG_PRINT("[CoreNetwork] DHCP bound ip=");
    dhcp_print_ip(cfg.ip);
    DEBUG_PRINT(" gw=");
    dhcp_print_ip(cfg.gateway);
    DEBUG_PRINT(" mask=");
    dhcp_print_ip(cfg.netmask);
    DEBUG_PRINT(" lease=");
    DEBUG_PRINT(itoa((int)lease, tmp, 10));
    DEBUG_PRINT("\r\n");
    (void)ack;
}

static bool dhcp_mac_is_zero(const uint8_t mac[6]) {
    for (int i = 0; i < 6; i++)
        if (mac[i] != 0)
            return false;
    return true;
}

static void dhcp_idle(dhcp_client_t *cl, uint64_t ns) {
    local_spinlock_lock(&cl->lock);
    cl->have = false;
    local_spinlock_unlock(&cl->lock);
    dhcp_sleep_ns(ns);
}

static void dhcp_task(void *arg) {
    dhcp_client_t *cl = (dhcp_client_t *)arg;
    if (cl == NULL || cl->iface == NULL)
        return;
    interface_def_t *iface = cl->iface;

    static const uint8_t bcast_mac[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    uint32_t bcast_ip = IPV4_ADDR(255, 255, 255, 255);
    uint32_t zero_ip = 0;

    for (;;) {
        uint32_t xid = dhcp_next_xid(iface->mac);
        dhcp_parse_result_t offer;
        uint8_t offer_mac[6];
        if (dhcp_exchange(cl, xid, DHCP_MSG_DISCOVER, NULL, NULL, NULL, true,
                          zero_ip, bcast_ip, bcast_mac, DHCP_WANT_OFFER, 0, 0,
                          false, &offer, offer_mac) != 0 ||
            offer.yiaddr == 0) {
            dhcp_sleep_ms(5000);
            continue;
        }

        dhcp_parse_result_t ack;
        uint8_t ack_mac[6];
        if (dhcp_exchange(cl, xid, DHCP_MSG_REQUEST, NULL, &offer.yiaddr,
                          offer.server_id != 0 ? &offer.server_id : NULL, true,
                          zero_ip, bcast_ip, bcast_mac, DHCP_WANT_ACK_NAK,
                          offer.server_id, offer.yiaddr, true, &ack,
                          ack_mac) != 0 ||
            ack.msg_type != DHCP_MSG_ACK || ack.yiaddr == 0) {
            dhcp_clear_lease(iface);
            dhcp_sleep_ms(2000);
            continue;
        }

        dhcp_apply_lease(iface, &ack, false);
        uint32_t lease = ack.lease != 0 ? ack.lease : 3600;
        if (lease > DHCP_MAX_LEASE_SEC)
            lease = DHCP_MAX_LEASE_SEC;
        uint32_t sid = ack.server_id != 0 ? ack.server_id : offer.server_id;
        uint8_t renew_mac[6];
        memcpy(renew_mac, ack_mac, 6);
        if (dhcp_mac_is_zero(renew_mac))
            memcpy(renew_mac, offer_mac, 6);
        dhcp_log_bound(iface, &ack, lease);

        uint64_t lease_now = dhcp_now_ns();
        uint64_t lease_expiry_ns =
            lease_now != 0
                ? lease_now + (uint64_t)lease * 1000000000ull
                : 0;

        // Renew at T1 = lease/2; on NAK/timeout/expiry fall back to DISCOVER.
        for (;;) {
            uint64_t half = (uint64_t)lease / 2;
            if (half == 0)
                half = 1;
            uint64_t wait_s = half;
            if (lease_expiry_ns != 0) {
                uint64_t now0 = dhcp_now_ns();
                if (now0 == 0 || now0 >= lease_expiry_ns) {
                    dhcp_clear_lease(iface);
                    break;
                }
                uint64_t remaining_ns = lease_expiry_ns - now0;
                if (wait_s * 1000000000ull > remaining_ns)
                    wait_s = remaining_ns / 1000000000ull;
            }
            dhcp_idle(cl, wait_s * 1000000000ull);
            if (lease_expiry_ns != 0) {
                uint64_t now1 = dhcp_now_ns();
                if (now1 == 0 || now1 >= lease_expiry_ns) {
                    dhcp_clear_lease(iface);
                    break;
                }
            }

            uint32_t rxid = dhcp_next_xid(iface->mac);
            interface_config_t cfg;
            interface_config_get(iface, &cfg);
            uint32_t ciaddr = cfg.ip;
            if (ciaddr == 0) {
                dhcp_clear_lease(iface);
                break;
            }
            bool renew_bcast = (sid == 0) || dhcp_mac_is_zero(renew_mac);
            uint32_t dst_ip = renew_bcast ? bcast_ip : sid;
            const uint8_t *dst_mac = renew_bcast ? bcast_mac : renew_mac;

            dhcp_parse_result_t rack;
            uint8_t rmac[6];
            if (dhcp_exchange(cl, rxid, DHCP_MSG_REQUEST, &ciaddr, NULL, NULL,
                              renew_bcast, ciaddr, dst_ip, dst_mac,
                              DHCP_WANT_ACK_NAK, sid, ciaddr, false, &rack,
                              rmac) != 0 ||
                rack.msg_type == DHCP_MSG_NAK ||
                rack.msg_type != DHCP_MSG_ACK) {
                dhcp_clear_lease(iface);
                break;  // lease lost -> re-DISCOVER
            }
            if (lease_expiry_ns != 0) {
                uint64_t now2 = dhcp_now_ns();
                if (now2 == 0 || now2 >= lease_expiry_ns) {
                    dhcp_clear_lease(iface);
                    break;
                }
            }
            if (rack.yiaddr == 0)
                rack.yiaddr = ciaddr;
            dhcp_apply_lease(iface, &rack, true);
            if (rack.lease != 0) {
                lease = rack.lease;
                if (lease > DHCP_MAX_LEASE_SEC)
                    lease = DHCP_MAX_LEASE_SEC;
            }
            if (rack.server_id != 0)
                sid = rack.server_id;
            if (!dhcp_mac_is_zero(rmac))
                memcpy(renew_mac, rmac, 6);
            lease_now = dhcp_now_ns();
            lease_expiry_ns =
                lease_now != 0
                    ? lease_now + (uint64_t)lease * 1000000000ull
                    : 0;
            dhcp_log_bound(iface, &rack, lease);
        }
    }
}

bool dhcp_enabled(void) {
    CardinalBootInfo *bi = GetBootInfo();
    if (bi == NULL)
        return false;
    return strstr(bi->Cmdline, "cardinal.dhcp") != NULL;
}

int dhcp_start(interface_def_t *iface) {
    if (iface == NULL)
        return -1;

    // Allocate before taking the list lock so a malloc failure can never leave
    // the shared UDP port bound with no client.
    dhcp_client_t *cl = (dhcp_client_t *)malloc(sizeof(dhcp_client_t));
    if (cl == NULL)
        return -1;
    memset(cl, 0, sizeof(*cl));
    cl->iface = iface;
    memcpy(cl->mac, iface->mac, 6);
    cl->lock = 0;

    local_spinlock_lock(&g_clients_lock);
    for (dhcp_client_t *c = g_clients; c != NULL; c = c->next) {
        if (c->listed && c->iface == iface) {
            local_spinlock_unlock(&g_clients_lock);
            free(cl);
            return 0;  // already running (or being started) for this interface
        }
    }
    if (!g_port_bound) {
        if (udp_bind(DHCP_CLIENT_PORT, dhcp_rx_handler, NULL) != 0) {
            local_spinlock_unlock(&g_clients_lock);
            free(cl);
            return -1;
        }
        g_port_bound = true;
    }
    // Reserve the client entry before releasing the lock so concurrent starts
    // for the same interface cannot create duplicates.
    cl->listed = true;
    cl->refs = 0;
    cl->next = g_clients;
    g_clients = cl;
    local_spinlock_unlock(&g_clients_lock);

    cs_id pid = 0;
    cs_error err = task_create_kernel("corenetwork_dhcp", task_permissions_kernel, &pid);
    if (err == CS_OK)
        err = task_start_kernel(pid, dhcp_task, cl);

    if (err != CS_OK) {
        // Unlink the failed client. An in-flight RX handler may still hold a
        // reference; the last dhcp_client_put() frees it in that case.
        bool no_clients = false;
        bool free_now = false;
        local_spinlock_lock(&g_clients_lock);
        dhcp_client_t **pp = &g_clients;
        while (*pp != NULL) {
            if (*pp == cl) {
                *pp = cl->next;
                break;
            }
            pp = &(*pp)->next;
        }
        cl->listed = false;
        free_now = (cl->refs == 0);
        if (g_clients == NULL) {
            no_clients = true;
            g_port_bound = false;
        }
        local_spinlock_unlock(&g_clients_lock);
        if (no_clients)
            udp_unbind(DHCP_CLIENT_PORT);
        if (free_now)
            free(cl);
        return -1;
    }
    return 0;
}
