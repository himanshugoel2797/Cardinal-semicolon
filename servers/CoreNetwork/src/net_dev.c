/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdlist.h>
#include <cardinal/local_spinlock.h>

#include "boot_information.h"
#include "net_priv.h"
#include "CoreNetwork/driver.h"
#include "dhcp.h"

// Pick the IPv4 address to assign a freshly-registered interface. If the kernel
// command line carries "cardinal.ip=A.B.C.D", parse and use that; otherwise fall
// back to NET_DEFAULT_IPV4. This is a small stepping stone toward DHCP/per-
// interface configuration -- and it lets a QEMU run override the build-time
// default (e.g. cardinal.ip=10.0.2.15 for slirp) without a rebuild.
static uint32_t resolve_interface_ip(void) {
    CardinalBootInfo *bi = GetBootInfo();
    if (bi == NULL)
        return NET_DEFAULT_IPV4;

    const char *s = strstr(bi->Cmdline, "cardinal.ip=");
    if (s == NULL)
        return NET_DEFAULT_IPV4;
    s += sizeof("cardinal.ip=") - 1;

    uint32_t oct[4] = {0, 0, 0, 0};
    int n = 0;
    while (n < 4) {
        if (*s < '0' || *s > '9')
            break;  // each octet must start with a digit
        uint32_t v = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 3) {
            v = v * 10 + (uint32_t)(*s - '0');
            s++;
            digits++;
        }
        if (v > 255)
            return NET_DEFAULT_IPV4;  // not a valid octet -> reject the whole quad
        oct[n++] = v;
        if (n < 4) {
            if (*s != '.')
                break;  // malformed -> reject the whole thing
            s++;
        }
    }
    if (n != 4)
        return NET_DEFAULT_IPV4;  // not a complete dotted quad
    return IPV4_ADDR(oct[0], oct[1], oct[2], oct[3]);
}

list_t dev_list;
static int dev_list_lock = 0;

list_t interface_list;
static int interface_list_lock = 0;

int devIDs[network_device_type_count];

int network_register(network_device_desc_t *desc, void **network_handle)
{

    network_device_type_t devType;
    uint8_t mac[6];

    local_spinlock_lock(&dev_list_lock);
    local_spinlock_lock(&desc->lock);
    {
        list_append(&dev_list, desc);

        devType = desc->type;
        for (int i = 0; i < 6; i++)
            mac[i] = desc->mac[i];

        DEBUG_PRINT("[CoreNetwork] Registered Device: ");
        DEBUG_PRINT(desc->name);
        DEBUG_PRINT("\r\n");
    }
    local_spinlock_unlock(&desc->lock);
    local_spinlock_unlock(&dev_list_lock);

    bool use_dhcp = dhcp_enabled();
    interface_def_t *def = NULL;

    local_spinlock_lock(&interface_list_lock);
    {
        def = (interface_def_t *)malloc(sizeof(interface_def_t));
        if (def == NULL) {
            local_spinlock_unlock(&interface_list_lock);
            return -1;
        }
        def->type = devType;
        def->device = *desc;
        def->idx = devIDs[def->type]++;
        def->netmask = IPV4_ADDR(255, 255, 255, 0);
        def->gateway = 0;
        def->dns[0] = 0;
        def->dns[1] = 0;
        def->dhcp_bound = false;
        if (use_dhcp) {
            def->ip = 0;  // DHCP client will configure the address
            def->configured = false;
        } else {
            def->ip = resolve_interface_ip();
            def->configured = true;
        }
        for (int i = 0; i < 6; i++)
            def->mac[i] = mac[i];

        *network_handle = def;

        list_append(&interface_list, def);
    }
    local_spinlock_unlock(&interface_list_lock);

    if (use_dhcp && def != NULL) {
        if (dhcp_start(def) != 0)
            DEBUG_PRINT("[CoreNetwork] DHCP client start failed\r\n");
    }

    return 0;
}

//Can be called from any thread, make sure it's thread safe
int network_rx_packet(void *interface_handle, void *packet, int len)
{
    interface_def_t *def = (interface_def_t *)interface_handle;

    //Process this packet
    switch (def->type)
    {
    case network_device_type_ethernet:
        return ethernet_rx(def, packet, len);
    case network_device_type_wifi:
        return wifi_rx(def, packet, len);
    default:
        DEBUG_PRINT("[CoreNetwork] Network RX device type unknown.\r\n");
        return -1;
    }

    return 0;
}

// Broadcast an L3 payload at L2 with the given on-wire ethertype. Used by
// broadcast protocols (e.g. ARP requests); unicast L3 transmission goes through
// the per-protocol helpers (ipv4_tx). The richer tx path -- per-device queues, a
// tx thread, and outbound ARP resolution with packet hold/retry -- is a deferred
// design decision (see notes/servers/CoreNetwork.md).
int network_tx_packet(interface_def_t *interface, void *packet, int len, uint16_t protocol_type)
{
    static const uint8_t broadcast_mac[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

    if (interface->type != network_device_type_ethernet)
        return -1;

    return ethernet_tx(interface, broadcast_mac, protocol_type, packet, len);
}