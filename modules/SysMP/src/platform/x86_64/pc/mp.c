/**
 * Copyright (c) 2017 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include "platform_mp.h"
#include "SysMP/mp.h"
#include "SysReg/registry.h"
#include "SysInterrupts/interrupts.h"
#include "elf.h"
#include <types.h>
#include <stdlib.h>
#include <string.h>
#include <cardinal/local_spinlock.h>

#define TLS_SIZE ((int)KiB(16))
#define GS_BASE_MSR (0xC0000101)
#define KERNEL_GS_BASE_MSR (0xC0000102)

static int mp_loc = 0;
static int pos = 0;
static TLS uint64_t* g_tls;
static int coreCount = 1;
static volatile int core_ready = 0;

void alloc_ap_stack(void);

#define MP_AP_TIMEOUT_MS 500
#define MP_AP_SIPI_ATTEMPTS 2

static void mp_delay_ms(void (*timer_wait)(uint64_t), uint64_t ms) {
    if(timer_wait != NULL) {
        timer_wait(MS(ms));
    } else {
        // No timer module yet: bounded spin fallback so bring-up cannot hang.
        volatile uint64_t spins = ms * 100000ULL;
        while(spins-- > 0)
            __asm__ volatile("pause");
    }
}

static bool mp_lapic_enabled(const char *key_idx) {
    // SysReg may expose the MADT LAPIC flags/enabled state under either key.
    // If the key is absent, assume enabled (backward compatible).
    bool enabled = true;
    if(registry_readkey_bool(key_idx, "ENABLED", &enabled) == CS_OK)
        return enabled;
    bool disabled = false;
    if(registry_readkey_bool(key_idx, "DISABLED", &disabled) == CS_OK && disabled)
        return false;
    uint64_t flags = 1;
    if(registry_readkey_uint(key_idx, "FLAGS", &flags) == CS_OK)
        return (flags & 1) != 0;
    return true;
}

int mp_init() {

    void (*timer_wait)(uint64_t) = elf_resolvefunction("timer_wait");

    //Start initializing the APs
    uint64_t ap_cnt = 0;
    if(registry_readkey_uint("HW/LAPIC", "COUNT", &ap_cnt) != CS_OK)
        return -1;

    for(uint32_t i = 0; i < ap_cnt; i++) {
        char idx_str[10] = "";
        char key_str[256] = "HW/LAPIC/";
        char *key_idx = strncat(key_str, itoa(i, idx_str, 16), 255);

        uint64_t apic_id = 0;

        if(registry_readkey_uint(key_idx, "APIC ID", &apic_id) != CS_OK)
            return -1;

        if(!mp_lapic_enabled(key_idx))
            continue;

        if((int)apic_id != interrupt_get_cpu_idx()) {

            __atomic_store_n(&core_ready, 0, __ATOMIC_RELEASE);

            alloc_ap_stack();
            interrupt_sendipi(apic_id, 0x0, ipi_delivery_mode_init);

            //Use the timer api to wait for 10ms
            mp_delay_ms(timer_wait, 10);

            bool ready = false;
            for(int attempt = 0; attempt < MP_AP_SIPI_ATTEMPTS && !ready; attempt++) {
                interrupt_sendipi(apic_id, 0x0f, ipi_delivery_mode_startup);

                // Bounded wait so a disabled/unresponsive AP cannot hang boot.
                for(int waited = 0; waited < MP_AP_TIMEOUT_MS; waited += 10) {
                    if(__atomic_load_n(&core_ready, __ATOMIC_ACQUIRE)) {
                        ready = true;
                        break;
                    }
                    mp_delay_ms(timer_wait, 10);
                    if(core_ready) {
                        ready = true;
                        break;
                    }
                }
            }

            if(!ready)
                DEBUG_PRINT("[SysMP] AP failed to start, skipping\r\n");
        }
    }

    return 0;
}

int mp_corecount(void) {
    return __atomic_load_n(&coreCount, __ATOMIC_ACQUIRE);
}

//Entry point the scheduler hands to parked APs (set via mp_set_ap_entry).
static void (*volatile ap_entry)(void) = NULL;

void mp_set_ap_entry(void (*entry)(void)) {
    ap_entry = entry;
}

int mp_signalready() {

    __atomic_fetch_add(&coreCount, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&core_ready, 1, __ATOMIC_RELEASE);

    //Park until the scheduler is online and hands us an entry point, then join it.
    while(ap_entry == NULL)
        __asm__ volatile("pause");

    ap_entry();

    //ap_entry() is not expected to return; spin defensively if it ever does.
    while(true)
        ;

    return 0;
}

cs_error mp_tls_setup() {
    uint64_t tls = (uint64_t)malloc(TLS_SIZE);
    if(tls == 0)
        return -1;

    //Zero the per-core TLS block: static TLS variables (apic_state, lcl,
    //core_descs, ...) are written assuming zero-initialisation, and their
    //NULL checks gate per-core setup. malloc does not guarantee zeroed memory,
    //so an AP would otherwise see garbage and skip its own initialisation.
    memset((void*)tls, 0, TLS_SIZE);

    g_tls = NULL;   //Set the g_tls internal offset to 0, so it refers to GS_BASE_MSR+0
    wrmsr(GS_BASE_MSR, tls);
    return 0;
}

int mp_tls_alloc(int bytes) {
    local_spinlock_lock(&mp_loc);
    if(bytes <= 0 || pos < 0 || bytes > TLS_SIZE - pos) {
        local_spinlock_unlock(&mp_loc);
        PANIC("TLS Allocation Failure\r\n");
        return -1;
    }
    int p = pos;
    pos += bytes;
    local_spinlock_unlock(&mp_loc);

    return p;
}

TLS void* mp_tls_get(int off) {
    if(off < 0 || off >= TLS_SIZE) return NULL;
    return (TLS void*)(uintptr_t)off;
}

int mp_platform_getstatesize(void) {
    return sizeof(interrupt_register_state_t);
}

void mp_platform_getstate(void* buf) {
    if(buf == NULL)
        PANIC("Parameter is null.");

    interrupt_get_register_state( (interrupt_register_state_t*) buf);
}

void mp_platform_setstate(const void* buf) {
    if(buf == NULL)
        PANIC("Parameter is null.");

    interrupt_set_register_state( (interrupt_register_state_t*) buf);
}

void mp_platform_getdefaultstate(void *buf, void *stackpointer, void *instr_ptr, void *args0, void *args1) {
    if(buf == NULL)
        PANIC("Parameter is null.");

    memset(buf, 0, mp_platform_getstatesize());
    interrupt_register_state_t* regs = (interrupt_register_state_t*)buf;

    regs->cs = 0x8;
    regs->ss = 0x10;

    regs->rsp = (uint64_t)stackpointer;
    regs->rbp = (uint64_t)stackpointer;

    regs->rflags = 0x0200;

    regs->rip = (uint64_t)instr_ptr;

    regs->rdi = (uint64_t)args0;
    regs->rsi = (uint64_t)args1;
}