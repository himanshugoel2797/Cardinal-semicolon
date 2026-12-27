/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 * SysGdb -- a GDB Remote Serial Protocol stub for debugging the OS over a serial
 * channel (even on real hardware). It registers handlers for the breakpoint
 * (#BP) and debug (#DB) exceptions; when one fires it talks RSP to GDB over a
 * serial channel: read/write registers (g/G/p/P), read/write memory (m/M),
 * single-step (s) and continue (c). GDB drives software breakpoints itself via
 * memory writes + single-step, so no Zx packets are needed.
 *
 * The channel defaults to COM2 (0x2F8) so the debug console on COM1 is
 * undisturbed; a driver (e.g. USB-serial) can replace it at runtime via
 * gdb_register_transport(), letting the same stub run over any byte transport.
 * The transport only provides byte I/O -- all RSP protocol and the async
 * break-in decision stay here, so transport drivers carry no GDB knowledge.
 */

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <types.h>
#include <cardinal/local_spinlock.h>

#include "elf.h"
#include "SysInterrupts/interrupts.h"
#include "SysDebug/csmux.h"

#include "SysGdb/gdb.h"

// ---- Serial channel (pluggable transport; defaults to COM2) ----
#define COM2 0x2F8
#define GDB_RX_TIMEOUT_MS 3000u

static void com2_init(void) {
    outb(COM2 + 1, 0x00);  // disable UART interrupts
    outb(COM2 + 3, 0x80);  // DLAB
    outb(COM2 + 0, 0x01);  // divisor low = 1 -> 115200 baud
    outb(COM2 + 1, 0x00);  // divisor high
    outb(COM2 + 3, 0x03);  // 8 bits, no parity, 1 stop
    outb(COM2 + 2, 0xC7);  // enable + clear FIFO
    outb(COM2 + 4, 0x0B);  // RTS/DSR set
}

static int com2_poll(void *state) {
    (void)state;
    uint8_t lsr = inb(COM2 + 5);
    if (lsr == 0xFF)
        return 0; // UART absent
    return (lsr & 0x01) ? 1 : 0;
}

static int com2_getc(void *state) {
    if (!com2_poll(state))
        return -1;
    return inb(COM2);
}

static void com2_putc(void *state, int c) {
    (void)state;
    uint32_t spins = 0;
    for (;;) {
        uint8_t lsr = inb(COM2 + 5);
        if (lsr == 0xFF)
            return; // UART absent
        if (lsr & 0x20)
            break;
        if (++spins >= 1000000u)
            return; // stuck transmitter: drop
        __asm__ volatile("pause");
    }
    outb(COM2, (uint8_t)c);
}

// The built-in COM2 transport, kept so a transport can be torn down (e.g. a
// USB-serial adapter unplugged) and the channel reverts to COM2.
static const gdb_transport_t com2_transport = {
    .getc = com2_getc,
    .putc = com2_putc,
    .poll = com2_poll,
    .state = NULL,
};

// The active transport.  Access is serialised by g_gdb_lock so a concurrent
// register/unregister cannot tear the descriptor while another core is using
// it; callbacks are snapshotted before invocation.
static gdb_transport_t cur_transport = {
    .getc = com2_getc,
    .putc = com2_putc,
    .poll = com2_poll,
    .state = NULL,
};
static int g_gdb_lock = 0;

static void transport_snapshot(gdb_transport_t *out) {
    local_spinlock_lock(&g_gdb_lock);
    *out = cur_transport;
    local_spinlock_unlock(&g_gdb_lock);
}

static void chan_putc(int c) {
    gdb_transport_t t;
    transport_snapshot(&t);
    if (t.putc != NULL)
        t.putc(t.state, c);
}

// A driver takes over the GDB channel at runtime. Copied so the caller need not
// keep the descriptor alive.
void gdb_register_transport(const gdb_transport_t *t) {
    if (t == NULL || t->getc == NULL || t->putc == NULL)
        return;
    local_spinlock_lock(&g_gdb_lock);
    cur_transport = *t;
    local_spinlock_unlock(&g_gdb_lock);
    DEBUG_PRINT("[SysGdb] GDB channel switched to a registered transport\r\n");
}

// Revert the GDB channel to the built-in COM2 transport. `t`, when non-NULL,
// only restores the default if it is still the active transport (so a stale
// driver unplug cannot clobber a newer transport). Pass NULL to force it.
void gdb_unregister_transport(const gdb_transport_t *t) {
    bool changed = false;
    local_spinlock_lock(&g_gdb_lock);
    if (t == NULL ||
        (cur_transport.getc == t->getc && cur_transport.state == t->state)) {
        cur_transport = com2_transport;
        changed = true;
    }
    local_spinlock_unlock(&g_gdb_lock);
    if (changed)
        DEBUG_PRINT("[SysGdb] GDB channel reverted to COM2\r\n");
}

// Test-only accessors: the SysTest suite cannot see the static cur_transport,
// so these let it verify which transport is installed. Not part of the
// debugging API. gdb_active_transport_getc() returns the active getc pointer
// (so a test can confirm its own descriptor was actually installed);
// gdb_default_transport_active() reports whether the built-in COM2 channel is
// the active one (so a test can confirm a revert really happened).
void *gdb_active_transport_getc(void) {
    local_spinlock_lock(&g_gdb_lock);
    void *p = (void *)(uintptr_t)cur_transport.getc;
    local_spinlock_unlock(&g_gdb_lock);
    return p;
}
bool gdb_default_transport_active(void) {
    local_spinlock_lock(&g_gdb_lock);
    bool active = cur_transport.getc == com2_transport.getc &&
                  cur_transport.state == com2_transport.state;
    local_spinlock_unlock(&g_gdb_lock);
    return active;
}

// ---- Pushback buffer --------------------------------------------------------
// Bytes consumed by the break-in scanner / ack path (e.g. a '$' that starts a
// new RSP packet while send_packet was expecting '+'/'−') are pushed back here
// so the next recv_packet sees the complete packet without losing its start.
#define GDB_PUSH_CAP 64
static uint8_t g_push_buf[GDB_PUSH_CAP];
static uint32_t g_push_head = 0;
static uint32_t g_push_tail = 0;

static void pushback_push(uint8_t b) {
    local_spinlock_lock(&g_gdb_lock);
    uint32_t next = (g_push_head + 1u) % GDB_PUSH_CAP;
    if (next != g_push_tail) {
        g_push_buf[g_push_head] = b;
        g_push_head = next;
    }
    local_spinlock_unlock(&g_gdb_lock);
}

static int pushback_pop(void) {
    int b = -1;
    local_spinlock_lock(&g_gdb_lock);
    if (g_push_tail != g_push_head) {
        b = g_push_buf[g_push_tail];
        g_push_tail = (g_push_tail + 1u) % GDB_PUSH_CAP;
    }
    local_spinlock_unlock(&g_gdb_lock);
    return b;
}

// ---- Wall-clock helper (optional, resolved lazily from SysTimer) ------------
#ifndef TIMER_NO_COUNTER
#define TIMER_NO_COUNTER ((uint64_t)-1)
#endif
static uint64_t (*g_now_ns)(void) = NULL;
static bool g_now_resolved = false;

static bool gdb_clock_ms(uint64_t *ms) {
    if (!g_now_resolved) {
        g_now_ns = (uint64_t (*)(void))elf_resolvefunction("timer_timestamp_ns");
        g_now_resolved = true;
    }
    if (g_now_ns == NULL)
        return false;
    uint64_t ns = g_now_ns();
    if (ns == TIMER_NO_COUNTER)
        return false;
    *ms = ns / 1000000ull;
    return true;
}

// Read one byte from the active transport, bounded by timeout_ms.  Never blocks
// forever: transports with a poll callback are polled first, and COM2's
// getc/poll detect an absent UART (LSR==0xFF) instead of spinning.
static int chan_getc_timeout(uint32_t timeout_ms) {
    int pb = pushback_pop();
    if (pb >= 0)
        return pb;

    uint64_t start_ms = 0;
    bool have_clock = gdb_clock_ms(&start_ms);
    uint64_t spins = 0;

    for (;;) {
        gdb_transport_t t;
        transport_snapshot(&t);
        if (t.getc == NULL)
            return -1;

        int ready;
        if (t.poll != NULL)
            ready = t.poll(t.state);
        else
            ready = 1;
        if (ready > 0) {
            int c = t.getc(t.state);
            if (c >= 0)
                return c;
        }

        if (have_clock) {
            uint64_t now = 0;
            if (gdb_clock_ms(&now) && now - start_ms >= timeout_ms)
                return -1;
        } else if (++spins >= 20000000ull) {
            return -1;
        }
        __asm__ volatile("pause");
    }
}

// ---- RSP helpers ----
static const char hexc[] = "0123456789abcdef";

static int fromhex(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

#define GDB_BUF 1024
static char rx_buf[GDB_BUF];
static char tx_buf[GDB_BUF];
static int g_rx_len = 0;

// ---- CSMUX (channel 2) transport: GDB tunneled over the shared COM1 link ----
//
// Used during a harness-driven test run, where COM1 carries framed CSMUX traffic
// (so COM2 is not wired). TX bytes are buffered and flushed as a single CH_GDB
// frame per RSP packet -- the flush happens when the stub next reads input, which
// is the natural packet boundary -- so we avoid per-byte framing overhead. The
// host harness bridges CH_GDB to a local TCP port for GDB to connect to.
static uint8_t csmux_tx[GDB_BUF];
static uint32_t csmux_tx_len = 0;

static void csmux_tx_flush(void) {
    if (csmux_tx_len == 0)
        return;
    csmux_send(CSMUX_CH_GDB, csmux_tx, csmux_tx_len);
    csmux_tx_len = 0;
}

static int csmux_gdb_getc(void *state) {
    (void)state;
    csmux_tx_flush();
    uint8_t b;
    if (csmux_chan_read(CSMUX_CH_GDB, &b, 1) == 1)
        return (int)b;
    return -1;
}

static void csmux_gdb_putc(void *state, int c) {
    (void)state;
    if (csmux_tx_len >= sizeof(csmux_tx))
        csmux_tx_flush();
    csmux_tx[csmux_tx_len++] = (uint8_t)c;
}

static int csmux_gdb_poll(void *state) {
    (void)state;
    csmux_tx_flush(); // flush the packet we just built before waiting for input
    return csmux_chan_avail(CSMUX_CH_GDB);
}

static const gdb_transport_t csmux_transport = {
    .getc = csmux_gdb_getc,
    .putc = csmux_gdb_putc,
    .poll = csmux_gdb_poll,
    .state = NULL,
};

// Route the GDB channel over CSMUX channel 2. Resolved by name and called from
// SysTest when it enters harness mode, so a debugger can still attach over the
// single multiplexed serial link during a death-test run.
void gdb_use_csmux(void) {
    gdb_register_transport(&csmux_transport);
}

// Receive one packet ($...#cs) into rx_buf; returns length, -1 on bad checksum,
// or -2 on timeout (no debugger attached / link stalled).
static int recv_packet(void) {
    int c;
    do {
        c = chan_getc_timeout(GDB_RX_TIMEOUT_MS);
        if (c < 0)
            return -2;
    } while (c != '$');

    int len = 0;
    uint8_t sum = 0;
    while (1) {
        c = chan_getc_timeout(GDB_RX_TIMEOUT_MS);
        if (c < 0)
            return -2;
        if (c == '#')
            break;
        if (len < GDB_BUF - 1) {
            rx_buf[len++] = (char)c;
            sum += (uint8_t)c;
        }
    }
    rx_buf[len] = 0;
    g_rx_len = len;
    int h1 = chan_getc_timeout(GDB_RX_TIMEOUT_MS);
    if (h1 < 0)
        return -2;
    int h2 = chan_getc_timeout(GDB_RX_TIMEOUT_MS);
    if (h2 < 0)
        return -2;
    h1 = fromhex(h1);
    h2 = fromhex(h2);
    if (h1 < 0 || h2 < 0)
        return -1;
    if (((h1 << 4) | h2) == sum) {
        chan_putc('+');
        return len;
    }
    chan_putc('-');
    return -1;
}

static void send_packet(const char *data) {
    for (int retry = 0; retry < 5; retry++) {
        chan_putc('$');
        uint8_t sum = 0;
        for (const char *p = data; *p; p++) {
            chan_putc(*p);
            sum += (uint8_t)*p;
        }
        chan_putc('#');
        chan_putc(hexc[(sum >> 4) & 0xf]);
        chan_putc(hexc[sum & 0xf]);
        int a = chan_getc_timeout(GDB_RX_TIMEOUT_MS);
        if (a == '+')
            return;
        if (a == '$') {
            // GDB sent a new packet instead of acking; preserve its leading
            // '$' so recv_packet can parse the full new packet, and bail so
            // the caller re-reads.
            pushback_push('$');
            return;
        }
        if (a < 0)
            return; // timeout/no debugger: do not spin forever resending
        // otherwise ('-' or noise) resend
    }
}

static char *put_hex_bytes(char *p, const void *data, int n) {
    const uint8_t *b = (const uint8_t *)data;
    for (int i = 0; i < n; i++) {
        *p++ = hexc[(b[i] >> 4) & 0xf];
        *p++ = hexc[b[i] & 0xf];
    }
    return p;
}

// Parse a hex number from *pp, advancing it; stops at non-hex.
static uint64_t parse_hex(const char **pp) {
    uint64_t v = 0;
    int d;
    while ((d = fromhex(**pp)) >= 0) {
        v = (v << 4) | (uint32_t)d;
        (*pp)++;
    }
    return v;
}

// ---- Memory access validation ------------------------------------------------
typedef cs_error (*vmem_v2p_fn)(void *, intptr_t, intptr_t *);
typedef int (*vmem_getactive_fn)(void **);
static vmem_v2p_fn g_v2p = NULL;
static vmem_getactive_fn g_getactive = NULL;
static bool g_vm_resolved = false;

static void resolve_vm_helpers(void) {
    if (g_vm_resolved)
        return;
    g_v2p = (vmem_v2p_fn)elf_resolvefunction("vmem_virttophys");
    g_getactive = (vmem_getactive_fn)elf_resolvefunction("vmem_getactive");
    g_vm_resolved = true;
}

static bool gdb_addr_valid(uint64_t addr, uint64_t len) {
    if (len == 0)
        return true;
    if (len > (uint64_t)GDB_BUF || addr > ~0ULL - (len - 1))
        return false;
    // Canonical x86_64 address check.
    uint64_t top = addr >> 47;
    if (top != 0 && top != 0x1FFFFULL)
        return false;

    resolve_vm_helpers();
    if (g_v2p == NULL)
        return true; // best-effort if SysVirtualMemory is unavailable

    void *vm = NULL;
    if (g_getactive != NULL)
        (void)g_getactive(&vm);

    uint64_t first = addr & ~0xFFFULL;
    uint64_t last = (addr + len - 1) & ~0xFFFULL;
    for (uint64_t page = first;; page += 0x1000ull) {
        intptr_t phys = 0;
        if (g_v2p(vm, (intptr_t)page, &phys) != CS_OK)
            return false;
        if (page == last)
            break;
    }
    return true;
}

// ---- Register packet (GDB x86_64 g/G order) ----
// rax rbx rcx rdx rsi rdi rbp rsp r8..r15 (8 bytes each), rip (8),
// eflags cs ss ds es fs gs (4 bytes each).
static void build_g_packet(interrupt_register_state_t *st, char *out) {
    char *p = out;
    uint64_t regs[16] = {st->rax, st->rbx, st->rcx, st->rdx, st->rsi, st->rdi,
                         st->rbp, st->rsp, st->r8,  st->r9,  st->r10, st->r11,
                         st->r12, st->r13, st->r14, st->r15};
    for (int i = 0; i < 16; i++)
        p = put_hex_bytes(p, &regs[i], 8);
    p = put_hex_bytes(p, &st->rip, 8);
    uint32_t eflags = (uint32_t)st->rflags;
    uint32_t cs = (uint32_t)st->cs, ss = (uint32_t)st->ss, seg = 0;
    p = put_hex_bytes(p, &eflags, 4);
    p = put_hex_bytes(p, &cs, 4);
    p = put_hex_bytes(p, &ss, 4);
    p = put_hex_bytes(p, &seg, 4);  // ds
    p = put_hex_bytes(p, &seg, 4);  // es
    p = put_hex_bytes(p, &seg, 4);  // fs
    p = put_hex_bytes(p, &seg, 4);  // gs
    *p = 0;
}

static void parse_G_packet(interrupt_register_state_t *st, const char *in) {
    uint64_t v[16];
    const char *p = in;
    for (int i = 0; i < 16; i++) {
        uint64_t val = 0;
        for (int b = 0; b < 8; b++) {
            int h1 = fromhex(*p++), h2 = fromhex(*p++);
            if (h1 < 0 || h2 < 0)
                return;
            val |= ((uint64_t)((h1 << 4) | h2)) << (b * 8);
        }
        v[i] = val;
    }
    st->rax = v[0]; st->rbx = v[1]; st->rcx = v[2]; st->rdx = v[3];
    st->rsi = v[4]; st->rdi = v[5]; st->rbp = v[6]; st->rsp = v[7];
    st->r8 = v[8]; st->r9 = v[9]; st->r10 = v[10]; st->r11 = v[11];
    st->r12 = v[12]; st->r13 = v[13]; st->r14 = v[14]; st->r15 = v[15];
    uint64_t rip = 0;
    for (int b = 0; b < 8; b++) {
        int h1 = fromhex(*p++), h2 = fromhex(*p++);
        if (h1 < 0 || h2 < 0)
            return;
        rip |= ((uint64_t)((h1 << 4) | h2)) << (b * 8);
    }
    st->rip = rip;
}

// Set when we resume the target (c/s) so the *next* stop (breakpoint, step, or
// async Ctrl-C) sends GDB the stop reply it is waiting for.
static volatile int g_resumed = 0;
// True once a real debugger session has been seen (a valid '$' packet or a
// Ctrl-C break-in).  #BP/#DB must NOT unconditionally block in gdb_loop when no
// debugger is attached (normal int3/debug exceptions would otherwise hang).
static volatile int g_attached = 0;
static volatile int g_pending_stop = 0;
static volatile int g_in_loop = 0;

// The RSP command loop. `send_stop` => emit an unsolicited stop reply on entry
// (GDB is waiting for one after a continue/step/Ctrl-C). Returns when GDB
// resumes the target (c or s), detaches, or the link times out.
static void gdb_loop(int send_stop) {
    if (g_in_loop)
        return;
    g_in_loop = 1;

    interrupt_register_state_t st;
    interrupt_get_register_state(&st);
    g_resumed = 0;
    if (send_stop)
        send_packet("S05");

    while (1) {
        int r = recv_packet();
        if (r == -2) {
            // No debugger response within the timeout: return to the target
            // instead of wedging the core with interrupts disabled.
            g_attached = 0;
            g_resumed = 0;
            st.rflags &= ~0x100ULL; // clear TF so we don't single-step forever
            interrupt_set_register_state(&st);
            break;
        }
        if (r < 0)
            continue;
        g_attached = 1;
        char cmd = rx_buf[0];
        const char *args = rx_buf + 1;

        switch (cmd) {
            case '?':  // stop reason
                send_packet("S05");
                break;
            case 'g':  // read registers
                build_g_packet(&st, tx_buf);
                send_packet(tx_buf);
                break;
            case 'G':  // write registers
                parse_G_packet(&st, args);
                interrupt_set_register_state(&st);
                send_packet("OK");
                break;
            case 'm': {  // read memory: m addr,len
                const char *p = args;
                uint64_t addr = parse_hex(&p);
                if (*p == ',') p++;
                uint64_t len = parse_hex(&p);
                if (len > (GDB_BUF - 4) / 2)
                    len = (GDB_BUF - 4) / 2;
                if (!gdb_addr_valid(addr, len)) {
                    send_packet("E01");
                    break;
                }
                put_hex_bytes(tx_buf, (void *)(uintptr_t)addr, (int)len)[0] = 0;
                send_packet(tx_buf);
                break;
            }
            case 'M': {  // write memory: M addr,len:data
                const char *p = args;
                uint64_t addr = parse_hex(&p);
                if (*p == ',') p++;
                uint64_t len = parse_hex(&p);
                if (*p == ':') p++;
                if (len > (uint64_t)GDB_BUF ||
                    (size_t)(p - rx_buf) > (size_t)g_rx_len ||
                    (uint64_t)(g_rx_len - (int)(p - rx_buf)) < len * 2ull) {
                    send_packet("E01");
                    break;
                }
                // Validate all hex digits before touching memory / clearing WP.
                bool hex_ok = true;
                for (uint64_t i = 0; i < len * 2ull; i++) {
                    if (fromhex((unsigned char)p[i]) < 0) {
                        hex_ok = false;
                        break;
                    }
                }
                if (!hex_ok || !gdb_addr_valid(addr, len)) {
                    send_packet("E01");
                    break;
                }
                uint8_t *dst = (uint8_t *)(uintptr_t)addr;
                // Clear CR0.WP so software breakpoints can be written into
                // read-only kernel text (we run with interrupts off, so no
                // preemption can observe WP cleared).  No failure path between
                // clear and restore: inputs were validated above.
                uint64_t cr0;
                __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
                __asm__ volatile("mov %0, %%cr0" ::"r"(cr0 & ~0x10000ULL));
                for (uint64_t i = 0; i < len; i++) {
                    int h1 = fromhex((unsigned char)p[i * 2]);
                    int h2 = fromhex((unsigned char)p[i * 2 + 1]);
                    dst[i] = (uint8_t)((h1 << 4) | h2);
                }
                __asm__ volatile("mov %0, %%cr0" ::"r"(cr0));
                send_packet("OK");
                break;
            }
            case 'c':  // continue [addr]
                st.rflags &= ~0x100ULL;  // clear TF
                interrupt_set_register_state(&st);
                g_resumed = 1;
                g_in_loop = 0;
                return;
            case 's':  // single step [addr]
                st.rflags |= 0x100ULL;  // set TF
                interrupt_set_register_state(&st);
                g_resumed = 1;
                g_in_loop = 0;
                return;
            case 'H':  // set thread -> OK
                send_packet("OK");
                break;
            case 'D':  // detach
                st.rflags &= ~0x100ULL;
                interrupt_set_register_state(&st);
                send_packet("OK");
                g_resumed = 0;
                g_attached = 0;
                g_in_loop = 0;
                return;
            default:
                send_packet("");  // unsupported -> empty (GDB falls back)
                break;
        }
    }
    g_in_loop = 0;
}

// Exception handler (registered for #BP and #DB).  Only enter the stub if a
// debugger session is active/expected; otherwise return immediately so normal
// int3/debug exceptions do not hang the core waiting for a debugger.
static void gdb_exception(int vector) {
    (void)vector;
    if (!g_attached && !g_resumed && !g_pending_stop)
        return;
    int send_stop = (g_resumed || g_pending_stop) ? 1 : 0;
    g_pending_stop = 0;
    gdb_loop(send_stop);
}

// COM2 UART RX interrupt: GDB sends 0x03 (Ctrl-C) to halt a running target, or
// the first '$' of an initial RSP packet.  Other bytes are discarded (explicit
// break-in state machine; never enter the stub on arbitrary noise).
static void gdb_com2_rx(int vector) {
    (void)vector;
    uint8_t lsr = inb(COM2 + 5);
    if (lsr == 0xFF)
        return;
    for (int i = 0; i < 16; i++) {
        if (!(inb(COM2 + 5) & 0x01))
            break;
        int c = inb(COM2);
        if (c == 0x03) {
            g_attached = 1;
            g_pending_stop = 0;
            gdb_loop(1);
            return;
        }
        if (c == '$') {
            pushback_push('$');
            g_attached = 1;
            int stop = g_resumed;
            g_pending_stop = 0;
            gdb_loop(stop);
            return;
        }
        // stray byte: discard
    }
}

// Drop into the debugger and wait for GDB (e.g. from a boot script to debug
// early boot). int3 raises #BP -> gdb_exception -> gdb_loop. Returns 0 so it is
// usable as a `CALL:` boot-script target (which checks the return value).
int gdb_stub_wait(void) {
    g_attached = 1;
    g_pending_stop = 0;
    __asm__ volatile("int3");
    return 0;
}

// Async break-in for transports without a receive IRQ (e.g. USB-serial). The
// transport driver calls this from a polling loop; SysGdb owns the policy:
// pump the transport, discard stray noise, and only break in on a valid RSP
// packet start ('$') or Ctrl-C (0x03). Returns 0.
int gdb_poll_breakin(void) {
    for (int i = 0; i < 64; i++) {
        gdb_transport_t t;
        transport_snapshot(&t);
        if (t.poll == NULL || t.getc == NULL)
            return 0;
        if (t.poll(t.state) <= 0)
            return 0;
        int c = t.getc(t.state);
        if (c < 0)
            return 0;
        if (c == 0x03) {
            DEBUG_PRINT("[SysGdb] Ctrl-C break-in on transport\r\n");
            g_attached = 1;
            g_pending_stop = 1;
            __asm__ volatile("int3"); // -> gdb_exception -> gdb_loop
            return 0;
        }
        if (c == '$') {
            DEBUG_PRINT("[SysGdb] GDB activity on transport; entering debugger\r\n");
            pushback_push('$');
            g_attached = 1;
            g_pending_stop = g_resumed;
            __asm__ volatile("int3");
            return 0;
        }
        // stray byte: discard and keep scanning
    }
    return 0;
}

// Registered in tests.c; gated by test_mode_active(), so this is free on a
// normal boot.
void sysgdb_register_tests(void);

int module_init() {
    com2_init();
    interrupt_register_handler(1, gdb_exception);  // #DB (single-step / hw bp)
    interrupt_register_handler(3, gdb_exception);  // #BP (int3 / sw bp)

    // Async Ctrl-C break-in: route the COM2 UART RX line (ISA IRQ3 -> vector 35)
    // and enable the UART received-data interrupt, so GDB's Ctrl-C halts a
    // running system over COM2 (USB-serial has no IRQ; it uses breakpoints).
    int irq = 3 + 32;
    if (interrupt_allocate(1, interrupt_flags_fixed | interrupt_flags_exclusive, &irq) == 0) {
        interrupt_mapinterrupt(3, irq, false, false);
        interrupt_register_handler(irq, gdb_com2_rx);
        interrupt_setmask(3, false);
        outb(COM2 + 1, 0x01);  // IER: received-data-available interrupt
    }
    DEBUG_PRINT("[SysGdb] GDB stub armed on COM2 (vectors 1,3; async Ctrl-C via IRQ3)\r\n");

    sysgdb_register_tests();
    return 0;
}
