cmake_minimum_required(VERSION 3.20)
project(cardinal_tests C)

# Host-side unit tests for the freestanding-but-host-compilable leaf code.
# Built with the HOST compiler (no cross flags) -- see scripts/run-tests.sh.

enable_testing()

SET(LIBS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../libs")
SET(COMMON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../common")

# Reuse the real crypto sources (the same ones sign_exec links).
ADD_SUBDIRECTORY("${LIBS_DIR}/crypto" ${CMAKE_CURRENT_BINARY_DIR}/crypto)

FILE(GLOB TEST_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/*.c)

# Compile the real kernel time.c into the suite. It pulls in the kernel type
# headers (via the ISA/PLATFORM defines the target build also passes) and its
# gmtime/strftime are renamed so they do not clash with the host libc. Scope the
# defines and the common/ include path to THIS source only, so they don't shadow
# the host headers the other tests rely on.
SET(TIME_SRC "${COMMON_DIR}/src/time.c")
SET_SOURCE_FILES_PROPERTIES("${TIME_SRC}" PROPERTIES
    COMPILE_DEFINITIONS "gmtime=cardinal_gmtime;strftime=cardinal_strftime;ISA_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/types.h;PLATFORM_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/pc/types.h"
    INCLUDE_DIRECTORIES "${COMMON_DIR}/inc")

SET(PNG_SRC "${LIBS_DIR}/png/png.c")
SET(MINIZ_SRC "${LIBS_DIR}/miniz/miniz.c")
SET(MODULE_SRC "${LIBS_DIR}/module_lib/module.c")
SET(TINYCC_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/src/tinycc.c")
SET(TINYCC_MINI_ASM_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/src/mini_asm.c")
SET(TINYCC_KERNEL_IMAGE_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/src/kernel_image.c")
SET_SOURCE_FILES_PROPERTIES("${TINYCC_MINI_ASM_SRC}" PROPERTIES
    COMPILE_DEFINITIONS "ISA_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/types.h;PLATFORM_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/pc/types.h"
    INCLUDE_DIRECTORIES "${COMMON_DIR}/inc;${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/inc")
SET_SOURCE_FILES_PROPERTIES("${TINYCC_KERNEL_IMAGE_SRC}" PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/inc")
SET_SOURCE_FILES_PROPERTIES("${TINYCC_SRC}" PROPERTIES
    COMPILE_DEFINITIONS "ISA_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/types.h;PLATFORM_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/pc/types.h"
    INCLUDE_DIRECTORIES "${COMMON_DIR}/inc;${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/inc")
SET(WASMVM_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../servers/WasmVM/src/wasmvm.c")
SET_SOURCE_FILES_PROPERTIES("${WASMVM_SRC}" PROPERTIES
    COMPILE_DEFINITIONS "ISA_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/types.h;PLATFORM_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/pc/types.h"
    INCLUDE_DIRECTORIES "${COMMON_DIR}/inc;${CMAKE_CURRENT_SOURCE_DIR}/../servers/WasmVM/inc")
SET(FORTH_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../servers/Forth/src/forth.c")
SET_SOURCE_FILES_PROPERTIES("${FORTH_SRC}" PROPERTIES
    COMPILE_DEFINITIONS "ISA_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/types.h;PLATFORM_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/pc/types.h"
    INCLUDE_DIRECTORIES "${COMMON_DIR}/inc;${CMAKE_CURRENT_SOURCE_DIR}/../servers/Forth/inc")

SET(CRDT_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../modules/SysIPC/src/crdt.c")
SET(CRDT_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/test_crdt.c")
SET_SOURCE_FILES_PROPERTIES("${CRDT_SRC}" PROPERTIES
    COMPILE_DEFINITIONS "ISA_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/types.h;PLATFORM_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/pc/types.h"
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/../modules/inc/SysIPC"
    COMPILE_OPTIONS "-idirafter;${COMMON_DIR}/inc")
SET_SOURCE_FILES_PROPERTIES("${CRDT_TEST_SRC}" PROPERTIES
    COMPILE_DEFINITIONS "ISA_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/types.h;PLATFORM_TYPES_H=${COMMON_DIR}/inc/platform/x86_64/pc/types.h"
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/../modules/inc/SysIPC"
    COMPILE_OPTIONS "-idirafter;${COMMON_DIR}/inc")

SET(CRDT_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/crdt_generated")
SET(CRDT_HEADER "${CRDT_GEN_DIR}/crdt_test_descriptor.h")
ADD_CUSTOM_COMMAND(
    OUTPUT "${CRDT_HEADER}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CRDT_GEN_DIR}"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/../tools/cardinal_lisp/c_bridge.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/crdt_test_interface.cardl"
            --header "${CRDT_HEADER}" --prefix crdt_test
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/../tools/cardinal_lisp/c_bridge.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/../tools/cardinal_lisp/interpreter.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/../tools/cardinal_lisp/descriptors.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/crdt_test_interface.cardl"
    COMMENT "Generating C CRDT descriptor bridge header for host tests"
)
ADD_CUSTOM_TARGET(CardinalLisp_crdt_header DEPENDS "${CRDT_HEADER}")


SET(TINYCC_SELFHOST_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/tinycc_selfhost_generated")
SET(TINYCC_SELFHOST_HEADER "${TINYCC_SELFHOST_GEN_DIR}/tinycc_selfhost_generated.h")
ADD_CUSTOM_COMMAND(
    OUTPUT "${TINYCC_SELFHOST_HEADER}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${TINYCC_SELFHOST_GEN_DIR}"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/gen-tinycc-selfhost.py" "${TINYCC_SELFHOST_HEADER}"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/gen-tinycc-selfhost.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/inc/tinycc_rt.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/inc/tinycc.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/inc/tinycc_selfhost.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/src/tinycc.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/selfhost/runtime.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/selfhost/probe.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/selfhost/driver.c"
    COMMENT "Generating TinyCC selfhost embedded source for host tests"
)
ADD_CUSTOM_TARGET(TinyCC_selfhost_generated_host DEPENDS "${TINYCC_SELFHOST_HEADER}")

FILE(GLOB_RECURSE TINYCC_KERNEL_DEPS
    "${CMAKE_CURRENT_SOURCE_DIR}/../common/inc/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/../kernel/inc/*.h")
SET(TINYCC_KERNEL_SRCS
    "${CMAKE_CURRENT_SOURCE_DIR}/../kernel/src/bootstrap_alloc.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../kernel/src/elf.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../kernel/src/initrd.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../kernel/src/load_script.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../kernel/src/symbol_db.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../kernel/src/platform/x86_64/pc/main.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../kernel/src/platform/x86_64/pc/multiboot2.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../common/src/list.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../common/src/memory.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../common/src/queue.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../common/src/stdlib.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../common/src/time.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../libs/module_lib/module.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../libs/crypto/sha256.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../libs/crypto/hmac.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../kernel/src/platform/x86_64/pc/boot.S"
    "${CMAKE_CURRENT_SOURCE_DIR}/../kernel/src/platform/x86_64/pc/trampoline.S"
            "${CMAKE_CURRENT_SOURCE_DIR}/../KMOD_HMAC_Key.txt"
            "${CMAKE_CURRENT_SOURCE_DIR}/../SERV_HMAC_Key.txt")
SET(TINYCC_KERNEL_HEADER "${TINYCC_SELFHOST_GEN_DIR}/tinycc_kernel_generated.h")
ADD_CUSTOM_COMMAND(
    OUTPUT "${TINYCC_KERNEL_HEADER}"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/gen-tinycc-kernel.py" "${TINYCC_KERNEL_HEADER}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/gen-tinycc-kernel.py"
            ${TINYCC_KERNEL_SRCS} ${TINYCC_KERNEL_DEPS}
    COMMENT "Generating TinyCC kernel amalgamation for host tests"
)
ADD_CUSTOM_TARGET(TinyCC_kernel_generated_host DEPENDS "${TINYCC_KERNEL_HEADER}")

ADD_EXECUTABLE(cardinal_tests "${TEST_SRCS}" "${TIME_SRC}" "${PNG_SRC}"
    "${MINIZ_SRC}" "${MODULE_SRC}" "${TINYCC_SRC}" "${TINYCC_MINI_ASM_SRC}"
    "${TINYCC_KERNEL_IMAGE_SRC}" "${WASMVM_SRC}" "${FORTH_SRC}" "${CRDT_SRC}")
ADD_DEPENDENCIES(cardinal_tests TinyCC_selfhost_generated_host TinyCC_kernel_generated_host
    CardinalLisp_crdt_header)
TARGET_INCLUDE_DIRECTORIES(cardinal_tests PRIVATE
    "${TINYCC_SELFHOST_GEN_DIR}"
    "${CRDT_GEN_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${LIBS_DIR}/crypto"
    "${LIBS_DIR}/png"
    "${LIBS_DIR}/miniz"
    "${LIBS_DIR}/module_lib"
    "${CMAKE_CURRENT_SOURCE_DIR}/../servers/CoreNetwork/inc"
    "${CMAKE_CURRENT_SOURCE_DIR}/../servers/TinyCC/inc"
    "${CMAKE_CURRENT_SOURCE_DIR}/../servers/WasmVM/inc"
    "${CMAKE_CURRENT_SOURCE_DIR}/../servers/Forth/inc")
TARGET_LINK_LIBRARIES(cardinal_tests crypto)

ADD_TEST(NAME cardinal_tests COMMAND cardinal_tests)
