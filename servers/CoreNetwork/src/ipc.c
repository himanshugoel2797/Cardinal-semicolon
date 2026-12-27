// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT
//
// CoreNetwork's SysIPC dispatch handlers. The public wire types, opcode
// constants, client stubs and the dispatch table are generated from
// servers/inc/CoreNetwork/corenetwork.iface by tools/dispatchgen.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <cardinal/cs_error.h>

#include "SysIPC/ipc.h"
#include "corenetwork_iface.h"
#include "net_priv.h"
#include "CoreNetwork/udp.h"

cs_error corenetwork_handle_udp_send(void *ctx, const corenetwork_udp_send_req_t *req,
                                     corenetwork_udp_send_rep_t *rep) {
    (void)ctx;
    if (req == NULL || rep == NULL)
        return CS_INVALIDARG;
    if (req->payload_len > sizeof(req->payload))
        return CS_INVALIDARG;

    // Stage 1: `iface` is the in-kernel interface handle carried opaquely.
    // Validate it against the registered interface list so a client cannot
    // smuggle an arbitrary pointer into udp_send_to(). Stage 3 replaces this
    // with a capability handle granted to the client.
    void *iface = (void *)(uintptr_t)req->iface;
    if (!network_interface_is_valid(iface))
        return CS_INVALIDARG;
    int ret = udp_send_to(iface, req->dst_ip, req->dst_mac,
                          req->src_port, req->dst_port, req->payload,
                          (int)req->payload_len);
    rep->status = (int32_t)ret;
    return CS_OK;
}

cs_error corenetwork_handle_ping(void *ctx, const corenetwork_ping_req_t *req,
                                 corenetwork_ping_rep_t *rep) {
    (void)ctx;
    (void)req;
    if (rep == NULL)
        return CS_INVALIDARG;
    rep->version = 1;
    return CS_OK;
}

cs_error corenetwork_ipc_init(void) {
    ipc_cap_t cap = IPC_CAP_INVALID;
    return ipc_endpoint_create("corenetwork", corenetwork_dispatch,
                               CORENETWORK_DISPATCH_COUNT, NULL, &cap);
}
