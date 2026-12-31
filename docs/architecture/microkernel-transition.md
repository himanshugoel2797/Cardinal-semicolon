# Cardinal microkernel transition

Status: architecture / migration plan for branch `arch-rethink` (base `9af4aed`
plus cherry-picked C fixes). The June 2026 Lisp rewrite is deliberately rejected:
this branch keeps the C/CELF architecture and evolves it toward a capability-based
microkernel.

Implemented so far on this branch:

- **Phase 0**: cherry-picked the post-`9af4aed` C fixes (clang/lld build, SMP,
  network/UDP/RDT, USB, tests) and fixed cross-host linking, `mana` build, and
  `CoreDriver` module alignment.
- **Phase 1 (kernel-resident stage)**: `modules/SysIPC` provides per-task
  capability tables and named endpoints with generation-tagged handles;
  `tools/dispatchgen/dispatchgen.py` generates request/reply structs, opcodes,
  client stubs, size-checking wrappers, and server dispatch tables from `.iface`
  IDL. SysIPC + generated-interface SysTest suites pass.
  - The microkernel C dialect is implemented in TinyCC and OS headers:
    `__cap` capability types with implicit-conversion diagnostics and
    `__must_check`; real `weak`/`visibility`/`section`/`aligned`/`naked`/
    `interrupt`/`export`/`entry` attributes (including custom ELF sections and
    kernel-image symbol metadata); `__atomic_*`/`__sync_*` operations with
    memory ordering and `__barrier()`; GS-relative `__percore`/`__thread`/TLS
    addressing; `__user`/`__kernel`/`__shared`/`__dma`/`__mmio` qualifiers
    (with `__user` dereference rejection and MMIO intrinsics); and IDL
    `cap`/`oneway`/`shared bytes` support with `ipc_call_oneway` and
    `ipc_shared_buf_t` bounds checks. See
    `docs/architecture/self-hosting-approaches.md` for details and tests.
- **Phase 2 (kernel-resident stage)**: `servers/inc/CoreNetwork/corenetwork.iface`
  generates the CoreNetwork UDP-send/ping interface; CoreNetwork registers the
  generated dispatch table and CoreNetDebug's UDP echo handler calls the
  generated `corenetwork_udp_send` client stub through SysIPC. QEMU virtio-net
  UDP echo and RDT upload pass. (`udp_bind`/`rdt_listen` still use direct
  callbacks until the event/capability model is added; moving servers out of
  ring 0 remains Phase 3/4.)
- **Network stack completion**: `servers/CoreNetwork` now includes outbound ARP
  resolution with cache aging, interface configuration/routing, DHCP client
  (`cardinal.dhcp`), DNS A-record resolver, outbound ICMP echo, and an IPv4 TCP
  stack (active/passive open, OOO reassembly, Go-Back-N retransmit, FIN/TIME-WAIT)
  with SysTest suites. QEMU live checks cover static-IP and DHCP-booted UDP echo +
  RDT upload, and TCP loopback/retransmit tests pass in-OS.
- **Driver ports**: ported the June Lisp-only drivers back to C: NVMe,
  e1000/e1000e, virtio-blk, virtio-input (keyboard + absolute tablet), virtio-rng,
  virtio-console, and the HDAudio playback/endpoint/volume path with CoreAudio
  registry integration. `CoreDriver` now iterates PCI devices and binds the first
  matching `devices.txt` rule per device; `virtio_common` BAR mapping no longer
  drops low address bits (which previously aliased unaligned virtio BARs).

## 1. Current state / baseline

### 1.1 Boot and module loading

The kernel is a small loader plus a symbol table, and nearly everything else is a
CELF module loaded into ring 0:

- `kernel/src/load_script.c` parses the initrd scripts and executes
  `LOAD:`/`CALL:`/`USER:` lines. `module_load()` finds the file with
  `Initrd_GetFile()`, copies the ELF payload from `ModuleHeader.data` into a
  64-byte-aligned buffer, calls `elf_load()`, then calls the returned entry
  point (`module_init`) directly in the kernel's address space.
- `kernel/src/elf.c` only accepts relocatable ELF (`ET_REL`) and loads sections
  in place. It resolves undefined symbols against the global `symboldb`
  (`symboldb_add` / `symboldb_findmatch` in `kernel/src/symbol_db.c`), performs
  x86-64 relocations (`R_AMD64_PC32`, `PLT32`, `GOTPCREL`, etc.), and adds every
  non-hidden, non-local function to the global symbol database. There is no
  per-module namespace or protection boundary.
- `loadscript.txt` loads the kernel support modules (`SysDebug`, `SysTest`,
  `SysReg`, `SysPhysicalMemory`, `SysVirtualMemory`, `SysMemory`,
  `SysInterrupts`, `SysMP`, `SysGdb`, `SysFP`, `SysTimer`, `SysObj`, `SysUser`,
  `SysTaskMgr`) and calls their init functions (`acpi_init`, `pci_reg_init`,
  `intr_init`, `mp_init`, `mem_init`, etc.).
- `servicescript.txt` loads `SysIPC` first (so servers/clients resolve the IPC
  symbols), then the service/driver stack (`CorePower`, `CoreStorage`, `tarfs`,
  `cardfs`, `CoreDisplay`, `CoreAudio`, `CoreInput`, `ps2`, `CoreNetwork`,
  `CoreNetDebug`, `CoreUsb`, USB class drivers, `CoreDriver`) and calls
  `coredisplay_postinit`, `task_release_aps`, `test_run_all`,
  `task_end_syscall`. `#USER:./mana.celf` is commented out.
- `CoreDriver` (`servers/CoreDriver/src/main.c`) reads `devices.txt`, matches
  PCI IDs/classes against `HW/PCI/<idx>` keys from `modules/SysReg/src/pci.c`,
  loads the matching `.celf` via `elf_load()`, and calls its entry point with
  the ECAM address directly (`entry_pt_real((void *)ecam_addr)`). The intended
  `task_create_kernel` path is only a comment.
- `apscript.txt` brings up APs; APs stay parked in `mp_signalready()` until
  `CALL:task_release_aps` because the kernel module loader is single-threaded.

### 1.2 Signing

`utils/sign_exec` uses `BuildModuleHeader()` in `libs/module_lib/module.c` to
wrap an ELF in a `ModuleHeader` (`magic="CELF"`, names, versions, `module_nid`,
`key_hash`, HMAC `hash`, payload). `VerifyModule()` is implemented in the same
file and `kernel/kernel.bin` links `cardinal_module`, but **the kernel loader does
not call it**: `module_load()` never checks the header or HMAC, and
`module_user_load()` hands `hdr->data` straight to `task_startnew_user()`.
`notes/AUDIT.md` also records that the HMAC is non-standard and assumes a
32-byte key. `KMOD_HMAC_Key.txt` and `SERV_HMAC_Key.txt` are checked-in dev
keys. Signing exists, but verification is not yet a load boundary.

### 1.3 Tasks, address spaces, syscalls

- `modules/SysTaskMgr/src/task.c` implements a shared-nothing scheduler: one
  run queue per core, tasks created on/owned by one core, `task_create_kernel`,
  `task_start_kernel`, `task_end_kernel`, `task_yield`, and sleep/monitor.
  `task_create_syscall` creates `task_permissions_none` tasks that transition
  to user mode via `syscall_touser`; `task_startnew_user()` loads an `ET_EXEC`
  image with `user_elf_load()` (`modules/SysTaskMgr/src/user_elf_loader.c`).
- Each `process_desc_t` already has a `descriptors[MAX_DESCRIPTOR_COUNT]` table
  (`modules/SysTaskMgr/inc/task_priv.h`) with `map_entry_t` and
  `resource_entry_t` (state + `DescriptorResourceFreeAction`). That is a useful
  seed for a capability table, but it is currently used for memory mappings and
  exit cleanup, not for authority. `read_descriptor()` panics on a bad ID
  rather than returning an error, which is not acceptable for a user-facing
  handle lookup.
- Address spaces use `vmem_create`/`vmem_map`/`vmem_unmap`
  (`modules/inc/SysVirtualMemory/vmem.h`). The upper half of every PML4 is the
  shared kernel mapping; user mappings use `vmem_flags_user`. Cross-core TLB
  shootdown exists (`vmem_shootdown`/`vmem_smp_init`).
- `modules/SysUser/src/platform/x86_64/syscall.c` implements `SYSCALL` dispatch:
  256 entries per set, 128 sets, selected by `r12` (number) and `r13` (set),
  with a per-core TLS `syscall_state_t` saved/restored across tasks
  (`syscall_getfullstate`/`syscall_setfullstate`). `syscall_sethandler()` fills
  the global `syscall_funcs` table; `syscall_set_syscallset()` fills the current
  TLS table. `openspecialset_syscall()` in `task.c` exposes the default table
  for a requested set. `cs_syscall.h` numbers now match `task.c`'s registrations
  (nanosleep=1, task_map/updatemap/unmap=2..4, task_create/start/end=5..7,
  openspecialset=8, debug serial write=9); the entry path loads
  `syscall_set_table[r13]` correctly (indexed by set) before indexing the
  handler by r12. There are still no IPC, capability, or user-driver syscalls.

### 1.4 Servers and drivers today

Every `Core*` server and every driver is ring-0 code loaded by the scripts or
`CoreDriver`. Communication is direct C function calls through structs of
callbacks and global lists:

- `servers/CoreNetwork`: `network_register(network_device_desc_t *, void **)`
  and `network_rx_packet()` in `net_dev.c`; `udp_bind`/`udp_unbind`/
  `udp_send_to` in `udp.c`; `rdt_listen` in `rdt.c`. Public headers are
  `servers/inc/CoreNetwork/{driver,udp,rdt,net}.h`.
- `servers/CoreNetDebug/src/main.c` calls `udp_bind(1337, ...)` and
  `rdt_listen(1338, ...)` directly (echo replies go through the generated
  `corenetwork_udp_send` client stub, see Phase 2); it is cmdline-gated by
  `cardinal.netdbg`.
- `CoreDisplay` (`display_register`), `CoreInput` (`input_device_register`),
  `CoreStorage` (`storage_register_blockdev`/`storage_register_fsprovider`),
  `CorePower` (`pwr_register`/`pwr_sendevent_g`/`_d`), and `CoreUsb`
  (`usb_register_hostcontroller`) all use global spinlock-protected lists/queues
  and synchronous driver callback pointers.
- Drivers allocate IRQs via `interrupt_allocate()`/`interrupt_register_handler()`
  (`SysInterrupts`), map MMIO via `vmem_phystovirt(..., vmem_flags_uncached)` /
  physical BAR addresses from PCI config or the registry, and allocate DMA
  buffers with `physmem_alloc()`.

### 1.5 Known limitations

1. No isolation between kernel, servers, and drivers: any module can call any
   exported kernel symbol and touch any kernel global or MMIO address.
2. Direct symbol-resolved calls replace any interface boundary; a signature or
   struct change is a build-time ABI break, not a protocol version.
3. No user-space IPC or capability objects; no endpoint, send/receive, or
   capability transfer primitive.
4. No capability enforcement: registry (`SysReg`) and object store (`SysObj`)
   are ambient global key-value stores; IRQs, MMIO, and DMA are ambient
   resources.
5. Module signature verification is now wired into `module_load`,
   `module_user_load` and CoreDriver's driver loader (HMAC with the dev keys
   generated from `KMOD_HMAC_Key.txt`/`SERV_HMAC_Key.txt`; a public-key or
   rotation scheme and per-module key policy are still future work). Direct
   test/tool calls to `user_elf_load`/`elf_load` bypass the CELF header.
6. Syscall numbering is inconsistent and the syscall table is a flat global
   function-pointer table; there is no per-task syscall gating beyond a stub.
7. Boot-time `devices.txt` binding is hard-coded in `CoreDriver`; the service
   set is fixed by `servicescript.txt`; there is no service manager.

### 1.6 What Phase 0 / cherry-picks added on this branch

The branch keeps the C architecture and carries the post-`9af4aed` C fixes:
clang/lld build and CI, aligned module loading/vectorization fixes
(`kernel/src/load_script.c`, `kernel/src/elf.c`, `CoreDriver`), larger kernel
stacks, SMP per-core run queues and TLB shootdown, lock fixes, PCI bridge
enumeration and MSI handling, UDP/RDT/`CoreNetDebug`, network driver fixes,
in-OS SysTest suites and death-test harness, and the host test suite. The
existing host tests (`scripts/run-tests.sh`), SysTest (`scripts/run-tests-qemu.sh`),
and network test (`scripts/run-net-qemu.sh`) are the regression gates this plan
must preserve.

## 2. Target architecture

### 2.1 Kernel responsibilities

The kernel keeps only mechanisms that must be trusted or that mediate hardware:

- **Address spaces and memory**: physical frame allocation (`SysPhysicalMemory`),
  per-task `vmem_t`, map/unmap/permission checks, TLB shootdown, page-zeroing,
  and pinning for DMA. User mappings are explicit; no kernel pointer is ever
  accepted from a user without copy-in/copy-out validation.
- **Threads and scheduling**: existing per-core run queues and `process_desc_t`
  model, task creation/start/exit, timers/sleep, blocking/wakeup for IPC, and a
  watchdog or timeout path so a wedged server cannot hang the system forever.
- **IPC endpoints**: kernel objects for synchronous call/reply and one-way
  send; endpoints have bounded queues, sender/receiver blocking, and optional
  shared-memory transfer. No service-name lookup in the kernel.
- **Capability tables**: one table per task, opaque handles, rights bitmask,
  object type/destructor, grant/derive/revoke/release, and automatic release on
  task exit. Handles are validated without panicking.
- **Hardware grants**: interrupt objects (vector, controller routing, EOI),
  MMIO region objects (physical range, size, cache/execute attributes), and DMA
  buffer objects (pinned physical frames, direction). The kernel programs the
  page tables/IOMMU; a driver never gets raw access to IDT/IOAPIC/PCI config or
  arbitrary physical memory.
- **Module loading/verification**: a single verified load path for CELF
  containers. The kernel verifies HMAC (and later a verify-only public-key
  scheme) before decompressing/mapping anything; kernel-resident bootstrap
  modules use the current relocatable loader, user services use a verified
  user-image loader into a fresh address space.
- **Bootstrap only**: early `Sys*` modules (`SysDebug`, `SysReg`,
  `SysPhysicalMemory`, `SysVirtualMemory`, `SysMemory`, `SysInterrupts`, `SysMP`,
  `SysFP`, `SysTimer`, `SysTaskMgr`, `SysUser`, `SysTest`) remain privileged
  initially because they provide the mechanisms above. `SysReg`'s hardware
  inventory (ACPI/PCI) can later be exported as read-only data or a
  boot-info capability; `SysObj` should not become a global cross-domain
  registry.

### 2.2 Capability model

A capability is an opaque 64-bit handle:

```
bits 63..32: generation (bumped whenever a slot is reused)
bits 31..0 : slot index in the task's capability table
```

Each table entry holds `{ object*, type, rights, generation }`. Object types
include endpoint, memory/frame, shared-memory region, IRQ, MMIO region, DMA
buffer, task/process, and service/bootstrap endpoint. Rights are attenuated on
grant/derive (`CALL`, `SEND`, `RECV`, `MAP`, `READ`, `WRITE`, `GRANT`, `REVOKE`,
`RELEASE`, type-specific bits). `release` is idempotent, drops the reference, and
runs the object destructor (unmap, free IRQ, unpin DMA, wake waiters); task exit
releases the whole table. A stale or wrong-type handle returns
`CS_INVALIDARG`/`CS_BADCAP`, never a panic. There is no ambient global registry
across domains: names live in the user-space service manager, and a task reaches
a service only through a capability it was given (or through the service
manager's directory endpoint).

### 2.3 Synchronous IPC and generated C dispatch

The IPC primitive is a synchronous call: client packs a request into a
fixed-layout message, invokes the endpoint capability with an opcode, blocks
until the server replies (or timeout/cancel), and receives a fixed-layout reply.
Small inline payloads avoid allocation; larger buffers are passed as shared
memory capabilities. One-way send is a variant for events/notifications.

Interfaces are declared in a small IDL and compiled by a generator into static C,
not interpreted at runtime. Proposed layout:

- Actual layout: `servers/inc/CoreNetwork/corenetwork.iface` and
  `modules/SysIPC/test/ipc_test.iface` are compiled by
  `tools/dispatchgen/dispatchgen.py` (host Python tool invoked from CMake) into
  `build/generated/*_iface.{h,c}`. Interfaces use methods, fixed-width scalar
  parameters, and bounded `bytes` arrays.
- The generator emits:
  - opcode constants (`CS_OP_CORENETWORK_UDP_BIND`, ...);
  - fixed-layout request/reply structs with no raw pointers in the wire format
    (`ipc_shared_buf_t` has compile-time size/alignment assertions in `ipc.h`);
  - typed client stubs (`corenetwork_udp_bind(cap, ...)`) that pack, invoke
    `ipc_call()` (or `ipc_call_oneway()`), and unpack; generated stubs and
    runtime APIs are `MUST_CHECK`;
  - a server handler table (`ipc_dispatch_entry_t`) with opcode, expected
    request/reply size, oneway flag, and handler function pointer;
  - size/bounds-checking wrappers that reject wrong sizes, invalid shared
    buffer lengths, invalid embedded `in cap` handles (via
    `ipc_cap_is_valid`), and unknown opcodes; generated headers also
    `_Static_assert` every struct's size/alignment. Shared buffers are backed
    by real region capabilities (`ipc_region_create`/`ipc_region_map`) mapped
    into the kernel and validated via `ipc_region_cap_validate`. `cap` fields
    are still opaque handles (TinyCC type-checks them); grant/translation of
    embedded capabilities and per-operation rights metadata remain future work.
  - CELF module and user-image loading verifies the HMAC signature against
    the generated kernel/service keys before mapping; tampered modules are
    rejected. TinyCC emits per-function stack canaries with `ud2` on
    corruption, and SysTaskMgr has an SMP atomics/spinlock stress test.
- Generated code is ordinary C compiled into the existing CELF modules, so the
  toolchain, CI, SysTest, and host tests all apply unchanged.

This replaces the rejected Lisp dynamic layer because it gives static ABI and
size checking at build time, no evaluator/GC/allocator in the IPC path,
deterministic behavior under SMP, generated dispatch tables that can be
audited and tested, and one source of truth for both client and server stubs.
Capability checks stay explicit in C rather than being hidden behind a dynamic
object system.

### 2.4 Driver and service model

- `CoreNetwork` becomes a service with generated interfaces for UDP
  (`bind`, `unbind`, `send_to`, receive delivery) and RDT (`listen`), backed by
  the existing `udp.c`/`rdt.c` logic. NIC drivers register a network device
  through a generated driver interface (`tx`, `link_status`, RX event) and
  receive IRQ/DMA/MMIO capabilities.
- `CoreNetDebug` is a client of the CoreNetwork UDP/RDT interfaces (and later a
  user-space service).
- `CoreDisplay`, `CoreInput`, `CoreStorage`, `CoreAudio`, `CoreUsb`, and
  `CorePower` each expose generated register/query/event interfaces instead of
  public callback structs. Class drivers (e.g. `usb_hid`, `usb_storage`,
  `ahci`, `ps2`, `virtio/net`) are separate tasks/services bound to a controller
  endpoint.
- `CoreDriver` evolves into (or is replaced by) a user-space **service manager**
  that owns `devices.txt`-style binding rules, creates MMIO/IRQ/DMA capabilities
  for a matched device, spawns the driver with only those capabilities, and
  hands its endpoint to the relevant Core* service.

### 2.5 Boot/load flow evolution

- Kernel `loadscript.txt` and `apscript.txt` remain for early kernel bring-up.
- Keep signed CELF for both bootstrap modules and user services. The container
  carries the signature; the kernel has one verification choke point.
- Replace `servicescript.txt`/`devices.txt` interpretation by the kernel with a
  signed **init/service-manager** image loaded as the first user task with a
  bootstrap endpoint capability. The service manager reads a manifest (the
  evolved service/device lists), verifies/loads signed service images via a
  kernel `spawn`/image-capability path, and grants each task its endpoint and
  device capabilities.
- Kernel-resident services remain loadable through `servicescript.txt` during
  Phases 2–4; each moved service is deleted from the kernel script when it
  becomes a user task.

## 3. Phased migration plan

### Phase 0 — branch, cherry-picks, toolchain, CI (done on this branch)

- `arch-rethink` from `9af4aed` with C fixes; clang/lld CMake build,
  `scripts/build.sh`, host tests, SysTest, QEMU smoke/network scripts, GitHub
  Actions workflow (build + in-OS tests under TCG).
- Acceptance: `cmake --build build`, `scripts/run-tests.sh`, and
  `ACCEL=tcg scripts/run-tests-qemu.sh` pass; no Lisp runtime reintroduced.

### Phase 1 — SysIPC capability/endpoint runtime + dispatch generator (implemented, kernel-resident stage)

Implemented on this branch:

- `modules/SysIPC` (`modules/inc/SysIPC/ipc.h`) with a bounded global endpoint
  table, lazily allocated per-task capability tables keyed by `task_current()`,
  generation-tagged opaque handles, release, duplicate/opcode/size validation,
  and lock-free handler invocation (re-entrant IPC is tested). Limitations kept
  explicit in the header: synchronous calls execute the handler in the caller's
  context (no blocking queues/timeout yet), cap tables are not reclaimed on task
  exit, and task ids are capped at 1023.
- `tools/dispatchgen/dispatchgen.py` + 57 host tests; CMake generates
  `build/generated/corenetwork_iface.{h,c}` and `ipc_test_iface.{h,c}`.
- `modules/SysIPC/src/tests.c` registers 4 SysTest cases: roundtrip/rejections/
  nested re-entry/generated dispatch.
- `servicescript.txt` loads `SysIPC.celf` first so servers/clients resolve the
  IPC symbols.

Still to do for the full Phase 1 target: attach capability tables to task exit
cleanup, add blocking send/receive queues and timeouts, wire IPC/capability
syscalls in `SysUser` + `libs/syscalls/cs_syscall.h` (and fix the existing
`nanosleep`/`endtask` numbering mismatch), and add rights enforcement.

Acceptance criteria met for the kernel-resident stage: generator host tests and
`scripts/run-tests.sh` pass; in-OS SysTest reports `121 tests, 0 failed` on
KVM/SMP=2 (118 normal tests plus 3 death tests listed as SKIP without the
harness), including `SysIPC.roundtrip`, `SysIPC.rejections`,
`SysIPC.nested_reentry`, `SysIPC.generated_dispatch`; malformed opcode/size or
bad capability returns an error, never a panic.

### Phase 2 — wrap real services behind generated interfaces (implemented for CoreNetwork UDP send)

Implemented on this branch:

- `servers/inc/CoreNetwork/corenetwork.iface` defines `udp_send` and `ping`.
- `servers/CoreNetwork/src/ipc.c` implements the generated handlers and registers
  the generated `corenetwork_dispatch` table via `ipc_endpoint_create`.
- `servers/CoreNetDebug/src/main.c` looks up the `corenetwork` endpoint and sends
  its UDP echo replies through the generated `corenetwork_udp_send` client stub;
  the generated wrapper validates request/reply sizes before invoking
  `udp_send_to`.
- `scripts/run-net-qemu.sh` boots `net-image` with virtio-net/QEMU user
  networking, waits for NIC registration + CoreNetDebug, sends the UDP echo 1337
  probe from inline Python, and verifies RDT upload 1338 via
  `scripts/cardinal-net.py` with a numeric host/guest digest comparison.

Still to do: `udp_bind`/`rdt_listen` remain direct callbacks (they need the
event/capability delivery model), and no driver has moved out of ring 0 yet.
Acceptance verified: existing `CoreNetwork` SysTest cases pass, the generated
dispatcher path is exercised by the live echo test, and `run-net-qemu.sh`
reports `RESULT: PASS` on KVM/SMP=2. CI runs it under TCG with a longer boot
budget.

### Phase 3 — user-space service loading and IPC syscalls

Deliverables: verified user image loading (CELF wrapper + `user_elf_loader.c`
mapped into a fresh `vmem_t` with user flags and guarded stack); SysUser IPC and
capability syscalls wired through per-task syscall sets; first service moved out
of ring 0 — `CoreNetDebug` (no MMIO/IRQ, ideal first mover) — running in user
mode and calling `CoreNetwork` over a granted endpoint capability while
`CoreNetwork` remains kernel-resident. Add task-kill/fault isolation path.

Acceptance criteria: `CoreNetDebug` runs in a user address space and cannot
access kernel memory (death test for a user fault kills only that task, kernel
survives); network echo/upload still pass via `run-net-qemu.sh`; user service
has no symbol-resolved kernel calls; SysTest covers syscall ABI, capability
rights, and task exit cleanup; TCG/KVM SMP boots stay clean.

### Phase 4 — move drivers/services out, grants, service manager

Deliverables: move `CoreNetwork` and at least one NIC driver (`virtio-net`)
out; MMIO/IRQ/DMA capability objects and grant syscalls; `CoreDriver` becomes a
user-space service manager consuming a manifest (evolved `devices.txt`) and
spawning drivers with exactly their BAR/IRQ/DMA caps; move `CoreDisplay`,
`CoreInput`, `CoreStorage`, `CoreUsb`, `CorePower`, `CoreAudio` incrementally,
plus `ps2`/`virtio`/USB drivers as needed. Kernel remains responsible for PCI
enumeration/boot info and granting, not for policy.

Acceptance criteria: `CoreNetDebug` + `CoreNetwork` + `virtio-net` all user
tasks; `run-net-qemu.sh` passes; `devices.txt` is read by the service manager,
not the kernel; MMIO mapping is capability-gated and W^X/NX enforced; IRQ
capability can be revoked and the vector is not directly exposed; DMA buffers
are pinned and released; a driver lacking an MMIO/IRQ cap fails cleanly; boot
reaches the service manager on TCG/KVM with SMP=2.

### Phase 5 — harden, verify, audit, remove legacy paths

Deliverables: wire `VerifyModule()` into every CELF load path (kernel and user),
bound header/payload lengths before verification/decompression, constant-time
tag compare, key rotation plan, and later verify-only public-key signing;
remove direct symbol-resolved registration APIs from service/driver public
headers (or make them kernel-internal); remove arbitrary `elf_resolvefunction`
usage from services; shrink `SysReg`/`SysObj` to boot data or user services;
expand SysTest/death tests and fuzz IPC dispatch/capability paths; update
`notes/AUDIT.md` and this document.

Acceptance criteria: no service/driver calls another domain via a raw symbol
pointer (grep gates in CI); every loaded image is verified before mapping;
host tests, SysTest, QEMU network, and SMP regression all pass; threat model and
known limitations are documented and reviewed; legacy direct-call paths are
removed, not just deprecated.

## 4. Security model

- **CELF HMAC**: `sign_exec` → `BuildModuleHeader()` computes `key_hash` and an
  HMAC over header+payload; `VerifyModule()` checks magic, key hash, and HMAC.
  The transition must call `VerifyModule()` (or a hardened successor) in the
  single kernel load path before `elf_load`/user mapping, validate
  `uncompressed_len`/`elf_len` and alignment, and reject unverified modules.
  Note the audit findings: the current HMAC is non-standard and reads 32 key
  bytes; symmetric keys embedded in the kernel are extractable, so a future
  verify-only public-key signature is preferable. Existing key files are dev
  keys, not production secrets.
- **Kernel/user separation**: user mappings use `vmem_flags_user`; the kernel
  half is supervisor-only but mapped in every address space (no KPTI). Syscalls
  copy in/out bounded data, validate handles/rights, and never trust user
  pointers or sizes. A user fault kills/exits the task and releases its
  capabilities; it must not panic the kernel. Death tests in `SysTest` should
  pin this behavior.
- **Least authority**: each task receives only endpoint/device caps it needs;
  no ambient global registry across domains; service names resolved by the
  service manager; rights attenuated on grant; revocation and exit release are
  mandatory; capability handles use generation counters to prevent stale-handle
  reuse; per-task limits bound table/queue growth.
- **MMIO/DMA/IRQ**: MMIO caps describe a physical range and attributes and are
  mapped only into the owning task; DMA caps pin frames and direction (an IOMMU
  is not assumed today, so QEMU/virtio physical DMA is a documented limitation);
  IRQ caps own allocation/routing/EOI so a driver cannot reprogram the
  IDT/IOAPIC or spoof another device's interrupt.
- **Threat model / limitations**: before Phase 5, ring-0 services/drivers and
  unverified modules are fully trusted; a malicious signed module still gets
  whatever caps it is granted; the kernel itself is only as trustworthy as
  boot chain (GRUB/UEFI secure boot is not integrated here); DMA-capable
  devices can attack memory without an IOMMU; physical access and side channels
  are out of scope; `SysReg`/`SysObj` global stores are a temporary trusted
  surface until moved behind capabilities.

## 5. Testing strategy

- **Host unit tests** (`tests/`, `scripts/run-tests.sh`): keep checksum, SHA-256,
  HMAC, and time tests; `tools/dispatchgen/tests/test_dispatchgen.py` covers
  parsing, validation errors, deterministic output, and a host-compiled
  generated-code smoke test. Run both in CI and locally without the cross
  toolchain.
- **Generator tests**: compile generated client/server code with the host
  compiler, assert request/reply layout and dispatch table entries, reject
  malformed IDL and oversized fields; test deterministic regeneration.
- **In-OS SysTest** (`modules/SysTest`, `scripts/run-tests-qemu.sh`): register
  new suites from `module_init` using `test_register` (`TEST_RUN_INLINE`,
  `TEST_RUN_TASK`, `TEST_RUN_PERCPU`). Add SysIPC capability/endpoint/dispatch
  suites, CoreNetwork generated-interface tests, CoreNetDebug tests, user-task
  fault/isolation tests, and death tests (`scripts/run-deathtests.sh` /
  `scripts/systest-harness.py`, local-only) for invalid handles and user-mode
  faults. Keep existing per-module suites green.
- **QEMU smoke/network**: `scripts/run-qemu.sh` for boot smoke; build
  `net-image` and run `scripts/run-net-qemu.sh` (virtio-net-pci, QEMU user
  networking, `cardinal.ip=10.0.2.15 cardinal.netdbg`, UDP echo 1337 from
  inline Python in the script, RDT upload 1338 via `scripts/cardinal-net.py`
  with a numeric digest check). `scripts/run-drivers-qemu.sh` covers the
  driver-port regression (`drivers-image`) including the e1000e network path.
  Slirp has limited host→guest ICMP, so use UDP/RDT or a TAP/filter-dump
  capture for packet-level checks. Phase 2–4 must keep this exact regression
  green.
- **Acceleration/SMP**: CI uses TCG (`ACCEL=tcg`, generous timeout, SMP=2);
  local runs use KVM when available. Per-CPU tests require SMP>1. Keep the
  shared-nothing per-core run-queue assumptions in mind when adding IPC
  blocking/wakeup (cross-core wakeup must be IPI-safe; task migration is not
  implemented yet).

## 6. Open questions / risks / non-goals

Open questions:

- Exact syscall/object ABI: `notes/core/Syscalls.md` sketches `createobj`,
  `invoke`, `release`, `periodic_invoke`, `watchdog_tick` and object types;
  whether to adopt that full object model or start with the smaller
  endpoint+capability primitive described here needs a decision before Phase 1
  freezes syscall numbers.
- Capability table ownership: extend `SysTaskMgr`'s descriptor table vs a new
  `SysIPC` module with hooks into task create/exit; how to avoid the current
  panic paths and lock ordering issues on SMP.
- IDL syntax/generator language and whether generated files are build-only or
  checked in; versioning rules for interface changes.
- Synchronous IPC policy: timeout/watchdog semantics, cancellation, queue
  bounds, priority, and whether drivers use polling or IRQ-event endpoints.
- Shared-memory grant model vs the "shared address space / page permission
  flip" idea in `notes/core/Microkernel philosophy and implications.md`; SMP
  costs and TLB shootdown behavior.
- DMA/IOMMU story for QEMU and real hardware; PCI BAR/ECAM grant extraction
  from `SysReg`; service-manager failure/restart policy.
- User image format: `notes/core/User Executable Format.md` describes a TAR
  archive with loadscript; `user_elf_loader.c` currently expects `ET_EXEC`.
  Pick one verified CELF-wrapped user format and document it.
- Key management: rotate/remove checked-in HMAC keys, harden HMAC to RFC 2104,
  and plan migration to public-key signatures.
- Whether `SysReg`/`SysObj` survive as kernel services or move entirely to a
  user-space service manager; compatibility of existing scripts/manifests.

Risks: big-bang rewrites (mitigate by the phase gates above); global symbol
database and single-threaded loader constraints; capability lifetime bugs
(stale handles, use-after-free, leak on exit); IPC deadlocks or unbounded
blocking; MMIO cache/attribute mistakes; DMA physical-address assumptions;
service-manager single point of failure; TCG CI timeouts and SMP flakiness;
keeping the network regression (`run-net-qemu.sh`) green throughout.

Explicit non-goals: no Lisp rewrite or dynamic runtime layer; no POSIX
compatibility goal yet (no POSIX sockets/files/process API); no full
move in one step; no SMP task migration; no multi-user authentication or
persistent filesystem redesign; no broad new hardware enablement beyond what
the migration phases need; no removal of SysTest, death-test harness, or the
existing C toolchain/CI.
