// Copyright (c) 2018 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef _PRIV_PS2_H_
#define _PRIV_PS2_H_

#include <types.h>
#include "SysTimer/timer.h"
#include "ps2.h"

#define CMD_PORT 0x64
#define DATA_PORT 0x60


#define DISABLE_PORT1_CMD 0xAD
#define ENABLE_PORT1_CMD 0xAE
#define DISABLE_PORT2_CMD 0xA7
#define ENABLE_PORT2_CMD 0xA8
#define READ_CFG_CMD 0x20
#define WRITE_CFG_CMD 0x60
#define PERFORM_SELFTEST 0xAA
#define PERFORM_PORT1TEST 0xAB
#define PERFORM_PORT2TEST 0xA9

#define IS_CMD_SENT (!(PS2_ReadStatus() & 2))
#define IS_DATA_AVL (PS2_ReadStatus() & 1)

static inline int ps2_wait_cmd_sent(uint64_t timeout_ns)
{
    timer_timeout_t to;
    timer_timeout_start(&to, timeout_ns);
    while (!IS_CMD_SENT)
        if (timer_timeout_expired(&to))
            return 0;
    return 1;
}

static inline int ps2_wait_data_avl(uint64_t timeout_ns)
{
    timer_timeout_t to;
    timer_timeout_start(&to, timeout_ns);
    while (!IS_DATA_AVL)
        if (timer_timeout_expired(&to))
            return 0;
    return 1;
}

static inline int ps2_wait_data_sent(uint64_t timeout_ns)
{
    timer_timeout_t to;
    timer_timeout_start(&to, timeout_ns);
    while (IS_DATA_AVL)
        if (timer_timeout_expired(&to))
            return 0;
    return 1;
}

#define WAIT_CMD_SENT ps2_wait_cmd_sent(MS(100))
#define WAIT_DATA_AVL ps2_wait_data_avl(MS(100))
#define WAIT_DATA_SENT ps2_wait_data_sent(MS(100))


#endif /* end of include guard: _PRIV_PS2_H_ */