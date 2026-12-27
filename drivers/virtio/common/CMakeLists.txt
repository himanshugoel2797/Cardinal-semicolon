cmake_minimum_required(VERSION 3.20)

FILE(GLOB SRCS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
ADD_LIBRARY(VirtioCommon STATIC ${SRCS})
TARGET_INCLUDE_DIRECTORIES(VirtioCommon PRIVATE "inc" "../../../modules/inc" "../../../libs" "${LIBS_DIR}/syscalls")
TARGET_INCLUDE_DIRECTORIES(VirtioCommon SYSTEM PUBLIC "${KERN_STDLIB_INCLUDE_DIR}")