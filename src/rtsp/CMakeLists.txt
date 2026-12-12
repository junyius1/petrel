cmake_minimum_required(VERSION 3.4.1)
project(petrel-rtsp C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
add_compile_options(-Wall -Wextra -O2)

# --- 硬件库路径（RK3399Pro / Firefly bionic，与 petrel-pipe 一致）---
set(RGA_INC   /usr/include/rga)
set(RGA_LIB   /usr/lib/aarch64-linux-gnu)
set(MPP_INC   /usr/include/rockchip)
set(MPP_LIB   /usr/lib/aarch64-linux-gnu)

include_directories(
  ${RGA_INC}
  ${MPP_INC}
  ${CMAKE_SOURCE_DIR}/..            # #include "common/proto.h"
)

file(GLOB RTSP_SRC ${CMAKE_SOURCE_DIR}/*.c)
add_executable(petrel-rtsp ${RTSP_SRC})

link_directories(${MPP_LIB} ${RGA_LIB})
target_link_libraries(petrel-rtsp
  rockchip_mpp   # MPP 硬编（librockchip_mpp.so）
  rga            # RGA 合成（librga.so）
  pthread
  dl
  m
)

install(TARGETS petrel-rtsp DESTINATION bin)
