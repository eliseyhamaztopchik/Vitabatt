cmake_minimum_required(VERSION 3.10)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "VITASDK is not defined")
  endif()
endif()

project(vitabatt C)
include("${VITASDK}/share/vita.cmake" REQUIRED)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -Wall -O2 -std=gnu99 -nostdlib")

add_executable(vitabatt
  main.c
)

target_link_libraries(vitabatt
  SceLibKernel_stub
  SceKernelThreadMgr_stub
  SceIofilemgr_stub
  SceSysmodule_stub
  ScePower_stub
  SceNet_stub
  SceNetCtl_stub
  gcc
)

vita_create_self(vitabatt.suprx vitabatt CONFIG ${CMAKE_SOURCE_DIR}/vitabatt.yml UNSAFE)
