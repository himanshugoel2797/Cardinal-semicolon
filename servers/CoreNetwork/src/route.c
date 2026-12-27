/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdint.h>
#include <stddef.h>

#include "ip.h"
#include "net_priv.h"

// A host route for a single interface: destinations on the directly-connected
// subnet are resolved directly, everything else goes via the configured
// gateway. (Longest-prefix multi-homed routing can grow on top of this.)
uint32_t route_next_hop(interface_def_t *interface, uint32_t dst_ip_be) {
    if (interface == NULL)
        return 0;

    uint32_t mask = interface->netmask;
    if (mask != 0 && (dst_ip_be & mask) == (interface->ip & mask))
        return dst_ip_be;

    return interface->gateway;
}
