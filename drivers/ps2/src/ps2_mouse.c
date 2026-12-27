/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <types.h>
#include <stdint.h>

#include "priv_ps2.h"

static uint8_t mode;

static int mouse_write_byte(uint8_t val)
{
    if (!ps2_wait_cmd_sent(MS(100)))
        return -1;
    outb(CMD_PORT, 0xD4); //Select the mouse
    if (!ps2_wait_cmd_sent(MS(100)))
        return -1;
    if (!ps2_wait_data_sent(MS(100)))
        return -1;
    outb(DATA_PORT, val);
    return 0;
}

static int mouse_read_byte(uint8_t *out)
{
    if (!ps2_wait_data_avl(MS(200)))
        return -1;
    *out = inb(DATA_PORT);
    return 0;
}

static int mouse_send_cmd(uint8_t cmd)
{
    if (mouse_write_byte(cmd) != 0)
        return -1;
    uint8_t ack = 0;
    if (mouse_read_byte(&ack) != 0)
        return -1;
    return (ack == 0xFA) ? 0 : -1;
}

uint8_t
PS2Mouse_Initialize(void)
{
    mode = 0;

    //Reset the mouse. The response is ACK (0xFA), self-test pass (0xAA), then
    //device ID (0x00); wait for each byte with a bounded timeout.
    if (mouse_write_byte(0xFF) != 0)
        return -1;

    bool got_aa = false;
    timer_timeout_t reset_to;
    timer_timeout_start(&reset_to, MS(500));
    while (!timer_timeout_expired(&reset_to))
    {
        if (ps2_wait_data_avl(MS(20)))
        {
            uint8_t b = inb(DATA_PORT);
            if (b == 0xAA)
            {
                got_aa = true;
                break;
            }
        }
    }
    if (!got_aa)
        return -1;

    uint8_t reset_id = 0;
    if (mouse_read_byte(&reset_id) != 0)
        return -1;

    //Initialize ScrollWheel: sample-rate magic 200/100/80 then get device ID.
    if (mouse_send_cmd(0xF3) != 0 || mouse_send_cmd(200) != 0 ||
        mouse_send_cmd(0xF3) != 0 || mouse_send_cmd(100) != 0 ||
        mouse_send_cmd(0xF3) != 0 || mouse_send_cmd(80) != 0 ||
        mouse_send_cmd(0xF2) != 0)
        return -1;
    if (mouse_read_byte(&mode) != 0)
        return -1;

    if (mode == 0x3 || mode == 0x4)
        DEBUG_PRINT("[PS/2] Scroll Wheel Initialized!\r\n");

    //Initialize extra buttons: sample-rate magic 200/200/80 then get device ID.
    if (mouse_send_cmd(0xF3) != 0 || mouse_send_cmd(200) != 0 ||
        mouse_send_cmd(0xF3) != 0 || mouse_send_cmd(200) != 0 ||
        mouse_send_cmd(0xF3) != 0 || mouse_send_cmd(80) != 0 ||
        mouse_send_cmd(0xF2) != 0)
        return -1;
    if (mouse_read_byte(&mode) != 0)
        return -1;

    if (mode == 0x4)
        DEBUG_PRINT("[PS/2] 5-button mouse support Initialized!\r\n");

    //Set the sample rate to 40 (0xF3 = Set Sample Rate, then the value).
    if (mouse_send_cmd(0xF3) != 0 || mouse_send_cmd(40) != 0)
        return -1;

    //Enable streaming mode.
    if (mouse_send_cmd(0xF4) != 0)
        return -1;

    return 0;
}

bool PS2Mouse_HasScrollWheel(void)
{
    return (mode == 0x4 || mode == 0x3);
}

bool PS2Mouse_IsFiveButton(void)
{
    return (mode == 0x4);
}
