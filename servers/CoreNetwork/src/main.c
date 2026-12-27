/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stddef.h>
#include <stdlist.h>
#include "net_priv.h"
#include "CoreNetwork/driver.h"
#include "SysTaskMgr/task.h"

extern list_t dev_list;
extern list_t interface_list;
extern int devIDs[network_device_type_count];

void corenetwork_register_tests(void);
void corenetwork_tcp_register_tests(void);
void tcp_init(void);
void tcp_tick(void);
cs_error corenetwork_ipc_init(void);

static void tcp_tick_task(void *arg) {
    (void)arg;
    for (;;) {
        task_sleep(task_current(), 100000000ull);  // 100 ms
        tcp_tick();
    }
}

int module_init() {

    list_init(&dev_list);
    list_init(&interface_list);

    for (int i = 0; i < network_device_type_count; i++)
        devIDs[i] = 0;

    tcp_init();
    corenetwork_register_tests();
    corenetwork_tcp_register_tests();

    // Drive TCP retransmission / TIME-WAIT timers. The tick task is a kernel
    // task like CoreInput's reader; task_sleep deschedules between ticks.
    cs_id tick_id = 0;
    if (task_create_kernel("corenetwork_tcp_tick", task_permissions_kernel, &tick_id) == CS_OK)
        task_start_kernel(tick_id, tcp_tick_task, NULL);

    // Publish the generated SysIPC dispatch table for service clients.
    cs_error ipc_err = corenetwork_ipc_init();
    if (ipc_err != CS_OK)
        DEBUG_PRINT("[CoreNetwork] SysIPC endpoint registration failed\r\n");

    return 0;
}