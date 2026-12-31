// Minimal Cardinal wasm service fixture. Compiled with host Clang to
// wasm32-freestanding; imports are resolved by the in-OS WasmVM host table.
__attribute__((import_module("cardinal"), import_name("log")))
extern void host_log(int value);

__attribute__((import_module("cardinal"), import_name("ipc_call")))
extern int host_ipc_call(int endpoint, int op, int arg);

int service_main(int x)
{
    host_log(x + 10);
    return host_ipc_call(1, 2, x * 2);
}
