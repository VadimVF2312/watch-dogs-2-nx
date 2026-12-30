cmake_minimum_required(VERSION 3.16)
project(wd2_recomp_bootstrap C)

set(CMAKE_C_STANDARD 11)
enable_language(ASM)

# Host-side bootstrap tools/runtime prototypes.
# This does NOT build a Switch ROM and does NOT contain game code/assets.

add_library(wd2_runtime STATIC
    runtime/src/wd2_runtime.c
    runtime/src/stubs_kernel.c
    runtime/src/stubs_libc.c
    runtime/src/stubs_fios2.c
    runtime/src/stubs_gnm.c
    runtime/src/wd2_split_file.c
    runtime/src/wd2_format.c
    runtime/src/wd2_vmem.c
    runtime/src/wd2_settings.c
    runtime/src/wd2_pad.c
    runtime/src/wd2_savedata.c
    runtime/src/wd2_libc_data.c
    runtime/src/wd2_gpu.c
    runtime/src/wd2_gcn.c
    runtime/src/wd2_tile.c
    runtime/src/wd2_nid_names_generated.c
)

target_include_directories(wd2_runtime PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include
)

add_library(wd2_loader STATIC
    loader/loader.c
    loader/import_dispatch.c
    loader/shim_registry.c
    loader/gnm_shims.c
)

target_include_directories(wd2_loader PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/loader
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/include
)

add_executable(wd2_loader_probe
    loader/probe_main.c
)

target_link_libraries(wd2_loader_probe PRIVATE wd2_loader wd2_runtime)

add_executable(wd2_dispatcher_smoke
    loader/dispatcher_smoke_main.c
)
target_link_libraries(wd2_dispatcher_smoke PRIVATE wd2_loader wd2_runtime)

add_executable(wd2_split_smoke
    loader/split_smoke_main.c
)
target_link_libraries(wd2_split_smoke PRIVATE wd2_loader wd2_runtime)

add_executable(wd2_runtime_smoke
    loader/runtime_smoke_main.c
)
target_link_libraries(wd2_runtime_smoke PRIVATE wd2_loader wd2_runtime)

target_compile_definitions(wd2_runtime_smoke PRIVATE WD2_SETTINGS_TEMPLATE="${CMAKE_CURRENT_SOURCE_DIR}/switch/settings.ini")

add_executable(wd2_image_dump
    loader/dump_image_main.c
)
target_link_libraries(wd2_image_dump PRIVATE wd2_loader wd2_runtime)

# x86-64 host execution harness (not part of the Switch build).
add_executable(wd2_host_runner
    loader/host_runner_main.c
    loader/host_threads.c
    loader/host_fibers.c
    loader/native_bridge.c
    loader/wd2_os_windows.c
    loader/native_trampoline.S
)
target_link_libraries(wd2_host_runner PRIVATE wd2_loader wd2_runtime)

# Memory, threads and fibers without the game; switch/ builds the same test.
add_executable(wd2_layer_smoke
    loader/layer_smoke_main.c
    loader/layer_test.c
    loader/host_threads.c
    loader/host_fibers.c
    loader/native_bridge.c
    loader/wd2_os_windows.c
    loader/native_trampoline.S
)
target_link_libraries(wd2_layer_smoke PRIVATE wd2_loader wd2_runtime)

if (MSVC)
  target_compile_options(wd2_runtime PRIVATE /W3)
  target_compile_options(wd2_loader PRIVATE /W3)
else()
  target_compile_options(wd2_runtime PRIVATE -Wall -Wextra -Wpedantic)
  target_compile_options(wd2_loader PRIVATE -Wall -Wextra -Wpedantic)
  target_compile_options(wd2_dispatcher_smoke PRIVATE -Wall -Wextra)
  target_compile_options(wd2_split_smoke PRIVATE -Wall -Wextra)
  target_compile_options(wd2_runtime_smoke PRIVATE -Wall -Wextra)
  target_compile_options(wd2_image_dump PRIVATE -Wall -Wextra)
  target_compile_options(wd2_host_runner PRIVATE -Wall -Wextra)
endif()

# Host renderer: needs the Vulkan SDK headers (VULKAN_SDK) and a Cygwin compiler.
if (CYGWIN AND EXISTS "$ENV{VULKAN_SDK}/Include/vulkan/vulkan.h")
  execute_process(COMMAND cygpath -u "$ENV{VULKAN_SDK}/Include" OUTPUT_VARIABLE WD2_VK_INCLUDE OUTPUT_STRIP_TRAILING_WHITESPACE)
  add_library(wd2_gpu_vk STATIC loader/gpu_vk.c loader/gnm_state.c)
  target_include_directories(wd2_gpu_vk PUBLIC loader)
  target_include_directories(wd2_gpu_vk SYSTEM PRIVATE "${WD2_VK_INCLUDE}")
  target_compile_options(wd2_gpu_vk PRIVATE -Wall -Wextra)
  target_link_libraries(wd2_gpu_vk PUBLIC wd2_runtime)
  add_executable(wd2_gpu_replay loader/gpu_replay_main.c)
  target_compile_options(wd2_gpu_replay PRIVATE -Wall -Wextra)
  target_link_libraries(wd2_gpu_replay PRIVATE wd2_gpu_vk)
  target_compile_definitions(wd2_host_runner PRIVATE WD2_HAVE_VK)
  target_link_libraries(wd2_host_runner PRIVATE wd2_gpu_vk)
endif()
