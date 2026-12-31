
FILE(GLOB PLATFORM_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/kernel/src/platform/x86_64/pc/*.c" "${CMAKE_CURRENT_SOURCE_DIR}/kernel/src/platform/x86_64/pc/*.S")

SET(PLATFORM_INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/kernel/inc/platform/x86_64/pc/")

SET(PLATFORM_DEFINITIONS "-DMULTIBOOT2")
SET(PLATFORM_C_FLAGS "")
SET(PLATFORM_ASM_FLAGS "")

SET(PLATFORM_CELF_DIR "${CMAKE_CURRENT_BINARY_DIR}/ISO/isodir/boot/")

# Variant ISOs need their own embedded EFI config (BOOTX64.EFI), not just a
# swapped BIOS grub.cfg. Generate each variant's EFI config from its BIOS config
# by replacing the BIOS-only video modules with the EFI video modules used by
# grub_efi.cfg, preserving serial/gfxterm setup.
SET(PC_GRUB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc")
SET(PC_EFI_CFG_DIR "${CMAKE_CURRENT_BINARY_DIR}/ISO")
FILE(MAKE_DIRECTORY "${PC_EFI_CFG_DIR}")
FOREACH(_variant test net dhcp drivers harness forth)
    SET(_variant_cfg "${PC_GRUB_DIR}/grub_${_variant}.cfg")
    FILE(READ "${_variant_cfg}" _variant_text)
    STRING(REPLACE "insmod vbe\n" "" _variant_text "${_variant_text}")
    STRING(REPLACE "insmod vga\n" "" _variant_text "${_variant_text}")
    STRING(REPLACE "insmod video_bochs\n" "" _variant_text "${_variant_text}")
    STRING(REPLACE "insmod video_cirrus\n"
        "insmod efi_gop\ninsmod efi_uga\ninsmod font\n"
        _variant_text "${_variant_text}")
    FILE(WRITE "${PC_EFI_CFG_DIR}/grub_efi_${_variant}.cfg" "${_variant_text}")
    SET_PROPERTY(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_variant_cfg}")
ENDFOREACH()

add_custom_target(image
COMMAND mkdir -p "ISO/isodir/boot"
COMMAND rm -rf "ISO/isodir/boot/initrd"
COMMAND rm -rf "ISO/isodir/boot/kernel.bin"
COMMAND rm -rf "ISO/isodir/boot/grub"
COMMAND rm -rf "ISO/isodir/boot/loadscript.txt"
COMMAND rm -rf "ISO/isodir/boot/apscript.txt"
COMMAND rm -rf "ISO/isodir/boot/servicescript.txt"

COMMAND cp "${LOAD_SCRIPT}" "ISO/isodir/boot/loadscript.txt"
COMMAND cp "${DEVICE_FILE}" "ISO/isodir/boot/devices.txt"
COMMAND cp "${AP_SCRIPT}" "ISO/isodir/boot/apscript.txt"
COMMAND cp "${SERVICE_SCRIPT}" "ISO/isodir/boot/servicescript.txt"
COMMAND tar -cvf "ISO/isodir/boot/initrd" -C "ISO/isodir/boot" .

COMMAND rm -rf "ISO/isodir/boot/loadscript.txt"
COMMAND rm -rf "ISO/isodir/boot/apscript.txt"
COMMAND rm -rf "ISO/isodir/boot/servicescript.txt"
COMMAND rm -rf "ISO/isodir/boot/devices.txt"
COMMAND sh -c "rm -f ISO/isodir/boot/*.celf"

COMMAND cp "kernel/kernel.bin" "ISO/isodir/boot/kernel.bin"
COMMAND mkdir -p "ISO/isodir/boot/grub"
COMMAND mkdir -p "ISO/isodir/EFI"
COMMAND mkdir -p "ISO/isodir/EFI/BOOT"
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_efi.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
COMMAND grub-mkrescue -d /usr/lib/grub/i386-pc -o "ISO/os.iso" "ISO/isodir"
DEPENDS kernel.bin)

# Same initrd/kernel as `image`, but swaps in the test GRUB config (which boots
# with the "cardinal.test" cmdline) and emits a separate os-test.iso. Boot it via
# scripts/run-tests-qemu.sh to run the in-OS SysTest suite headless.
add_custom_target(test-image
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_test.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${PC_EFI_CFG_DIR}/grub_efi_test.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
COMMAND grub-mkrescue -d /usr/lib/grub/i386-pc -o "ISO/os-test.iso" "ISO/isodir"
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_efi.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
DEPENDS image)

# Forth REPL ISO: boots with "cardinal.forth" so the Forth module starts an
# interactive serial REPL. Driven by scripts/run-forth-qemu.py.
add_custom_target(forth-image
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_forth.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${PC_EFI_CFG_DIR}/grub_efi_forth.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
COMMAND grub-mkrescue -d /usr/lib/grub/i386-pc -o "ISO/os-forth.iso" "ISO/isodir"
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${PC_EFI_CFG_DIR}/grub_efi.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
DEPENDS image)

# Network-test ISO: boots with cardinal.ip=10.0.2.15 (QEMU slirp) and
# cardinal.netdbg (CoreNetDebug echo 1337 / upload 1338). Driven by
# scripts/run-net-qemu.sh.
add_custom_target(net-image
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_net.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${PC_EFI_CFG_DIR}/grub_efi_net.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
COMMAND grub-mkrescue -d /usr/lib/grub/i386-pc -o "ISO/os-net.iso" "ISO/isodir"
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_efi.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
DEPENDS image)

# DHCP network-test ISO: boots with cardinal.dhcp (no static IP) + CoreNetDebug.
add_custom_target(dhcp-image
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_dhcp.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${PC_EFI_CFG_DIR}/grub_efi_dhcp.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
COMMAND grub-mkrescue -d /usr/lib/grub/i386-pc -o "ISO/os-dhcp.iso" "ISO/isodir"
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_efi.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
DEPENDS image)

# Driver-port test ISO: boots with static QEMU slirp IP + CoreNetDebug. Driven
# by scripts/run-drivers-qemu.sh with NVMe/virtio-blk/e1000/virtio-input/rng/
# console/HDAudio devices attached.
add_custom_target(drivers-image
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_drivers.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${PC_EFI_CFG_DIR}/grub_efi_drivers.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
COMMAND grub-mkrescue -d /usr/lib/grub/i386-pc -o "ISO/os-drivers.iso" "ISO/isodir"
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_efi.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
DEPENDS image)

# Local-only ISO for the death-test harness: boots with "cardinal.test
# cardinal.harness". Driven by scripts/systest-harness.py; NOT used in web CI.
add_custom_target(harness-image
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_harness.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${PC_EFI_CFG_DIR}/grub_efi_harness.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
COMMAND grub-mkrescue -d /usr/lib/grub/i386-pc -o "ISO/os-harness.iso" "ISO/isodir"
COMMAND cp "${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub.cfg" "ISO/isodir/boot/grub/grub.cfg"
COMMAND grub-mkstandalone -O x86_64-efi -o "ISO/isodir/EFI/BOOT/BOOTX64.EFI" "boot/grub/grub.cfg=${CMAKE_CURRENT_SOURCE_DIR}/platform/x86_64/pc/grub_efi.cfg" "boot/initrd=ISO/isodir/boot/initrd" "boot/kernel.bin=kernel/kernel.bin"
DEPENDS image)

add_custom_target(disk.img
    COMMAND qemu-img create -f raw disk.img 128M)

add_custom_target(run 
    COMMAND sudo qemu-virgil --enable-kvm -m 2G -machine q35, -cpu host -smp 3 -d int,cpu_reset,guest_errors -D log.txt -drive id=disk,file=disk.img,if=none -device ahci,id=ahci -device ide-drive,drive=disk,bus=ahci.0 -net nic,model=rtl8139 -net user,id=u1 -object filter-dump,id=f1,netdev=u1,file=dump.dat -device ich9-intel-hda -device hda-output -device ich9-usb-uhci3 -cdrom "ISO/os.iso" -boot d -device virtio-vga,virgl=on -display gtk,gl=on
    DEPENDS image
    DEPENDS disk.img)
