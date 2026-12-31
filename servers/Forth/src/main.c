// Copyright (c) 2026 Himanshu Goel
// MIT License
//
// Forth module entry point. Registers the Forth SysTest suite and, when the
// kernel cmdline carries "cardinal.forth", starts a small serial REPL task so
// the language runtime can be used interactively on the OS console.

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

#include "forth.h"
#include "boot_information.h"
#include "SysTaskMgr/task.h"

void forth_register_tests(void);

static inline uint8_t com_inb(uint16_t port)
{
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void com_outb(uint16_t port, uint8_t v)
{
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

#define COM1_DATA 0x3F8
#define COM1_LSR 0x3FD

static void repl_echo(char c)
{
    char b[2];
    b[0] = c;
    b[1] = 0;
    print_str(b);
}

static void forth_repl_task(void *arg)
{
    (void)arg;
    forth_t *f = forth_create();
    if (f == NULL)
        return;
    print_str("\r\n[Forth] interactive REPL ready (type Forth, newline to run)\r\n");
    print_str("forth> ");
    char line[256];
    int len = 0;
    for (;;) {
        uint8_t lsr = com_inb(COM1_LSR);
        if ((lsr & 0x01) == 0) {
            task_sleep(task_current(), MS(10));
            continue;
        }
        char c = (char)com_inb(COM1_DATA);
        if (c == '\r')
            continue;
        if (c == '\n' || len >= (int)sizeof(line) - 1) {
            line[len] = 0;
            len = 0;
            print_str("\r\n");
            if (forth_eval(f, line) != 0) {
                print_str("[Forth] error: ");
                print_str(forth_error(f));
                print_str("\r\n");
            } else {
                int olen = 0;
                const char *out = forth_output(f, &olen);
                if (olen > 0)
                    print_str(out);
                print_str("\r\n");
            }
            forth_clear_output(f);
            print_str("forth> ");
        } else {
            line[len++] = c;
            repl_echo(c);
        }
    }
}

int module_init(void)
{
    forth_register_tests();
    CardinalBootInfo *bi = GetBootInfo();
    if (bi != NULL && strstr(bi->Cmdline, "cardinal.forth") != NULL) {
        cs_id id = 0;
        if (task_create_kernel("forth_repl", task_permissions_kernel, &id) == CS_OK)
            task_start_kernel(id, (void *)forth_repl_task, NULL);
    }
    return 0;
}
