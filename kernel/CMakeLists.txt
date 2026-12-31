cmake_minimum_required(VERSION 3.20)

FILE(GLOB COMMON_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c")
SET(COMMON_INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/inc" "${LIBS_DIR}/module_lib" "${LIBS_DIR}/miniz")


#Build order setup so that platform srcs are last, to override weak methods in first common, then isa
ADD_EXECUTABLE(kernel.bin "${COMMON_SRCS}" "${ISA_SRCS}" "${PLATFORM_SRCS}")
SET_TARGET_PROPERTIES(kernel.bin PROPERTIES LINKER_LANGUAGE C)
SET_TARGET_PROPERTIES(kernel.bin PROPERTIES LINK_FLAGS "-Wl,--whole-archive -Wl,--script=${PLATFORM_LAYOUT} -Wl,--omagic ${ISA_LINKER_FLAGS} ${PLATFORM_LINKER_FLAGS} ")
# Relink when the linker script changes (it is not an automatic dependency).
SET_TARGET_PROPERTIES(kernel.bin PROPERTIES LINK_DEPENDS "${PLATFORM_LAYOUT}")
#SET_TARGET_PROPERTIES(kernel.bin PROPERTIES COMPILE_OPTIONS )
TARGET_INCLUDE_DIRECTORIES(kernel.bin PUBLIC "${ISA_INCLUDE_DIRS}" "${PLATFORM_INCLUDE_DIRS}" "${COMMON_INCLUDE_DIRS}" "${KERN_STDLIB_INCLUDE_DIR}" "${CMAKE_BINARY_DIR}/generated")
TARGET_LINK_LIBRARIES(kernel.bin PUBLIC c_kern crypto cardinal_module ubsan_handlers)
