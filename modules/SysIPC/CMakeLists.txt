cmake_minimum_required(VERSION 3.20)

SET(CELF_NAME SysIPC)

FILE(GLOB SRCS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
LIST(APPEND SRCS "${GENERATED_IPC_DIR}/ipc_test_iface.c")

SET(SYSIPC_CRDT_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_crdt")
SET(SYSIPC_CRDT_HDR "${SYSIPC_CRDT_GEN_DIR}/crdt_test_descriptor.h")
ADD_CUSTOM_COMMAND(
    OUTPUT "${SYSIPC_CRDT_HDR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SYSIPC_CRDT_GEN_DIR}"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/cardinal_lisp/c_bridge.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/crdt_test_interface.cardl"
            --header "${SYSIPC_CRDT_HDR}" --prefix crdt_test
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/cardinal_lisp/c_bridge.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/cardinal_lisp/interpreter.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/cardinal_lisp/descriptors.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/crdt_test_interface.cardl"
    COMMENT "Generating CRDT descriptor bridge header for SysIPC"
)
ADD_CUSTOM_TARGET(SysIPC_crdt_header DEPENDS "${SYSIPC_CRDT_HDR}")

ADD_EXECUTABLE(${CELF_NAME}.elf "${SRCS}")

ADD_CUSTOM_TARGET(${CELF_NAME}.celf ALL
    DEPENDS ${CELF_NAME}.elf
    COMMAND ${CELF_GEN} Cardinal_${CELF_NAME} Himanshu Goel 0000 0000 ${KMOD_HMAC_Key} ${CELF_NAME}.elf -o ${CELF_NAME}.celf
    COMMAND mkdir -p ${PLATFORM_CELF_DIR}
    COMMAND cp -t ${PLATFORM_CELF_DIR} ${CELF_NAME}.celf
)

SET_TARGET_PROPERTIES(${CELF_NAME}.elf PROPERTIES COMPILE_OPTIONS "-fno-pic")
TARGET_INCLUDE_DIRECTORIES(${CELF_NAME}.elf PRIVATE "inc" "../inc/SysIPC" "../inc" "../../kernel/inc" "${LIBS_DIR}/syscalls" "${GENERATED_IPC_DIR}" "${SYSIPC_CRDT_GEN_DIR}")
ADD_DEPENDENCIES(${CELF_NAME}.elf ipc_interfaces SysIPC_crdt_header)
TARGET_INCLUDE_DIRECTORIES(${CELF_NAME}.elf SYSTEM PUBLIC "${KERN_STDLIB_INCLUDE_DIR}")
SET_TARGET_PROPERTIES(${CELF_NAME}.elf PROPERTIES LINK_FLAGS "-r ${ISA_LINKER_FLAGS} ${PLATFORM_LINKER_FLAGS}")
