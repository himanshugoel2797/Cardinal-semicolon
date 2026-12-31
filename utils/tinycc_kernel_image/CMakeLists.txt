cmake_minimum_required(VERSION 3.20)

SET(TINYCC_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
SET(TINYCC_KERNEL_HEADER "${TINYCC_GEN_DIR}/tinycc_kernel_generated.h")
FILE(GLOB_RECURSE TINYCC_KERNEL_DEPS
    "${CMAKE_CURRENT_SOURCE_DIR}/../../common/inc/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/inc/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../libs/module_lib/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../libs/crypto/*.h")
ADD_CUSTOM_COMMAND(
    OUTPUT "${TINYCC_KERNEL_HEADER}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${TINYCC_GEN_DIR}"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/gen-tinycc-kernel.py" "${TINYCC_KERNEL_HEADER}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/gen-tinycc-kernel.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/src/bootstrap_alloc.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/src/elf.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/src/initrd.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/src/load_script.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/src/symbol_db.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/src/platform/x86_64/pc/main.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/src/platform/x86_64/pc/multiboot2.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../common/src/list.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../common/src/memory.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../common/src/queue.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../common/src/stdlib.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../common/src/time.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../libs/module_lib/module.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../libs/crypto/sha256.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../libs/crypto/hmac.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/src/platform/x86_64/pc/boot.S"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/src/platform/x86_64/pc/trampoline.S"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../KMOD_HMAC_Key.txt"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../SERV_HMAC_Key.txt"
            ${TINYCC_KERNEL_DEPS}
    COMMENT "Generating TinyCC kernel amalgamation for host image tool"
)
ADD_CUSTOM_TARGET(tinycc_kernel_generated DEPENDS "${TINYCC_KERNEL_HEADER}")

ADD_EXECUTABLE(tinycc_kernel_image
    main.c
    "${CMAKE_CURRENT_SOURCE_DIR}/../../servers/TinyCC/src/tinycc.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../servers/TinyCC/src/mini_asm.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../servers/TinyCC/src/kernel_image.c")
ADD_DEPENDENCIES(tinycc_kernel_image tinycc_kernel_generated)
TARGET_INCLUDE_DIRECTORIES(tinycc_kernel_image PRIVATE
    "${TINYCC_GEN_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../servers/TinyCC/inc")
