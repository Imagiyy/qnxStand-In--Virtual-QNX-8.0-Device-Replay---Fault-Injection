# CMake toolchain file for QNX SDP 8.0 (source ~/qnx800/qnxsdp-env.sh first).
# Example:
#   cmake -B build/cmake-qnx -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-sdp8.cmake
#   cmake -B build/cmake-qnx-arm -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-sdp8.cmake -DQNX_ARCH=aarch64le

set(CMAKE_SYSTEM_NAME QNX)

if(NOT DEFINED QNX_ARCH OR QNX_ARCH STREQUAL "")
    if(DEFINED ENV{QNX_ARCH} AND NOT "$ENV{QNX_ARCH}" STREQUAL "")
        set(QNX_ARCH "$ENV{QNX_ARCH}")
    else()
        set(QNX_ARCH "x86_64")
    endif()
endif()
set(CMAKE_SYSTEM_PROCESSOR "${QNX_ARCH}")

if(DEFINED ENV{QNX_HOST} AND NOT "$ENV{QNX_HOST}" STREQUAL "")
    set(QNX_HOST_DIR "$ENV{QNX_HOST}")
else()
    message(FATAL_ERROR "QNX_HOST is not set. Source ~/qnx800/qnxsdp-env.sh before configuring.")
endif()

if(DEFINED ENV{QNX_TARGET} AND NOT "$ENV{QNX_TARGET}" STREQUAL "")
    set(QNX_TARGET_DIR "$ENV{QNX_TARGET}")
else()
    message(FATAL_ERROR "QNX_TARGET is not set. Source ~/qnx800/qnxsdp-env.sh before configuring.")
endif()

if(QNX_ARCH STREQUAL "aarch64le")
    set(QNX_TOOL_PREFIX "ntoaarch64")
else()
    set(QNX_TOOL_PREFIX "nto${QNX_ARCH}")
endif()

set(CMAKE_C_COMPILER "${QNX_HOST_DIR}/usr/bin/qcc")
set(CMAKE_CXX_COMPILER "${QNX_HOST_DIR}/usr/bin/q++")
set(CMAKE_AR "${QNX_HOST_DIR}/usr/bin/${QNX_TOOL_PREFIX}-ar" CACHE FILEPATH "QNX ar")
set(CMAKE_RANLIB "${QNX_HOST_DIR}/usr/bin/${QNX_TOOL_PREFIX}-ranlib" CACHE FILEPATH "QNX ranlib")

set(CMAKE_C_FLAGS_INIT "-Vgcc_nto${QNX_ARCH}")
set(CMAKE_CXX_FLAGS_INIT "-Vgcc_nto${QNX_ARCH}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-Vgcc_nto${QNX_ARCH}")

set(CMAKE_FIND_ROOT_PATH "${QNX_TARGET_DIR}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
