cmake_minimum_required(VERSION 3.20)

SET(CELF_NAME TinyCC)

SET(TINYCC_SELFHOST_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/selfhost_generated")
SET(TINYCC_SELFHOST_HEADER "${TINYCC_SELFHOST_GEN_DIR}/tinycc_selfhost_generated.h")
ADD_CUSTOM_COMMAND(
    OUTPUT "${TINYCC_SELFHOST_HEADER}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${TINYCC_SELFHOST_GEN_DIR}"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/gen-tinycc-selfhost.py" "${TINYCC_SELFHOST_HEADER}"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/gen-tinycc-selfhost.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/inc/tinycc_rt.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/inc/tinycc.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/inc/tinycc_selfhost.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/tinycc.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/selfhost/runtime.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/selfhost/probe.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/selfhost/driver.c"
    COMMENT "Generating TinyCC selfhost embedded source"
)
ADD_CUSTOM_TARGET(TinyCC_selfhost_generated DEPENDS "${TINYCC_SELFHOST_HEADER}")

FILE(GLOB SRCS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
FILE(GLOB ISA_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/${CUR_ISA}/*.c)
FILE(GLOB PLATFORM_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/${CUR_ISA}/${CUR_PLATFORM}/*.c)

ADD_EXECUTABLE(${CELF_NAME}.elf "${SRCS}" "${ISA_SRCS}" "${PLATFORM_SRCS}")
ADD_DEPENDENCIES(${CELF_NAME}.elf TinyCC_selfhost_generated)

ADD_CUSTOM_TARGET(${CELF_NAME}.celf ALL
    DEPENDS ${CELF_NAME}.elf
    COMMAND ${CELF_GEN} Cardinal_${CELF_NAME} Himanshu Goel 0000 0000 ${KMOD_HMAC_Key} ${CELF_NAME}.elf -o ${CELF_NAME}.celf
    COMMAND mkdir -p ${PLATFORM_CELF_DIR}
    COMMAND cp -t ${PLATFORM_CELF_DIR} ${CELF_NAME}.celf
)

SET_TARGET_PROPERTIES(${CELF_NAME}.elf PROPERTIES COMPILE_OPTIONS "-fno-pic")
TARGET_INCLUDE_DIRECTORIES(${CELF_NAME}.elf PRIVATE "${TINYCC_SELFHOST_GEN_DIR}" "inc" "../inc" "../../kernel/inc" "../../modules/inc" "../../libs/syscalls")
TARGET_INCLUDE_DIRECTORIES(${CELF_NAME}.elf SYSTEM PUBLIC "${KERN_STDLIB_INCLUDE_DIR}")
TARGET_LINK_LIBRARIES(${CELF_NAME}.elf PUBLIC ubsan_handlers)
SET_TARGET_PROPERTIES(${CELF_NAME}.elf PROPERTIES LINK_FLAGS "-r ${ISA_LINKER_FLAGS} ${PLATFORM_LINKER_FLAGS}")
