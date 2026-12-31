# Cardinal;
An extremely modular, security oriented microkernel operating system based on a cleanup and partial rewrite of the Cardinal operating system.

## Building

The toolchain is **Clang/LLVM** targeting freestanding `x86_64-elf` (clang is a
native cross compiler, so no separate GCC/binutils cross build is needed). A
repo-local conda environment under `scripts/devenv/` provides clang, lld,
llvm-tools, cmake and ninja.

```bash
# One-time: build the local toolchain environment (./.devenv)
./scripts/devenv/setup.sh

# Each build session: put the toolchain on PATH
source ./scripts/devenv/activate.sh

# Build everything (host sign_exec tool + kernel + modules)
./scripts/build.sh
```

`scripts/build.sh` is a thin wrapper around the two CMake builds it runs:

```bash
# 1. host-side signing tool
cmake -S utils -B utils_build -G Ninja && cmake --build utils_build
# 2. the OS itself
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_SYSTEM_NAME=Generic -DCMAKE_C_COMPILER=clang -DCMAKE_ASM_COMPILER=clang
cmake --build build
```

Artifacts land in `build/`: `kernel/kernel.bin` and the signed `*.celf` modules
(also staged under `build/ISO/isodir/boot/`).

See `scripts/devenv/README.md` for details and the optional system packages
(qemu/grub/mtools/xorriso) needed to build a bootable ISO.

To generate a custom kmod signing key, use:
```bash
printf kerneltest0 | xxd -pu > KMOD_HMAC_Key.txt
```
replacing kerneltest0 with your desired source string

## Changing the target
To set the target, in the root CMakeLists.txt:
SET_PLATFORM( ARCH, PLATFORM )

Possible values for ARCH:
- "x86_64"

Possible values for PLATFORM:
- "pc"

## Network stack

`servers/CoreNetwork` implements Ethernet framing, IPv4 (checksums, routing via
netmask/gateway), ARP (reply + outbound resolution with cache aging), ICMP echo
request/reply, UDP (bind/send/receive dispatch), RDT reliable delivery over UDP,
a DHCP client (`cardinal.dhcp` cmdline), a DNS A-record resolver, and an IPv4
TCP stack (active/passive open, in-order delivery with out-of-order reassembly,
Go-Back-N retransmission, FIN/TIME-WAIT teardown). Interfaces start unconfigured
until given a static `cardinal.ip=A.B.C.D` or `cardinal.dhcp`. CoreNetDebug
exposes cmdline-gated UDP echo (1337) and RDT upload (1338) endpoints; host
tooling is `scripts/cardinal-net.py ping|upload` and the QEMU regressions
`scripts/run-net-qemu.sh` / `scripts/run-drivers-qemu.sh`.

## Device Support Status

### Storage
- **AHCI**: controller bring-up, port init, IRQ handling.
- **NVMe**: controller + admin/IO queues, IDENTIFY, PRP reads/writes, registers
  namespaces with CoreStorage.
- **virtio-blk**: single request queue, 3-descriptor chain, registers with
  CoreStorage.
- **USB mass storage**: registers with CoreStorage.

### Networking
- **e1000 / e1000e**: legacy descriptor rings for 82540EM and 82574L, MSI or
  polling RX pump, registers with CoreNetwork.
- **VirtioNet**: virtio-net with RX/TX queues and MSI/poll task.
- **RTL8139 / RTL8169**: register with CoreNetwork.
- **Intel WiFi**: firmware/device scaffolding, no full 802.11 stack yet.

### Display / Input
- **Linear framebuffer**: fallback display registered with CoreDisplay.
- **VirtioGpu**: virtio-gpu scanout registered with CoreDisplay.
- **Intel HD Graphics**: Haswell/Ironlake scaffolding.
- **PS/2**: keyboard + mouse register with CoreInput.
- **USB HID**: keyboard/mouse over USB.
- **VirtioInput**: keyboard, mouse, and absolute tablet register with CoreInput.

### Audio
- **Intel HDAudio**: controller reset, CORB/RIRB, codec graph/endpoint
  enumeration, playback stream + tone path, volume/mute, jack/state polling,
  registers cards with CoreAudio.
- **USB Audio**: not yet ported.

### Misc
- **VirtioRng**: entropy source (`virtio_rng_bytes`).
- **VirtioConsole**: single-port RX/TX console with banner and poll task.
- **USB UHCI / EHCI / xHCI**: host controllers + HID/hub/storage/serial class
  drivers.

## Microkernel transition

- `modules/SysIPC` provides capability handles (`__cap`-typed when compiled by
  TinyCC, plain `uint64_t` on host Clang), per-task capability tables, named
  endpoints, oneway calls, shared-memory region capabilities with mapped
  shared-buffer fields, and generated dispatch tables.
- CELF modules and user images are HMAC-verified before mapping; TinyCC emits
  stack canaries for framed functions; SysTest includes SMP concurrency stress
  coverage.
- `tools/dispatchgen/dispatchgen.py` generates C request/reply structs, client
  stubs, and server dispatch tables from `.iface` IDL (including `cap`,
  `oneway`, and bounded `shared bytes` fields).
- TinyCC implements the microkernel C dialect: capability type checking,
  `must_check`, real weak/visibility/section/naked/interrupt/export attributes,
  atomic operations with memory ordering, GS-relative per-core storage, and
  `__user`/`__kernel`/`__shared`/`__dma`/`__mmio` qualifiers.
- `servers/inc/CoreNetwork/corenetwork.iface` wraps the CoreNetwork UDP-send API;
  CoreNetDebug uses the generated client stub.
- See `docs/architecture/microkernel-transition.md` for the phased plan.

## Self-hosting experiments (branch `selfhost-experiments`)

Rather than porting GCC/Clang, this branch prototypes three small in-OS
approaches, each a loadable CELF module with SysTest coverage:

- **TinyCC** (`servers/TinyCC`): a ~6.5k-line C-subset compiler that emits native
  x86-64 ELF directly (no assembler/linker), runs compiled code on-device,
  completes an on-device two-stage self-compilation bootstrap (stage-1 builds
  stage-2, stage-2 builds a working stage-3 compiler), compiles the real
  kernel/common C sources on-device, assembles the boot/trampoline stubs with a
  tiny in-tree assembler, implements the microkernel C dialect (capabilities,
  attributes/sections, atomics, per-core GS addressing, address-space
  qualifiers), and links them into a bootable kernel image
  (`build/kernel/kernel-tinycc.bin`) that boots the full OS.
- **WasmVM** (`servers/WasmVM`): a ~1.6k-line wasm32 interpreter with explicit
  host-import resolution (`wasm_load_ex`); host Clang
  compiles C to wasm32 and the OS executes it with a small sandboxed VM.
- **Forth** (`servers/Forth`): a ~800-line extensible stack-language runtime
  for scripting/shell-style on-device development, including a cmdline-gated
  interactive Forth REPL over COM1 (`cardinal.forth`).

See `docs/architecture/self-hosting-approaches.md` for design, measured sizes,
verified capabilities, limitations and recommendations.

