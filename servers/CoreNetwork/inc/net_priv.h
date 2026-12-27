// Copyright (c) 2018 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINALSEMI_NET_PRIV_DRIV_H
#define CARDINALSEMI_NET_PRIV_DRIV_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <cardinal/local_spinlock.h>
#include "CoreNetwork/driver.h"

// Maximum Ethernet payload (IPv4 MTU) and the resulting maximum IPv4 payload.
#define ETHERNET_MTU (1500)

// Build an IPv4 address constant in on-wire (network) byte order, suitable for
// direct comparison against the src_ip/dst_ip fields of a received packet (which
// are read from the wire into a uint32_t on this little-endian host).
#define IPV4_ADDR(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

// Interfaces start unconfigured (ip = 0, configured = false) until the kernel
// command line explicitly requests an address with "cardinal.ip=A.B.C.D" or a
// DHCP lease with "cardinal.dhcp". There is deliberately no built-in fallback
// address: claiming a hardcoded LAN address risks colliding with a real host.

typedef struct interface_def {
    network_device_type_t type;
    network_device_desc_t device;
    uint8_t mac[6];
    uint32_t ip;       // IPv4 address, network byte order (see IPV4_ADDR)
    uint32_t netmask;  // subnet mask, network byte order
    uint32_t gateway;  // default gateway, network byte order (0 = none)
    uint32_t dns[2];   // DNS servers, network byte order (0 = unset)
    bool dhcp_bound;   // true once a DHCP lease has been applied
    bool configured;   // true once ip/netmask have been configured
    int config_lock;   // protects the address fields above (see interface_config_get)
    int idx;
} interface_def_t;

// Consistent snapshot of the mutable interface configuration. DHCP updates
// these fields from its background task while rx/tx paths read them, so readers
// take a short snapshot under the per-interface config lock instead of reading
// fields piecemeal.
typedef struct {
    uint32_t ip;
    uint32_t netmask;
    uint32_t gateway;
    uint32_t dns[2];
    bool configured;
    bool dhcp_bound;
} interface_config_t;

static inline void interface_config_get(interface_def_t *iface, interface_config_t *out) {
    if (out == NULL)
        return;
    out->ip = 0;
    out->netmask = 0;
    out->gateway = 0;
    out->dns[0] = 0;
    out->dns[1] = 0;
    out->configured = false;
    out->dhcp_bound = false;
    if (iface == NULL)
        return;

    local_spinlock_lock(&iface->config_lock);
    out->ip = iface->ip;
    out->netmask = iface->netmask;
    out->gateway = iface->gateway;
    out->dns[0] = iface->dns[0];
    out->dns[1] = iface->dns[1];
    out->configured = iface->configured;
    out->dhcp_bound = iface->dhcp_bound;
    local_spinlock_unlock(&iface->config_lock);
}

// An interface is usable for normal unicast traffic only once it has a
// non-zero configured address. ip == 0 is the unconfigured sentinel.
static inline bool interface_configured(interface_def_t *iface) {
    interface_config_t cfg;
    interface_config_get(iface, &cfg);
    return cfg.configured && cfg.ip != 0;
}


PRIVATE int ethernet_rx(interface_def_t *interface, void *packet, int len);

PRIVATE int wifi_rx(interface_def_t *interface, void *packet, int len);

// Frame `payload` in an ethernet header destined for `dst_mac` (6 bytes) with
// the given on-wire ethertype, and hand it to the interface's driver for
// transmission. Returns 0 on success, negative on failure.
PRIVATE int ethernet_tx(interface_def_t *interface, const uint8_t *dst_mac,
                        uint16_t ethertype_be, const void *payload, int len);

// Broadcast `packet` (an L3 payload) at L2 with the given on-wire ethertype.
// Used for broadcast protocols (e.g. ARP requests). Unicast L3 transmission
// goes through the per-protocol helpers (e.g. ipv4_tx).
int network_tx_packet(interface_def_t *interface, void *packet, int len, uint16_t protocol_type);

// Return true if `handle` is a live interface handle returned by
// network_register(). Used to validate opaque handles crossing IPC.
bool network_interface_is_valid(void *handle);

#endif
