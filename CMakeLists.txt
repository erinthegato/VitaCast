cmake_minimum_required(VERSION 3.10)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(vitacast C)
include("${VITASDK}/share/vita.cmake" REQUIRED)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -Wall -O2 -nostdlib")

add_executable(vitacast src/main.c)

# "_weak" = it's OK if that system module isn't loaded yet when the plugin starts
target_link_libraries(vitacast
  taihen_stub
  SceLibKernel_stub
  SceKernelThreadMgr_stub
  SceSysmem_stub
  SceIofilemgr_stub
  SceDisplay_stub
  SceSysmodule_stub
  SceNet_stub_weak
  SceNetCtl_stub_weak
  SceJpegEnc_stub_weak
  gcc
)

vita_create_self(vitacast.suprx vitacast CONFIG exports.yml UNSAFE)
