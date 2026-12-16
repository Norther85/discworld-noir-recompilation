# =============================================================================
# Discworld Noir - static recompilation host (32-bit, MSVC x86)
#
#   py -3 tools/rebase.py && py -3 tools/catalog.py && py -3 run_lift.py
#   build.cmd                # vcvarsall amd64_x86 + CMake + Ninja -> build/discworld.exe
#   build\discworld.exe --run
# =============================================================================
cmake_minimum_required(VERSION 3.20)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(discworld C)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "the host must be 32-bit: use build.cmd (vcvarsall amd64_x86)")
endif()
if(NOT MSVC)
  message(FATAL_ERROR "runtime/native32 is MSVC x86 inline assembly")
endif()
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(PCRECOMP "${CMAKE_SOURCE_DIR}/../pcrecomp" CACHE PATH "pcrecomp checkout")
include(${PCRECOMP}/cmake/pcrecomp_gen.cmake)

add_executable(discworld
  src/runtime/host.c
  src/runtime/sched.c
  ${PCRECOMP}/runtime/native32/native32.c
  ${PCRECOMP}/runtime/recomp32/image_loader.c
  ${PCRECOMP}/runtime/recomp32/recomp_trace.c
)
include(${PCRECOMP}/cmake/pcrecomp_present.cmake)
pcrecomp_present(discworld)       # the window: 4:3, F10, F11, the ini
pcrecomp_gen_sources(discworld)   # /Od
target_include_directories(discworld PRIVATE
  src/runtime src/recomp/gen ${PCRECOMP}/runtime ${PCRECOMP}/runtime/native32 ${PCRECOMP}/runtime/recomp32)
target_compile_definitions(discworld PRIVATE RECOMP_RETADDR=0u _CRT_SECURE_NO_WARNINGS
                                     RECOMP_FLAT_MEMORY RECOMP_LOCAL_REGS)
# Linked high and not relocatable, so the guest's 0x00400000 and 0x10000000
# are free. /NXCOMPAT is load-bearing: a native call into guest code faults,
# and that fault is the callback trampoline.
target_link_options(discworld PRIVATE /BASE:0x60000000 /FIXED:NO /DYNAMICBASE:NO
                                     /NXCOMPAT /LARGEADDRESSAWARE /STACK:0x40000
                                     /MANIFESTUAC:NO /MAP)
set_source_files_properties(src/runtime/host.c src/runtime/sched.c PROPERTIES COMPILE_OPTIONS "/W3")
target_link_libraries(discworld PRIVATE user32 gdi32 kernel32 winmm advapi32 dxguid dbghelp)

option(DISCWORLD_TRACE "record a ring buffer of lifted function entries" OFF)
if(DISCWORLD_TRACE)
  target_compile_definitions(discworld PRIVATE RECOMP_TRACE=1)
endif()
