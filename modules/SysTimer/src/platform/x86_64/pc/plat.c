/**
 * Copyright (c) 2017 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include "priv_timers.h"
#include "SysInterrupts/interrupts.h"

int timer_platform_gettimercount() {
    int hpet_count = hpet_getcount();
    if (hpet_count < 0)
        hpet_count = 0;
    // Upper bound: HPET main + comparators (if initialized), TSC counter,
    // local APIC timer, and RTC. Over-allocating a couple of slots is harmless
    // and avoids a mismatch/overflow if an init path falls back.
    return hpet_count + 4;
}

int timer_platform_init() {
    //Disable the PIT
    outb(0x43, 0x30);
    outb(0x40, 0x00);
    outb(0x40, 0x00);

    bool tsc_ok = false;
    //If TSC timer is constant rate + consistent and the rate is known, just use APIC timer in TSC mode
    if(use_tsc()) {
        DEBUG_PRINT("TSC Usable\r\n");
        if(tsc_init() == 0)
            tsc_ok = true;
        else
            DEBUG_PRINT("TSC Init Error, falling back\r\n");
    } else {
        DEBUG_PRINT("TSC Unusable\r\n");
    }

    if(!tsc_ok) {
        //Initialize HPET timer - use as reference
        if(hpet_init() != 0) {
            //Initialize PIT timer - use as reference if HPET is not available
            pit_init();
        }
        //Initialize APIC timer as a periodic timer
        if(apic_timer_init() != 0)
            return -1;
    }

    //Initialize RTC timer - absolute timer/clock
    rtc_init();

    return 0;
}

int timer_mp_init() {
    if(use_tsc()) {
        if(tsc_mp_init() == 0)
            return 0;
    }
    return apic_timer_init();
}