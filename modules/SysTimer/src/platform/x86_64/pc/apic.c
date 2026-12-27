/**
 * Copyright (c) 2017 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdlib.h>
#include <string.h>
#include <types.h>
#include "priv_timers.h"
#include "timer.h"
#include "SysInterrupts/interrupts.h"
#include "SysMP/mp.h"
#include "SysReg/registry.h"

#define IA32_TSC_DEADLINE 0x6e0

typedef struct {
    bool tsc_mode;
    bool enabled;
    bool oneshot;
    void (*handler)(int);
} tls_apic_timer_state_t;

int local_apic_timer_init(bool tsc_mode, void (*handler)(int), bool ap);
PRIVATE uint64_t tsc_read(timer_handlers_t *handlers);
static TLS tls_apic_timer_state_t *apic_state = NULL;

PRIVATE void apic_handler(int irq) {
    if(apic_state->enabled) {
        if(apic_state->handler != NULL)
            apic_state->handler(irq);

        if(apic_state->oneshot) {
            apic_state->enabled = false;
        }
    }
}

PRIVATE uint64_t apic_timer_setmode(timer_handlers_t *handler, timer_features_t features) {
    handler = NULL;

    if(features & timer_features_oneshot) {
        apic_state->oneshot = true;
    } else if(features & timer_features_periodic) {
        apic_state->oneshot = false;
    }

    return 0;
}

PRIVATE void apic_timer_setenable(timer_handlers_t *handler, bool enable) {
    handler = NULL;
    apic_state->enabled = enable;
}

PRIVATE void apic_timer_sethandler(timer_handlers_t *state, void (*handler)(int)) {
    state = NULL;
    apic_state->handler = handler;
}

PRIVATE void apic_timer_gethandler(timer_handlers_t *state, void (**handler)(int)) {
    state = NULL;
    if(handler != NULL)
        *handler = (apic_state != NULL) ? apic_state->handler : NULL;
}

PRIVATE bool apic_timer_getenable(timer_handlers_t *state) {
    state = NULL;
    return (apic_state != NULL) && apic_state->enabled;
}

PRIVATE timer_features_t apic_timer_getmode(timer_handlers_t *state) {
    state = NULL;
    if(apic_state != NULL && apic_state->oneshot)
        return timer_features_oneshot;
    return timer_features_periodic;
}


static bool apic_bsp_inited = false;
static bool apic_local_registered = false;
PRIVATE int apic_timer_init() {

    //The local APIC timer is per-core hardware: each core gets its own state,
    //but it is exposed as a single (non-exclusive) global timer registration.
    if(apic_state == NULL) {
        int off = mp_tls_alloc(sizeof(tls_apic_timer_state_t));
        apic_state = (TLS tls_apic_timer_state_t*)mp_tls_get(off);
        if(apic_state == NULL)
            return -1;
    }

    if(!apic_local_registered) {
        timer_handlers_t main_counter = { .name = "apic_local"};
        timer_features_t main_features = timer_features_persistent | timer_features_oneshot | timer_features_periodic | timer_features_local;

        // Must match the hardware tick programmed by local_apic_timer_init
        // (250Hz scheduler tick), not the old 20kHz nominal value.
        main_counter.rate = 250;   //4ms
        main_counter.read = NULL;
        main_counter.write = NULL;
        main_counter.set_mode = apic_timer_setmode;
        main_counter.set_enable = apic_timer_setenable;
        main_counter.set_handler = apic_timer_sethandler;
        main_counter.get_handler = apic_timer_gethandler;
        main_counter.get_enable = apic_timer_getenable;
        main_counter.get_mode = apic_timer_getmode;

        if(timer_register(main_features, &main_counter) < 0)
            return -1;
        apic_local_registered = true;
    }


    apic_state->tsc_mode = false;
    apic_state->enabled = false;
    apic_state->oneshot = false;
    apic_state->handler = NULL;

    bool is_ap = apic_bsp_inited;
    if(local_apic_timer_init(false, apic_handler, is_ap) < 0)
        return -1;
    if(!is_ap)
        apic_bsp_inited = true;
    return 0;
}

PRIVATE int apic_timer_tsc_init() {
    bool is_ap = apic_bsp_inited;
    if(local_apic_timer_init(true, apic_handler, is_ap) < 0)
        return -1;
    if(!is_ap)
        apic_bsp_inited = true;

    {
        timer_handlers_t main_counter = {0};
        timer_features_t main_features = timer_features_read | timer_features_64bit | timer_features_persistent | timer_features_oneshot | timer_features_periodic | timer_features_fixed_intr | timer_features_local;

        main_features |= timer_features_counter | timer_features_write;

        if(registry_readkey_uint("HW/PROC", "TSC_FREQ", &main_counter.rate) != CS_OK)
            return -1;

        strncpy(main_counter.name, "apic_tsc", 16);
        main_counter.read = NULL;
        main_counter.write = NULL;
        main_counter.set_mode = NULL;
        main_counter.set_enable = NULL;
        main_counter.set_handler = NULL;

        if(timer_register(main_features, &main_counter) < 0)
            return -1;
    }
    return 0;
}