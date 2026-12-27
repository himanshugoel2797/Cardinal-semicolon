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

// Parse an explicit IPv4 address from the kernel command line
// ("cardinal.ip=A.B.C.D"). Returns true and writes the address (network byte
// order) only for a complete, valid dotted quad; returns false if the option is
// absent or malformed. Interfaces with no explicit address and no DHCP request
// are left unconfigured (ip = 0) rather than falling back to a hardcoded LAN
// address.
static bool resolve_interface_ip(uint32_t *ip_out) {
    if (ip_out == NULL)
        return false;
    CardinalBootInfo *bi = GetBootInfo();
    if (bi == NULL)
        return false;

    const char *s = strstr(bi->Cmdline, "cardinal.ip=");
    if (s == NULL)
        return false;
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
            return false;  // not a valid octet -> reject the whole quad
        oct[n++] = v;
        if (n < 4) {
            if (*s != '.')
                break;  // malformed -> reject the whole thing
            s++;
        }
    }
    if (n != 4)
        return false;  // not a complete dotted quad
    uint32_t ip = IPV4_ADDR(oct[0], oct[1], oct[2], oct[3]);
    if (ip == 0)
        return false;  // 0.0.0.0 is the unconfigured sentinel, not a host address
    *ip_out = ip;
    return true;
}

list_t dev_list;
static int dev_list_lock = 0;

list_t interface_list;
static int interface_list_lock = 0;

int devIDs[network_device_type_count];

int network_register(network_device_desc_t *desc, void **network_handle)
{
    if (desc == NULL || network_handle == NULL)
        return -1;
    *network_handle = NULL;

    network_device_type_t devType;
    uint8_t mac[6];

    local_spinlock_lock(&dev_list_lock);
    local_spinlock_lock(&desc->lock);
    {
        devType = desc->type;
        if ((unsigned)devType >= (unsigned)network_device_type_count) {
            local_spinlock_unlock(&desc->lock);
            local_spinlock_unlock(&dev_list_lock);
            return -1;
        }
        for (int i = 0; i < 6; i++)
            mac[i] = desc->mac[i];

        if (list_append(&dev_list, desc) != list_error_none) {
            local_spinlock_unlock(&desc->lock);
            local_spinlock_unlock(&dev_list_lock);
            return -1;
        }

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
            local_spinlock_lock(&dev_list_lock);
            list_remove_value(&dev_list, desc);
            local_spinlock_unlock(&dev_list_lock);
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
        def->config_lock = 0;
        uint32_t explicit_ip = 0;
        if (use_dhcp) {
            def->ip = 0;  // DHCP client will configure the address
            def->configured = false;
        } else if (resolve_interface_ip(&explicit_ip)) {
            def->ip = explicit_ip;
            def->configured = true;
        } else {
            def->ip = 0;  // no cardinal.ip= and no DHCP -> stay unconfigured
            def->configured = false;
        }
        for (int i = 0; i < 6; i++)
            def->mac[i] = mac[i];

        if (list_append(&interface_list, def) != list_error_none) {
            devIDs[def->type]--;
            local_spinlock_unlock(&interface_list_lock);
            local_spinlock_lock(&dev_list_lock);
            list_remove_value(&dev_list, desc);
            local_spinlock_unlock(&dev_list_lock);
            free(def);
            return -1;
        }
        *network_handle = def;
    }
    local_spinlock_unlock(&interface_list_lock);

    if (use_dhcp && def != NULL) {
        if (dhcp_start(def) != 0) {
            DEBUG_PRINT("[CoreNetwork] DHCP client start failed\r\n");
            // Roll back the registration so the caller sees a clean failure.
            local_spinlock_lock(&interface_list_lock);
            list_remove_value(&interface_list, def);
            devIDs[def->type]--;
            local_spinlock_unlock(&interface_list_lock);
            local_spinlock_lock(&dev_list_lock);
            list_remove_value(&dev_list, desc);
            local_spinlock_unlock(&dev_list_lock);
            *network_handle = NULL;
            free(def);
            return -1;
        }
    }

    return 0;
}

bool network_interface_is_valid(void *handle) {
    if (handle == NULL)
        return false;
    bool found = false;
    local_spinlock_lock(&interface_list_lock);
    uint64_t n = list_len(&interface_list);
    for (uint64_t i = 0; i < n; i++) {
        if (list_at(&interface_list, i) == handle) {
            found = true;
            break;
        }
    }
    local_spinlock_unlock(&interface_list_lock);
    return found;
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