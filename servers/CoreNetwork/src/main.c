/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdlist.h>
#include "net_priv.h"
#include "CoreNetwork/driver.h"

extern list_t dev_list;
extern list_t interface_list;
extern int devIDs[network_device_type_count];

void corenetwork_register_tests(void);
cs_error corenetwork_ipc_init(void);

int module_init() {

    list_init(&dev_list);
    list_init(&interface_list);

    for (int i = 0; i < network_device_type_count; i++)
        devIDs[i] = 0;

    corenetwork_register_tests();

    // Publish the generated SysIPC dispatch table for service clients.
    cs_error ipc_err = corenetwork_ipc_init();
    if (ipc_err != CS_OK)
        DEBUG_PRINT("[CoreNetwork] SysIPC endpoint registration failed\r\n");

    return 0;
}