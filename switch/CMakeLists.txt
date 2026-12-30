cmake_minimum_required(VERSION 3.16)
project(wd2_switch_probe C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Cross-compiled Horizon/Nintendo Switch bootstrap probe (devkitA64 + libnx).
# This is NOT the game port: it loads a user-supplied eboot.elf from SD, parses
# the SCE tables, applies relocations in a host-side guest-memory model, and
# reports import/dispatcher coverage on the handheld's console.
#
# Configure from an MSYS2 shell:
#   cmake -S switch -B build_switch \
#         -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Switch.cmake
#   cmake --build build_switch
# Output: build_switch/wd2_switch_probe.nro

get_filename_component(WD2_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

set(WD2_RUNTIME_SOURCES
    ${WD2_ROOT}/runtime/src/wd2_runtime.c
    ${WD2_ROOT}/runtime/src/stubs_kernel.c
    ${WD2_ROOT}/runtime/src/stubs_libc.c
    ${WD2_ROOT}/runtime/src/stubs_fios2.c
    ${WD2_ROOT}/runtime/src/stubs_gnm.c
    ${WD2_ROOT}/runtime/src/wd2_split_file.c
    ${WD2_ROOT}/runtime/src/wd2_format.c
    ${WD2_ROOT}/runtime/src/wd2_vmem.c
    ${WD2_ROOT}/runtime/src/wd2_settings.c
    ${WD2_ROOT}/runtime/src/wd2_pad.c
    ${WD2_ROOT}/runtime/src/wd2_savedata.c
    ${WD2_ROOT}/runtime/src/wd2_libc_data.c
    ${WD2_ROOT}/runtime/src/wd2_gpu.c
    ${WD2_ROOT}/runtime/src/wd2_nid_names_generated.c
)

add_executable(wd2_switch_probe
    switch_main.c
    ${WD2_ROOT}/loader/loader.c
    ${WD2_ROOT}/loader/import_dispatch.c
    ${WD2_ROOT}/loader/shim_registry.c
    ${WD2_ROOT}/loader/gnm_shims.c
    ${WD2_RUNTIME_SOURCES}
)

target_include_directories(wd2_switch_probe PRIVATE
    ${WD2_ROOT}/loader
    ${WD2_ROOT}/runtime/include
)

target_compile_options(wd2_switch_probe PRIVATE -Wall -Wextra)

# Optional self-test: lifted game functions checked against results recorded on a
# PC. WD2_LIFT_DIR is the --work directory of tools/run_lift_test.py. The NRO then
# contains code derived from the game: keep it private.
set(WD2_LIFT_DIR "" CACHE PATH "work directory of tools/run_lift_test.py")
if (WD2_LIFT_DIR)
  file(GLOB WD2_LIFTED "${WD2_LIFT_DIR}/lifted_*.c")
  list(APPEND WD2_LIFTED ${WD2_ROOT}/recomp/lift_test_common.c)
  target_sources(wd2_switch_probe PRIVATE switch_lift_test.c ${WD2_LIFTED})
  target_include_directories(wd2_switch_probe PRIVATE ${WD2_ROOT}/recomp ${WD2_LIFT_DIR})
  target_compile_definitions(wd2_switch_probe PRIVATE WD2_HAVE_LIFTED)
  set_source_files_properties(${WD2_LIFTED} PROPERTIES COMPILE_OPTIONS
    "-O2;-fno-strict-aliasing;-ffp-contract=off;-fwrapv;-fno-math-errno;-w")
  set_source_files_properties(switch_lift_test.c ${WD2_LIFTED} PROPERTIES
    COMPILE_DEFINITIONS WD2_LIFT_CHECKED)
endif()

# Test of the system layer: guest memory, threads, synchronization, fibers.
enable_language(ASM)
add_executable(wd2_switch_layer
    switch_layer.c
    ${WD2_ROOT}/loader/layer_test.c
    ${WD2_ROOT}/loader/host_threads.c
    ${WD2_ROOT}/loader/host_fibers.c
    ${WD2_ROOT}/loader/native_bridge.c
    ${WD2_ROOT}/loader/native_switch.S
    ${WD2_ROOT}/loader/wd2_os_switch.c
    ${WD2_ROOT}/loader/loader.c
    ${WD2_ROOT}/loader/import_dispatch.c
    ${WD2_ROOT}/loader/shim_registry.c
    ${WD2_ROOT}/loader/gnm_shims.c
    ${WD2_RUNTIME_SOURCES}
)
target_include_directories(wd2_switch_layer PRIVATE ${WD2_ROOT}/loader ${WD2_ROOT}/runtime/include)
target_compile_options(wd2_switch_layer PRIVATE -Wall -Wextra)
nx_create_nro(wd2_switch_layer NAME "WD2 Layer Test" AUTHOR "WD2 Recomp" VERSION "0.1.0")

nx_create_nro(wd2_switch_probe
    NAME "WD2 Recomp Probe"
    AUTHOR "WD2 Recomp"
    VERSION "0.1.0"
)

# Renderer test: draws sdmc:/switch/wd2/frame.cap.
find_program(WD2_UAM uam HINTS "$ENV{DEVKITPRO}/tools/bin" REQUIRED)
foreach (stage vert frag)
  add_custom_command(OUTPUT present_${stage}.dksh
    COMMAND ${WD2_UAM} -s ${stage} -o present_${stage}.dksh ${CMAKE_CURRENT_SOURCE_DIR}/shaders/present.${stage}
    DEPENDS shaders/present.${stage})
endforeach()
set_source_files_properties(present_shaders.S PROPERTIES
  OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/present_vert.dksh;${CMAKE_CURRENT_BINARY_DIR}/present_frag.dksh")
add_executable(wd2_switch_replay
    switch_replay.c
    gpu_dk.c
    present_shaders.S
    ${CMAKE_CURRENT_BINARY_DIR}/present_vert.dksh
    ${CMAKE_CURRENT_BINARY_DIR}/present_frag.dksh
    ${WD2_ROOT}/loader/gnm_state.c
    ${WD2_ROOT}/runtime/src/wd2_gcn.c
    ${WD2_ROOT}/runtime/src/wd2_tile.c
    ${WD2_ROOT}/runtime/src/wd2_settings.c
)
target_include_directories(wd2_switch_replay PRIVATE
    ${WD2_ROOT}/loader ${WD2_ROOT}/runtime/include ${CMAKE_CURRENT_BINARY_DIR})
target_compile_options(wd2_switch_replay PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -O2>)
target_link_libraries(wd2_switch_replay PRIVATE deko3dd)
nx_create_nro(wd2_switch_replay NAME "WD2 Frame Replay" AUTHOR "WD2 Recomp" VERSION "0.1.0")
