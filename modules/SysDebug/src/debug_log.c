/**
 * Copyright (c) 2019 himanshu
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdint.h>
#include <stddef.h>
#include <cardinal/local_spinlock.h>

#define DEBUG_LOG_LEN (KiB(32))

static char debug_log[DEBUG_LOG_LEN];
static uint32_t write_cursor;
static int debug_log_lock = 0;

void log(const char *str) {
    if (str == NULL)
        return;
    local_spinlock_lock(&debug_log_lock);
    const char* cursor = str;
    while(*cursor != '\0') {
        debug_log[write_cursor] = *cursor;

        write_cursor = (write_cursor + 1) % DEBUG_LOG_LEN;
        cursor++;
    }
    local_spinlock_unlock(&debug_log_lock);
}

const char* debug_getlogbase(void) {
    return debug_log;
}

uint32_t debug_getlogendoffset(void) {
    return __atomic_load_n(&write_cursor, __ATOMIC_ACQUIRE);
}