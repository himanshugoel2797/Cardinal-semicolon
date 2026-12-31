cmake_minimum_required(VERSION 3.20)

SET(CELF_NAME WasmVM)

# Build the test wasm fixture on the host with the existing Clang wasm32 target
# and embed it as a C array for the in-OS SysTest suite.
SET(WASM_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
FILE(MAKE_DIRECTORY "${WASM_GEN_DIR}")
SET(WASM_TEST_SRC "${CMAKE_CURRENT_SOURCE_DIR}/testdata/prog.c")
SET(WASM_TEST_WASM "${WASM_GEN_DIR}/prog.wasm")
SET(WASM_TEST_HDR "${WASM_GEN_DIR}/wasm_test_prog.h")
ADD_CUSTOM_COMMAND(
    OUTPUT "${WASM_TEST_HDR}"
    COMMAND "${CMAKE_C_COMPILER}" --target=wasm32 -nostdlib -O1
            -Wl,--no-entry -Wl,--export-all
            "${WASM_TEST_SRC}" -o "${WASM_TEST_WASM}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/wasm/embed.py"
            "${WASM_TEST_WASM}" wasm_test_prog "${WASM_TEST_HDR}"
    DEPENDS "${WASM_TEST_SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/wasm/embed.py"
    COMMENT "Compiling C -> wasm32 fixture and embedding it"
    VERBATIM)

FILE(GLOB SRCS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
FILE(GLOB ISA_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/${CUR_ISA}/*.c)
FILE(GLOB PLATFORM_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/${CUR_ISA}/${CUR_PLATFORM}/*.c)

ADD_EXECUTABLE(${CELF_NAME}.elf "${SRCS}" "${ISA_SRCS}" "${PLATFORM_SRCS}")
SET(WASM_TEST_WASM_O0 "${WASM_GEN_DIR}/prog_o0.wasm")
SET(WASM_TEST_HDR_O0 "${WASM_GEN_DIR}/wasm_test_prog_o0.h")
ADD_CUSTOM_COMMAND(
    OUTPUT "${WASM_TEST_HDR_O0}"
    COMMAND "${CMAKE_C_COMPILER}" --target=wasm32 -nostdlib -O0
            -Wl,--no-entry -Wl,--export-all
            "${WASM_TEST_SRC}" -o "${WASM_TEST_WASM_O0}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/wasm/embed.py"
            "${WASM_TEST_WASM_O0}" wasm_test_prog_o0 "${WASM_TEST_HDR_O0}"
    DEPENDS "${WASM_TEST_SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/wasm/embed.py"
    COMMENT "Compiling C -> wasm32 -O0 fixture (br_table/unoptimized) and embedding it"
    VERBATIM)
SET(WASM_TEST_SERVICE_SRC "${CMAKE_CURRENT_SOURCE_DIR}/testdata/service.c")
SET(WASM_TEST_SERVICE_WASM "${WASM_GEN_DIR}/service.wasm")
SET(WASM_TEST_SERVICE_HDR "${WASM_GEN_DIR}/wasm_test_service.h")
ADD_CUSTOM_COMMAND(
    OUTPUT "${WASM_TEST_SERVICE_HDR}"
    COMMAND "${CMAKE_C_COMPILER}" --target=wasm32 -nostdlib -O1
            -Wl,--no-entry -Wl,--export-all
            "${WASM_TEST_SERVICE_SRC}" -o "${WASM_TEST_SERVICE_WASM}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/wasm/embed.py"
            "${WASM_TEST_SERVICE_WASM}" wasm_test_service "${WASM_TEST_SERVICE_HDR}"
    DEPENDS "${WASM_TEST_SERVICE_SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/wasm/embed.py"
    COMMENT "Compiling C -> wasm32 service fixture with host imports and embedding it"
    VERBATIM)
ADD_CUSTOM_TARGET(wasm_test_fixture DEPENDS "${WASM_TEST_HDR}" "${WASM_TEST_HDR_O0}"
                  "${WASM_TEST_SERVICE_HDR}")
ADD_DEPENDENCIES(${CELF_NAME}.elf wasm_test_fixture)

ADD_CUSTOM_TARGET(${CELF_NAME}.celf ALL
    DEPENDS ${CELF_NAME}.elf
    COMMAND ${CELF_GEN} Cardinal_${CELF_NAME} Himanshu Goel 0000 0000 ${KMOD_HMAC_Key} ${CELF_NAME}.elf -o ${CELF_NAME}.celf
    COMMAND mkdir -p ${PLATFORM_CELF_DIR}
    COMMAND cp -t ${PLATFORM_CELF_DIR} ${CELF_NAME}.celf
)

SET_TARGET_PROPERTIES(${CELF_NAME}.elf PROPERTIES COMPILE_OPTIONS "-fno-pic")
TARGET_INCLUDE_DIRECTORIES(${CELF_NAME}.elf PRIVATE "inc" "${WASM_GEN_DIR}" "../inc" "../../kernel/inc" "../../modules/inc" "../../libs/syscalls")
TARGET_INCLUDE_DIRECTORIES(${CELF_NAME}.elf SYSTEM PUBLIC "${KERN_STDLIB_INCLUDE_DIR}")
TARGET_LINK_LIBRARIES(${CELF_NAME}.elf PUBLIC ubsan_handlers)
SET_TARGET_PROPERTIES(${CELF_NAME}.elf PROPERTIES LINK_FLAGS "-r ${ISA_LINKER_FLAGS} ${PLATFORM_LINKER_FLAGS}")
