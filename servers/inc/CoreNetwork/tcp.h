// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_SEMI_CORENETWORK_TCP_API_H
#define CARDINAL_SEMI_CORENETWORK_TCP_API_H

#include <stdint.h>
#include <types.h>

#include "CoreNetwork/driver.h"

// Opaque interface handle; the full definition is private to CoreNetwork
// (servers/CoreNetwork/inc/net_priv.h). Public callers only pass it through.
typedef struct interface_def interface_def_t;

// Public TCP API exported by CoreNetwork. Connections are event-driven: the
// owner supplies a callback and receives CONNECTED/ACCEPTED/DATA/CLOSED/ERROR
// notifications as segments are processed in the receive path or from
// tcp_tick(). Received bytes are queued per connection and drained with
// tcp_recv() from the callback (or later). Outbound data is queued with
// tcp_send() and segmented/retransmitted by the stack.
//
// Threading: the stack serialises its tables with an internal lock and invokes
// callbacks with that lock released, so callbacks may call tcp_send(),
// tcp_recv(), tcp_close(), or tcp_connect()/tcp_listen() safely.

typedef struct tcp_conn tcp_conn_t;

typedef enum {
    TCP_EVENT_CONNECTED = 1,  // active open completed (SYN-ACK received)
    TCP_EVENT_ACCEPTED = 2,   // passive open completed (final ACK received);
                              // `conn` is the new connection, not the listener
    TCP_EVENT_DATA = 3,       // readable bytes queued; call tcp_recv()
    TCP_EVENT_CLOSED = 4,     // peer sent FIN (graceful close), or our close
                              // handshake completed
    TCP_EVENT_ERROR = 5,      // RST received / connection aborted
} tcp_event_t;

typedef void (*tcp_event_fn)(void *ctx, tcp_conn_t *conn, int event);

// Initialise/reset all TCP state (connection and listener tables, buffers).
// Must be called once during CoreNetwork startup (and may be called by tests).
void tcp_init(void);

// Passive open: listen on `port` (host byte order) on `iface`. Returns a
// listener handle (usable only with tcp_close to stop listening) or NULL on bad
// args / duplicate binding / table full. Accepted connections deliver ACCEPTED
// and subsequent events to `cb(ctx, conn, event)`.
tcp_conn_t *tcp_listen(interface_def_t *iface, uint16_t port,
                       tcp_event_fn cb, void *ctx);

// Active open: connect to `dst_ip_be` (network byte order):`dst_port` (host
// byte order) over `iface`. Returns a connection handle or NULL on bad args /
// table full. CONNECTED fires once the SYN-ACK handshake completes.
tcp_conn_t *tcp_connect(interface_def_t *iface, uint32_t dst_ip_be,
                        uint16_t dst_port, tcp_event_fn cb, void *ctx);

// Queue `len` bytes for transmission on an ESTABLISHED or CLOSE_WAIT
// connection. Returns 0 if accepted, -1 on bad args / wrong state / send
// buffer full.
int tcp_send(tcp_conn_t *conn, const void *data, int len);

// Drain up to `len` received bytes into `buf`. Returns the byte count copied
// (0 if none), or -1 on bad args / invalid connection.
int tcp_recv(tcp_conn_t *conn, void *buf, int len);

// Begin an orderly close (FIN) on a connection, or stop listening on a
// listener handle. Returns 0 on success, -1 on bad args.
int tcp_close(tcp_conn_t *conn);

// Drive retransmission and TIME-WAIT timers. Safe to call from a periodic task
// or timer callback (the stack does not spawn its own task; callers should
// invoke this roughly every 100 ms).
void tcp_tick(void);

#endif
