cmake_minimum_required(VERSION 3.4.1)
project(petrel-pipe C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
add_compile_options(-Wall -Wextra -O2)

# --- 硬件库路径（RK3399Pro / Firefly bionic，P0 设备实测确认）---
#   librga 2.0.0          /usr/lib/aarch64-linux-gnu/librga.so          头 /usr/include/rga
#   MPP 1.4.0-1firefly1   /usr/lib/aarch64-linux-gnu/librockchip_mpp.so 头 /usr/include/rockchip
#   V4L2                  内核头 <linux/videodev2.h>
set(RGA_INC   /usr/include/rga)
set(RGA_LIB   /usr/lib/aarch64-linux-gnu)
set(MPP_INC   /usr/include/rockchip)
set(MPP_LIB   /usr/lib/aarch64-linux-gnu)

include_directories(
  ${RGA_INC}
  ${MPP_INC}
  ${CMAKE_SOURCE_DIR}/..            # #include "common/proto.h"
)

file(GLOB PIPE_SRC ${CMAKE_SOURCE_DIR}/*.c)
add_executable(petrel-pipe ${PIPE_SRC})

link_directories(${MPP_LIB} ${RGA_LIB})
target_link_libraries(petrel-pipe
  rockchip_mpp   # MPP 硬解/硬编（librockchip_mpp.so）
  rga            # RGA 转换/画框（librga.so）
  pthread
  dl
  m
)

install(TARGETS petrel-pipe DESTINATION bin)
