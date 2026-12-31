cmake_minimum_required(VERSION 3.20)

FUNCTION(SET_PLATFORM ISA PLATFORM)
INCLUDE("${CMAKE_CURRENT_SOURCE_DIR}/platform/${ISA}/flags.cmake")
INCLUDE("${CMAKE_CURRENT_SOURCE_DIR}/platform/${ISA}/${PLATFORM}/flags.cmake")

SET(CUR_ISA ${ISA} PARENT_SCOPE)
SET(CUR_PLATFORM ${PLATFORM} PARENT_SCOPE)

SET(ISA_SRCS ${ISA_SRCS} PARENT_SCOPE)
SET(PLATFORM_SRCS ${PLATFORM_SRCS} PARENT_SCOPE)
SET(PLATFORM_LAYOUT "${CMAKE_CURRENT_SOURCE_DIR}/platform/${ISA}/${PLATFORM}/linker.ld" PARENT_SCOPE)
SET(PLATFORM_LINKER_FLAGS ${PLATFORM_LINKER_FLAGS} PARENT_SCOPE)
SET(PLATFORM_C_FLAGS ${PLATFORM_C_FLAGS} PARENT_SCOPE)
SET(PLATFORM_ASM_FLAGS ${PLATFORM_ASM_FLAGS} PARENT_SCOPE)
SET(PLATFORM_INCLUDE_DIRS ${PLATFORM_INCLUDE_DIRS} PARENT_SCOPE)
SET(PLATFORM_DEFINITIONS ${PLATFORM_DEFINITIONS} PARENT_SCOPE)
SET(PLATFORM_CELF_DIR ${PLATFORM_CELF_DIR} PARENT_SCOPE)

SET(ISA_LINKER_FLAGS ${ISA_LINKER_FLAGS} PARENT_SCOPE)
SET(ISA_INCLUDE_DIRS ${ISA_INCLUDE_DIRS} PARENT_SCOPE)
SET(ISA_C_FLAGS ${ISA_C_FLAGS} PARENT_SCOPE)
SET(ISA_ASM_FLAGS ${ISA_ASM_FLAGS} PARENT_SCOPE)
SET(ISA_ASM_COMPILER ${ISA_ASM_COMPILER} PARENT_SCOPE)
SET(ISA_LINKER_EXEC ${ISA_LINKER_EXEC} PARENT_SCOPE)
SET(ISA_DEFINITIONS ${ISA_DEFINITIONS} PARENT_SCOPE)

ENDFUNCTION(SET_PLATFORM)

file(STRINGS "KMOD_HMAC_Key.txt" KMOD_HMAC_Key)
file(STRINGS "SERV_HMAC_Key.txt" SERV_HMAC_Key)
STRING(TIMESTAMP CURRENT_YEAR "%Y")
SET(LIBS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/libs")
SET(LOAD_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/loadscript.txt")
SET(DEVICE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/devices.txt")
SET(AP_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/apscript.txt")
SET(SERVICE_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/servicescript.txt")
SET(CMAKE_USE_RELATIVE_PATHS ON)

SET_PLATFORM("x86_64" "pc")

SET(CELF_GEN "${CMAKE_CURRENT_SOURCE_DIR}/utils_build/sign_exec/sign_exec")
SET(BUILD_TYPE_DEFINITION "")
IF(CMAKE_BUILD_TYPE)
    SET(BUILD_TYPE_DEFINITION "-D${CMAKE_BUILD_TYPE}")
ENDIF()
ADD_DEFINITIONS(${ISA_DEFINITIONS} ${PLATFORM_DEFINITIONS} ${BUILD_TYPE_DEFINITION} -D_KERNEL_ -DISA_${CUR_ISA} -DPLATFORM_${CUR_PLATFORM} -DISA="${CUR_ISA}" -DPLATFORM="${CUR_PLATFORM}" -DCURRENT_YEAR="${CURRENT_YEAR}" -DISA_TYPES_H=${CMAKE_CURRENT_SOURCE_DIR}/common/inc/platform/${CUR_ISA}/types.h -DPLATFORM_TYPES_H=${CMAKE_CURRENT_SOURCE_DIR}/common/inc/platform/${CUR_ISA}/${CUR_PLATFORM}/types.h)
SET(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${ISA_C_FLAGS} ${PLATFORM_C_FLAGS}") 
SET(CMAKE_ASM_COMPILER "${ISA_ASM_COMPILER}")  
SET(CMAKE_ASM_FLAGS "${CMAKE_ASM_FLAGS} ${ISA_ASM_FLAGS} ${PLATFORM_ASM_FLAGS}")
SET(CMAKE_C_LINK_EXECUTABLE "${ISA_LINKER_EXEC} -o <TARGET> <LINK_FLAGS> <OBJECTS> <LINK_LIBRARIES>")
ENABLE_LANGUAGE(ASM)

SET(KERN_STDLIB_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/common/inc")
#TARGET_INCLUDE_DIRECTORIES(${CELF_NAME}.celf SYSTEM PUBLIC "${KERN_STDLIB_INCLUDE_DIR}")

# Host-side C dispatch-table generator for SysIPC interfaces. Generated files
# live under build/generated and are compiled into the server module; clients
# include the generated header from the same directory.
FIND_PACKAGE(Python3 COMPONENTS Interpreter REQUIRED)
SET(DISPATCHGEN "${CMAKE_CURRENT_SOURCE_DIR}/tools/dispatchgen/dispatchgen.py")
SET(GENERATED_IPC_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
FILE(MAKE_DIRECTORY "${GENERATED_IPC_DIR}")
ADD_CUSTOM_COMMAND(
    OUTPUT "${GENERATED_IPC_DIR}/corenetwork_iface.h" "${GENERATED_IPC_DIR}/corenetwork_iface.c"
    COMMAND "${Python3_EXECUTABLE}" "${DISPATCHGEN}"
            "${CMAKE_CURRENT_SOURCE_DIR}/servers/inc/CoreNetwork/corenetwork.iface"
            --header "${GENERATED_IPC_DIR}/corenetwork_iface.h"
            --source "${GENERATED_IPC_DIR}/corenetwork_iface.c"
    DEPENDS "${DISPATCHGEN}"
            "${CMAKE_CURRENT_SOURCE_DIR}/servers/inc/CoreNetwork/corenetwork.iface"
    COMMENT "Generating CoreNetwork IPC dispatch table"
    VERBATIM)
ADD_CUSTOM_COMMAND(
    OUTPUT "${GENERATED_IPC_DIR}/ipc_test_iface.h" "${GENERATED_IPC_DIR}/ipc_test_iface.c"
    COMMAND "${Python3_EXECUTABLE}" "${DISPATCHGEN}"
            "${CMAKE_CURRENT_SOURCE_DIR}/modules/SysIPC/test/ipc_test.iface"
            --header "${GENERATED_IPC_DIR}/ipc_test_iface.h"
            --source "${GENERATED_IPC_DIR}/ipc_test_iface.c"
    DEPENDS "${DISPATCHGEN}"
            "${CMAKE_CURRENT_SOURCE_DIR}/modules/SysIPC/test/ipc_test.iface"
    COMMENT "Generating SysIPC test interface dispatch table"
    VERBATIM)
ADD_CUSTOM_TARGET(ipc_interfaces ALL
    DEPENDS "${GENERATED_IPC_DIR}/corenetwork_iface.h" "${GENERATED_IPC_DIR}/corenetwork_iface.c"
            "${GENERATED_IPC_DIR}/ipc_test_iface.h" "${GENERATED_IPC_DIR}/ipc_test_iface.c")

#Build common
ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/common") 

#Build libs 
ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/libs/crypto")
ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/libs/miniz")
ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/libs/png")
ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/libs/module_lib")
ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/libs/kvs")
ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/libs/ubsan_handlers")
 

#Build modules
ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/modules")

#Build servers
ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/servers")

#Build drivers
ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/drivers")

#Build kernel
ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/kernel")

# Embed the small boot/trampoline assembly blobs extracted from the boot-linked
# kernel ELF so TinyCC's in-OS kernel image builder can produce a bootable image.
SET(TINYCC_BOOT_BLOBS_HEADER "${CMAKE_BINARY_DIR}/servers/TinyCC/selfhost_generated/tinycc_boot_blobs_generated.h")
ADD_CUSTOM_COMMAND(
    OUTPUT "${TINYCC_BOOT_BLOBS_HEADER}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/servers/TinyCC/selfhost_generated"
    COMMAND python3 "${CMAKE_SOURCE_DIR}/scripts/gen-tinycc-boot-blobs.py"
            "${CMAKE_BINARY_DIR}/kernel/kernel.bin" "${TINYCC_BOOT_BLOBS_HEADER}"
    DEPENDS "${CMAKE_SOURCE_DIR}/scripts/gen-tinycc-boot-blobs.py"
            "${CMAKE_BINARY_DIR}/kernel/kernel.bin"
    COMMENT "Extracting TinyCC kernel boot/trampoline blobs"
)
ADD_CUSTOM_TARGET(TinyCC_boot_blobs DEPENDS "${TINYCC_BOOT_BLOBS_HEADER}")
ADD_DEPENDENCIES(TinyCC_boot_blobs kernel.bin)
ADD_DEPENDENCIES(TinyCC.elf TinyCC_boot_blobs)
ADD_CUSTOM_TARGET(tinycc-kernel-image
    COMMAND "${CMAKE_SOURCE_DIR}/scripts/build-tinycc-kernel.sh"
    DEPENDS kernel.bin
    COMMENT "Building bootable TinyCC-compiled kernel image"
)

#Build Desktop Environment (mana)
# Disabled: mana is still a placeholder (and commented out in servicescript.txt),
# so don't sign/ship a non-functional user image yet.
#ADD_SUBDIRECTORY("${CMAKE_CURRENT_SOURCE_DIR}/mana")

# Make the ISO targets depend on every signed-module (.celf) target.
#
# Each module's `.celf` custom target stages its output into the initrd
# directory (PLATFORM_CELF_DIR); the `image` target tars that directory, then
# deletes the loose .celf files (so they live only inside the initrd, not also
# loose in the ISO). Because those .celf targets are ALL custom targets they are
# always rebuilt, so depending on them re-stages every module before each tar.
# Without this, building `image` in isolation -- e.g. a second `cmake --build
# build --target image`, or `--target image` after the loose .celf files were
# already deleted by a prior run -- re-tars a directory missing its modules,
# producing a partial initrd that panics the kernel at boot ("Failed to find
# module"). See notes/testing.md.
FUNCTION(COLLECT_CELF_TARGETS dir out_var)
    GET_PROPERTY(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    GET_PROPERTY(targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    SET(result "")
    FOREACH(t ${targets})
        IF(t MATCHES "\\.celf$")
            LIST(APPEND result ${t})
        ENDIF()
    ENDFOREACH()
    FOREACH(sd ${subdirs})
        COLLECT_CELF_TARGETS("${sd}" sub)
        LIST(APPEND result ${sub})
    ENDFOREACH()
    SET(${out_var} "${result}" PARENT_SCOPE)
ENDFUNCTION()

COLLECT_CELF_TARGETS("${CMAKE_CURRENT_SOURCE_DIR}" ALL_CELF_TARGETS)
IF(ALL_CELF_TARGETS)
    ADD_DEPENDENCIES(image ${ALL_CELF_TARGETS})
ENDIF()