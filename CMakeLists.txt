# Spider-Man: Web of Shadows — ReXGlue project
#
# Static recompilation of the Xbox 360 executable (game/default.xex) with the ReXGlue SDK, with
# host code for Windows x64, Linux x64/arm64 and Android arm64. See ARCHITECTURE.md and BUILDING.md.
#
# Configure with the SDK in tree:
#   cmake -S . -B out -DREXSDK_DIR=third_party/rexglue-sdk -G Ninja
# or against an installed SDK package:
#   cmake -S . -B out -DCMAKE_PREFIX_PATH=<sdk prefix> -G Ninja

cmake_minimum_required(VERSION 3.25)

project(wos LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(WOS_BUILD_TITLE
       "Link the recompiled title. Needs generated/wos from a rexglue codegen run on game/default.xex"
       ON)
option(WOS_TOUCH_ON_DESKTOP "Offer the touch controls on desktop builds too" OFF)
option(WOS_BUILD_TESTS "Build the touch model tests (tests/, standard library only)" OFF)
option(WOS_TOUCH_TESTS_ONLY "WOS_BUILD_TESTS without the SDK: the touch model is standard C++" OFF)
option(WOS_ENABLE_NATIVE_RENDERER "Build the native Plume Vulkan renderer" ${ANDROID})
option(WOS_ENABLE_LTO "Enable ThinLTO and section GC for Android Release builds" OFF)
set(WOS_PGO_MODE "OFF" CACHE STRING "Clang PGO mode: OFF, gen, or use")
set(WOS_PGO_PROFILE "" CACHE FILEPATH "Path to .profdata file when WOS_PGO_MODE=use")

# ---------------------------------------------------------------------------
# The arm64 fiber context switch of SDK patch 0007, run on a Linux arm64 host (the same kernel
# struct sigcontext lies under Android's ucontext_t). Built from the patched SDK tree when
# REXSDK_DIR names one; tests/fiber_ucontext_test.cpp says what it covers.
# ---------------------------------------------------------------------------
macro (wos_add_fiber_switch_test)
  if (REXSDK_DIR AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
      AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64")
    if (EXISTS "${REXSDK_DIR}/src/base/fiber_ucontext_aarch64.cpp")
      enable_language(ASM)
      add_executable(wos_fiber_ucontext_test tests/fiber_ucontext_test.cpp
                      "${REXSDK_DIR}/src/base/fiber_ucontext_aarch64.cpp"
                      "${REXSDK_DIR}/src/base/fiber_ucontext_aarch64.S")
      target_include_directories(wos_fiber_ucontext_test PRIVATE "${REXSDK_DIR}/include"
                                                                 "${REXSDK_DIR}/src")
      target_compile_options(wos_fiber_ucontext_test PRIVATE -Wall -Wextra -Wshadow -Werror)
      target_compile_features(wos_fiber_ucontext_test PRIVATE cxx_std_23)
      add_test(NAME wos_fiber_ucontext_test COMMAND wos_fiber_ucontext_test)
    else ()
      message(STATUS "wos: ${REXSDK_DIR} has no patch 0007; the fiber switch test is not built "
                     "(scripts/apply-sdk-patches.sh)")
    endif ()
  endif ()
endmacro ()

# ---------------------------------------------------------------------------
# Direct BC1/2/3/4/5 decode and packed mip-tail unit test. Self-contained; when the SDK tree is
# available it also links the real GetPackedMipOffset for the packed-tail assertions.
# ---------------------------------------------------------------------------
macro (wos_add_texture_bc_test)
  set(_wos_bc_sdk_dir "${REXSDK_DIR}")
  if (NOT _wos_bc_sdk_dir AND EXISTS
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/rexglue-sdk/src/xenos/texture_layout.cpp")
    set(_wos_bc_sdk_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/rexglue-sdk")
  endif ()
  set(_wos_bc_test_sources tests/texture_bc_test.cpp)
  if (_wos_bc_sdk_dir AND EXISTS "${_wos_bc_sdk_dir}/src/xenos/texture_layout.cpp"
      AND EXISTS "${_wos_bc_sdk_dir}/include/rex/xenos/texture.h")
    list(APPEND _wos_bc_test_sources
      "${_wos_bc_sdk_dir}/src/xenos/texture_layout.cpp"
      "${_wos_bc_sdk_dir}/src/xenos/texture_info_format.cpp")
  endif ()
  add_executable(wos_texture_bc_test ${_wos_bc_test_sources})
  target_include_directories(wos_texture_bc_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/native/renderer/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/plume"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/stub")
  if (_wos_bc_sdk_dir AND EXISTS "${_wos_bc_sdk_dir}/include/rex/xenos/texture.h")
    target_include_directories(wos_texture_bc_test PRIVATE
      "${_wos_bc_sdk_dir}/include" "${_wos_bc_sdk_dir}/src" "${_wos_bc_sdk_dir}/thirdparty")
    target_compile_definitions(wos_texture_bc_test PRIVATE WOS_TEST_WITH_REX_SDK)
  endif ()
  target_compile_features(wos_texture_bc_test PRIVATE cxx_std_23)
  add_test(NAME wos_texture_bc_test COMMAND wos_texture_bc_test)
endmacro ()

# ---------------------------------------------------------------------------
# The touch model alone, for a quick test run without the SDK.
# ---------------------------------------------------------------------------
if (WOS_TOUCH_TESTS_ONLY)
  enable_testing()
  add_executable(wos_touch_test tests/touch_test.cpp src/touch/json.cpp src/touch/layout.cpp
                                     src/touch/state.cpp src/touch/smart_context.cpp
                                     src/touch/controller_mode.cpp
                                     src/touch/sprites.cpp
                                     src/touch/kenney_sprites.cpp src/touch/wos_touch_sprites.cpp
                                     src/hooks/game_state_model.cpp)
  target_include_directories(wos_touch_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_touch_test PRIVATE cxx_std_23)
  add_test(NAME wos_touch_test COMMAND wos_touch_test)

  add_executable(wos_runtime_test tests/unresolved_hook_test.cpp src/hooks/ppc_interpreter.cpp
                                       src/wos/loose_gamepad.cpp src/hooks/game_state_model.cpp)
  target_include_directories(wos_runtime_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_runtime_test PRIVATE cxx_std_23)
  add_test(NAME wos_runtime_test COMMAND wos_runtime_test)

  add_executable(wos_bind_memo_test tests/bind_memo_test.cpp)
  target_include_directories(wos_bind_memo_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_bind_memo_test PRIVATE cxx_std_23)
  add_test(NAME wos_bind_memo_test COMMAND wos_bind_memo_test)

  add_executable(wos_swapchain_rotation_test tests/swapchain_rotation_test.cpp)
  target_include_directories(wos_swapchain_rotation_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_swapchain_rotation_test PRIVATE cxx_std_23)
  add_test(NAME wos_swapchain_rotation_test COMMAND wos_swapchain_rotation_test)

  add_executable(wos_wallcrawl_flicker_test tests/wallcrawl_flicker_test.cpp)
  target_compile_definitions(wos_wallcrawl_flicker_test PRIVATE
    WOS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_features(wos_wallcrawl_flicker_test PRIVATE cxx_std_23)
  add_test(NAME wos_wallcrawl_flicker_test COMMAND wos_wallcrawl_flicker_test)

  add_executable(wos_render_fence_progress_test tests/render_fence_progress_test.cpp)
  target_compile_definitions(wos_render_fence_progress_test PRIVATE
    WOS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_features(wos_render_fence_progress_test PRIVATE cxx_std_23)
  add_test(NAME wos_render_fence_progress_test COMMAND wos_render_fence_progress_test)

  add_executable(wos_tex_mods_test tests/tex_mods_test.cpp src/wos/tex_mods.cpp
                                  src/wos/tpf_loader.cpp src/wos/asset_pack.cpp)
  target_include_directories(wos_tex_mods_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(wos_tex_mods_test PRIVATE z)
  target_compile_features(wos_tex_mods_test PRIVATE cxx_std_23)
  add_test(NAME wos_tex_mods_test COMMAND wos_tex_mods_test)

  add_executable(wos_tpf_loader_test tests/tpf_loader_test.cpp src/wos/tpf_loader.cpp
                                     src/wos/tex_mods.cpp src/wos/asset_pack.cpp)
  target_include_directories(wos_tpf_loader_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(wos_tpf_loader_test PRIVATE z)
  target_compile_definitions(wos_tpf_loader_test PRIVATE
    WOS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_features(wos_tpf_loader_test PRIVATE cxx_std_23)
  add_test(NAME wos_tpf_loader_test COMMAND wos_tpf_loader_test)

  wos_add_texture_bc_test()
  wos_add_fiber_switch_test()
  return()
endif ()

set(REXGLUE_HOST_TOOL
    ""
    CACHE FILEPATH "A cross build: a host rexglue executable for the codegen step")
set(WOS_GAME_NAME "Spiderman-Web-Of-Shadows" CACHE STRING "Artifact and window name")
set(WOS_VERSION "" CACHE STRING "Version string, empty derives it from git describe")

# The SDK's own knobs. Tests and the profiler are not shipped.
set(REXGLUE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(REXGLUE_BUILD_PPC_TESTS OFF CACHE BOOL "" FORCE)
set(REXGLUE_ENABLE_SANITIZERS OFF CACHE BOOL "" FORCE)
set(REXGLUE_ENABLE_TSAN OFF CACHE BOOL "" FORCE)
set(REXGLUE_ENABLE_TRACY OFF CACHE BOOL "" FORCE)

# ---------------------------------------------------------------------------
# The SDK
# ---------------------------------------------------------------------------
if (REXSDK_DIR)
  if (NOT EXISTS "${REXSDK_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "REXSDK_DIR=${REXSDK_DIR} has no CMakeLists.txt. Run: git submodule update --init third_party/rexglue-sdk")
  endif ()
  add_subdirectory("${REXSDK_DIR}" rexglue-sdk)
else ()
  find_package(rexglue 0.12 REQUIRED CONFIG)
endif ()

# The title is linked only when a codegen run has produced generated/wos/wos_init.h. Without it,
# rexglue_project is not called at all: it makes generated/wos/sources.cmake a configure
# dependency, so the first ninja run would execute the codegen step, which needs the executable.
if (WOS_BUILD_TITLE AND NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/generated/wos/wos_init.h")
  message(STATUS "wos: generated/wos/wos_init.h is absent (no codegen run yet); building the port code only")
  set(WOS_BUILD_TITLE OFF)
endif ()

if (WOS_BUILD_TITLE)
  rexglue_project(wos OUTPUT_DIR generated/wos)
else ()
  set(REXGLUE_ENTRYPOINT_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated/wos")
endif ()

string(TOUPPER "${WOS_GAME_NAME}" WOS_GAME_NAME_UPPER)
string(REGEX REPLACE "[^A-Z0-9]" "_" WOS_GAME_NAME_IDENT "${WOS_GAME_NAME_UPPER}")
# The window and app name keeps the game name's spelling; only the artifact name is folded.
string(REPLACE "-" " " WOS_GAME_TITLE "${WOS_GAME_NAME}")

# ---------------------------------------------------------------------------
# Rootless custom GPU drivers on Android: libadrenotools (with liblinkernsbypass) is linked into
# the host and its four hook libraries are packaged through jniLibs/arm64-v8a.
# ---------------------------------------------------------------------------
if (ANDROID)
  set(WOS_ADRENOTOOLS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/adrenotools")
  if (NOT EXISTS "${WOS_ADRENOTOOLS_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "wos: ${WOS_ADRENOTOOLS_DIR} is missing (libadrenotools)")
  endif ()
  set(GEN_INSTALL_TARGET OFF CACHE BOOL "" FORCE)
  add_subdirectory("${WOS_ADRENOTOOLS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/adrenotools")
  set(WOS_ADRENOTOOLS_HOOK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/android/app/build/wos_hooks/arm64-v8a")
  foreach (wos_hook_target main_hook file_redirect_hook gsl_alloc_hook hook_impl)
    set_target_properties(${wos_hook_target} PROPERTIES
      LIBRARY_OUTPUT_DIRECTORY "${WOS_ADRENOTOOLS_HOOK_DIR}")
  endforeach ()
endif ()

# ---------------------------------------------------------------------------
# Port sources, compiled into the host. OBJECT and never STATIC: the linker takes an object out of
# an archive only for a symbol still undefined, and the hash table hook replaces a weak generated
# symbol (see the SDK's hooks documentation).
# ---------------------------------------------------------------------------
add_library(
  wos_common OBJECT
  src/hooks/game_state.cpp
  src/hooks/game_state_model.cpp
  src/hooks/hash_table.cpp
  src/hooks/language_hooks.cpp
  src/hooks/menu_options_hooks.cpp
  src/hooks/native_renderer_hooks.cpp
  src/hooks/ppc_interpreter.cpp
  src/hooks/unresolved.cpp
  src/touch/json.cpp
  src/touch/layout.cpp
  src/touch/state.cpp
  src/touch/smart_context.cpp
  src/touch/controller_mode.cpp
  src/touch/driver.cpp
  src/touch/module.cpp
  src/touch/listener.cpp
  src/touch/overlay.cpp
  src/touch/settings.cpp
  src/wos/loose_gamepad.cpp
  src/wos/port.cpp
  src/wos/paths.cpp
  src/wos/video_settings.cpp
  src/wos/asset_pack.cpp
  src/wos/tex_mods.cpp
  src/wos/tpf_loader.cpp
  src/wos/ui_assets.cpp
  src/wos/menu_font.cpp
  src/wos/ui_lang.cpp
  src/startup_selftest.cpp
  src/touch/sprites.cpp
  src/touch/kenney_sprites.cpp
  src/touch/wos_touch_sprites.cpp
  src/touch/atlas.cpp
)

# The touch sprites are one PNG (src/touch/kenney_atlas.png, from scripts/touch/make_touch_atlas.py
# out of third_party/kenney-mobile-controls). It is read here as hex and written into a source
# file as a byte array, so the atlas is compiled in on every platform with no extra tool: the
# overlay decodes it with the SDK's stb_image at run time.
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/src/touch/kenney_atlas.png WOS_ATLAS_HEX HEX)
string(REGEX REPLACE "(..)" "0x\\1, " WOS_ATLAS_BYTES "${WOS_ATLAS_HEX}")
string(STRIP "${WOS_ATLAS_BYTES}" WOS_ATLAS_BYTES)
set(WOS_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/wos_generated)
configure_file(src/touch/kenney_atlas_png.cpp.in ${WOS_GENERATED_DIR}/kenney_atlas_png.cpp @ONLY)

file(READ ${CMAKE_CURRENT_SOURCE_DIR}/src/touch/wos_touch_atlas.png WOS_TOUCH_ATLAS_PNG_HEX HEX)
string(REGEX REPLACE "(..)" "0x\\1, " WOS_TOUCH_ATLAS_PNG_BYTES "${WOS_TOUCH_ATLAS_PNG_HEX}")
string(STRIP "${WOS_TOUCH_ATLAS_PNG_BYTES}" WOS_TOUCH_ATLAS_PNG_BYTES)
configure_file(src/touch/wos_touch_atlas_png.cpp.in ${WOS_GENERATED_DIR}/wos_touch_atlas_png.cpp @ONLY)

# The menu's typeface (assets/fonts, SIL Open Font License) is embedded the same way, so the host,
# the APK and the tests all draw with the same vector face and no system font can change the look.
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/ChakraPetch-Regular.ttf WOS_MENU_FONT_HEX HEX)
string(REGEX REPLACE "(..)" "0x\\1, " WOS_MENU_FONT_BYTES "${WOS_MENU_FONT_HEX}")
string(STRIP "${WOS_MENU_FONT_BYTES}" WOS_MENU_FONT_BYTES)
configure_file(src/wos/menu_font_ttf.cpp.in ${WOS_GENERATED_DIR}/menu_font_ttf.cpp @ONLY)

# Brazilian Portuguese translation table (5050 NUL-terminated Latin-1 strings, built from the
# official English globaltext pack). Embedded the same way as the font; no game file is touched,
# the runtime overrides the loaded text pointers only when wos.language = pt_br.
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/src/wos/lang_ptbr.bin WOS_LANG_PTBR_HEX HEX)
string(REGEX REPLACE "(..)" "0x\\1, " WOS_LANG_PTBR_BYTES "${WOS_LANG_PTBR_HEX}")
string(STRIP "${WOS_LANG_PTBR_BYTES}" WOS_LANG_PTBR_BYTES)
configure_file(src/wos/lang_ptbr_data.cpp.in ${WOS_GENERATED_DIR}/lang_ptbr_data.cpp @ONLY)

if (WOS_BUILD_TITLE)
  rexglue_setup_host_library(wos_common)
else ()
  # No codegen output: compile and link the port code against the SDK without the codegen step.
  rexglue_apply_target_settings(wos_common)
  target_include_directories(
    wos_common PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src
                        ${REXGLUE_ENTRYPOINT_INCLUDE_DIR}
  )
  target_link_libraries(wos_common PRIVATE rex::sdk)
endif ()

target_link_libraries(wos_common PRIVATE z)

target_sources(wos_common PRIVATE ${WOS_GENERATED_DIR}/kenney_atlas_png.cpp
                                  ${WOS_GENERATED_DIR}/wos_touch_atlas_png.cpp
                                  ${WOS_GENERATED_DIR}/menu_font_ttf.cpp
                                  ${WOS_GENERATED_DIR}/lang_ptbr_data.cpp)
# atlas.cpp compiles the SDK's stb_image.h privately (PNG only); third-party code, so not -Werror.
set_source_files_properties(src/touch/atlas.cpp src/touch/kenney_sprites.cpp
                            src/touch/wos_touch_sprites.cpp
                            ${WOS_GENERATED_DIR}/kenney_atlas_png.cpp
                            ${WOS_GENERATED_DIR}/wos_touch_atlas_png.cpp
                            PROPERTIES COMPILE_OPTIONS -w)
if (NOT EXISTS "${REXSDK_DIR}/thirdparty/stb/stb_image.h")
  message(FATAL_ERROR "wos: ${REXSDK_DIR}/thirdparty/stb/stb_image.h is missing; the touch overlay decodes its sprite atlas with it")
endif ()
target_include_directories(wos_common SYSTEM PRIVATE "${REXSDK_DIR}/thirdparty/stb")

target_compile_definitions(
  wos_common PRIVATE WOS_GAME_NAME="${WOS_GAME_NAME}" WOS_GAME_TITLE="${WOS_GAME_TITLE}"
                     WOS_TOUCH_DEFAULT_ENABLED=$<BOOL:${ANDROID}>
)
if (WOS_TOUCH_ON_DESKTOP)
  target_compile_definitions(wos_common PRIVATE WOS_TOUCH_DEFAULT_ENABLED=1)
endif()
if (REXSDK_DIR)
  # ImGui ships inside rexbase; its headers are a private include of the SDK's UI module.
  target_include_directories(wos_common SYSTEM PRIVATE "${REXSDK_DIR}/thirdparty")
endif ()

# ---------------------------------------------------------------------------
# Native Plume Vulkan renderer (Android primary path, runtime toggleable to Xenos fallback)
# ---------------------------------------------------------------------------
if (WOS_ENABLE_NATIVE_RENDERER)
  find_program(WOS_DXC NAMES dxc dxc-linux
               HINTS "$ENV{WOS_DXC}" "$ENV{WOS_DXC_DIR}" "/usr/local/bin"
               REQUIRED)
  get_filename_component(wos_dxc_dir "${WOS_DXC}" DIRECTORY)
  set(wos_dxc_lib_env "${wos_dxc_dir}/../lib:${wos_dxc_dir}/../../lib/x64:$ENV{LD_LIBRARY_PATH}")

  set(wos_renderer_gen "${CMAKE_CURRENT_BINARY_DIR}/wos_renderer_gen")
  set(wos_renderer_src "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/native/renderer/src")
  set(wos_renderer_hlsl "${wos_renderer_src}/gpu/shaders/hlsl")
  file(MAKE_DIRECTORY "${wos_renderer_gen}/shaders")
  file(GLOB wos_renderer_hlsli "${wos_renderer_hlsl}/*.hlsli")
  set(wos_renderer_shader_headers)
  foreach (shader
           copy_vs:vs_6_0 present_vs:vs_6_0 imgui_vs:vs_6_0 blit_ps:ps_6_0 blit_fast_ps:ps_6_0 copy_depth_ps:ps_6_0
           copy_depth_f24_ps:ps_6_0 imgui_ps:ps_6_0 taa_ps:ps_6_0
           velocity_resolve_2x_ps:ps_6_0 velocity_resolve_4x_ps:ps_6_0 velocity_resolve_8x_ps:ps_6_0
           resolve_msaa_color_2x_ps:ps_6_0 resolve_msaa_color_4x_ps:ps_6_0 resolve_msaa_color_8x_ps:ps_6_0
           resolve_msaa_depth_2x_ps:ps_6_0 resolve_msaa_depth_4x_ps:ps_6_0 resolve_msaa_depth_8x_ps:ps_6_0
           derive_depth_stencil_2x_ps:ps_6_0 derive_depth_stencil_4x_ps:ps_6_0 derive_depth_stencil_8x_ps:ps_6_0)
    string(REPLACE ":" ";" parts "${shader}")
    list(GET parts 0 stem)
    list(GET parts 1 profile)
    set(arguments -spirv -fvk-use-dx-layout)
    if (profile MATCHES "^vs")
      list(APPEND arguments -fvk-invert-y)
    endif ()
    set(header "${wos_renderer_gen}/shaders/${stem}.hlsl.spirv.h")
    add_custom_command(
      OUTPUT "${header}"
      COMMAND ${CMAKE_COMMAND} -E env "LD_LIBRARY_PATH=${wos_dxc_lib_env}"
              "${WOS_DXC}" -T ${profile} -HV 2021 -all-resources-bound -Wno-ignored-attributes
              ${arguments} -I "${wos_renderer_hlsl}" -Fh "${header}" "${wos_renderer_hlsl}/${stem}.hlsl"
              -Vn "g_${stem}_spirv"
      DEPENDS "${wos_renderer_hlsl}/${stem}.hlsl" ${wos_renderer_hlsli}
      COMMENT "wos: compiling native renderer shader ${stem}.hlsl (${profile}, SPIR-V)"
      VERBATIM)
    list(APPEND wos_renderer_shader_headers "${header}")
  endforeach ()

  set(wos_shader_cache_cpp "${wos_renderer_gen}/wos_shader_cache.cpp")
  add_custom_command(
    OUTPUT "${wos_shader_cache_cpp}"
    COMMAND sh -c "gzip -dc \"${CMAKE_CURRENT_SOURCE_DIR}/assets/shaders/wos_shader_cache.cpp.gz\" > \"${wos_shader_cache_cpp}\""
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/assets/shaders/wos_shader_cache.cpp.gz"
    COMMENT "wos: decompressing pre-translated WoS SPIR-V shader cache"
    VERBATIM)

  add_library(wos_renderer_shader_cache OBJECT "${wos_shader_cache_cpp}")
  target_include_directories(wos_renderer_shader_cache PRIVATE "${wos_renderer_src}/gpu/shaders")
  target_compile_options(wos_renderer_shader_cache PRIVATE -O0 -w -fvisibility=hidden)

  set(wos_plume_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/plume")
  add_library(wos_plume OBJECT "${wos_plume_dir}/plume_vulkan.cpp")
  target_include_directories(
    wos_plume PRIVATE
    "${wos_plume_dir}"
    "${wos_plume_dir}/contrib/volk"
    "${wos_plume_dir}/contrib/Vulkan-Headers/include"
    "${wos_plume_dir}/contrib/VulkanMemoryAllocator/include"
  )
  target_compile_definitions(wos_plume PRIVATE NDEBUG NOMINMAX WIN32_LEAN_AND_MEAN)
  if (ANDROID)
    target_compile_definitions(wos_plume PRIVATE VK_USE_PLATFORM_ANDROID_KHR WOS_HAVE_ADRENOTOOLS=1)
    target_include_directories(wos_plume SYSTEM PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/adrenotools/include")
  endif ()
  target_compile_options(wos_plume PRIVATE -O3 -w -fvisibility=hidden)

  set(wos_zstd_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd")
  file(GLOB wos_zstd_sources "${wos_zstd_dir}/common/*.c" "${wos_zstd_dir}/decompress/*.c")
  add_library(wos_renderer_zstd OBJECT ${wos_zstd_sources})
  target_include_directories(wos_renderer_zstd PRIVATE "${wos_zstd_dir}" "${wos_zstd_dir}/common")
  target_compile_definitions(wos_renderer_zstd PRIVATE ZSTD_DISABLE_ASM ZSTD_TRACE=0 XXH_NAMESPACE=ZSTD_)
  target_compile_options(wos_renderer_zstd PRIVATE -O3 -w -fvisibility=hidden)

  set(wos_zerofg_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zerofg")
  add_library(
    wos_zerofg OBJECT
    "${wos_zerofg_dir}/src/zerofg.cc"
    "${wos_zerofg_dir}/src/df/df_context.cc"
    "${wos_zerofg_dir}/src/rc7/rc7_context.cc"
    "${wos_zerofg_dir}/src/hud/hud_layer.cc")
  target_include_directories(
    wos_zerofg PRIVATE
    "${wos_zerofg_dir}/include"
    "${wos_zerofg_dir}/src"
    "${wos_zerofg_dir}/shaders/prebuilt/rc3"
    "${wos_plume_dir}/contrib/Vulkan-Headers/include")
  target_compile_features(wos_zerofg PRIVATE cxx_std_20)
  target_compile_definitions(wos_zerofg PRIVATE VK_NO_PROTOTYPES=1)
  if (ANDROID)
    target_compile_definitions(wos_zerofg PRIVATE VK_USE_PLATFORM_ANDROID_KHR)
  endif ()
  target_compile_options(wos_zerofg PRIVATE -O3 -w -fvisibility=hidden)

  set(wos_winfg_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/winfg")
  add_library(wos_winfg OBJECT "${wos_winfg_dir}/src/framegen.cpp")
  target_include_directories(
    wos_winfg PRIVATE
    "${wos_winfg_dir}/src"
    "${wos_plume_dir}/contrib/Vulkan-Headers/include")
  target_compile_features(wos_winfg PRIVATE cxx_std_17)
  target_compile_definitions(wos_winfg PRIVATE VK_NO_PROTOTYPES=1)
  if (ANDROID)
    target_compile_definitions(wos_winfg PRIVATE VK_USE_PLATFORM_ANDROID_KHR)
  endif ()
  target_compile_options(wos_winfg PRIVATE -O3 -w -fvisibility=hidden)

  set(wos_renderer_sources
      gpu/settings.cpp gpu/device.cpp gpu/frame_ring.cpp gpu/frame_gen.cpp gpu/present.cpp gpu/imgui_overlay.cpp
      gpu/format.cpp gpu/textures.cpp gpu/touch_prompt_sheets.cpp gpu/surfaces.cpp
      gpu/vertex_layout.cpp gpu/draw.cpp
      gpu/render_thread.cpp gpu/resolve.cpp gpu/trace.cpp gpu/pipeline/pipeline_cache.cpp
      gpu/gpu_timing.cpp gpu/memory_report.cpp gpu/pipeline/pso_records.cpp
      gpu/pipeline/pso_precache.cpp gpu/pipeline/pso_predictor.cpp gpu/taa.cpp
      gpu/shaders/guest_shaders.cpp gpu/hooks/state.cpp gpu/hooks/resource.cpp
      platform/display.cpp)
  list(TRANSFORM wos_renderer_sources PREPEND "${wos_renderer_src}/")
  add_library(
    wos_renderer OBJECT
    ${wos_renderer_sources}
    ${wos_renderer_shader_headers}
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/smolv/smolv.cpp")
  set_source_files_properties(
    "${wos_renderer_src}/gpu/hooks/state.cpp"
    "${wos_renderer_src}/gpu/hooks/resource.cpp"
    PROPERTIES COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/native/renderer/wos_renderer_names.h")
  set(wos_renderer_includes
      "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/native/compat"
      "${wos_renderer_src}"
      "${wos_renderer_gen}"
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/smolv"
      "${wos_zstd_dir}"
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/renderdoc"
      "${wos_plume_dir}"
      "${wos_plume_dir}/contrib/volk"
      "${wos_plume_dir}/contrib/Vulkan-Headers/include"
      "${wos_plume_dir}/contrib/VulkanMemoryAllocator/include"
      "${wos_zerofg_dir}/include"
      "${wos_winfg_dir}/src"
      "${REXSDK_DIR}/include"
      "${REXSDK_DIR}/thirdparty/xxHash"
      "${REXSDK_DIR}/thirdparty/fmt/include")
  rexglue_apply_target_settings(wos_renderer)
  target_link_libraries(wos_renderer PRIVATE rex::sdk)
  target_include_directories(wos_renderer BEFORE PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/native/compat")
  target_include_directories(wos_renderer PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_include_directories(wos_renderer SYSTEM PRIVATE ${wos_renderer_includes})
  target_compile_definitions(wos_renderer PRIVATE NDEBUG NOMINMAX WIN32_LEAN_AND_MEAN PLUME_NO_VOLK_IMPLEMENTATION)
  target_compile_options(wos_renderer PRIVATE -O3 -w -fvisibility=hidden)

  target_sources(
    wos_common PRIVATE
    src/gpu/native/compat/cvar_compat.cpp
    src/gpu/native/native_renderer.cpp
    src/gpu/native/native_overlay_renderer.cpp)
  set_source_files_properties(
    src/gpu/native/compat/cvar_compat.cpp
    src/gpu/native/native_renderer.cpp
    src/gpu/native/native_overlay_renderer.cpp
    src/hooks/native_renderer_hooks.cpp
    PROPERTIES
    INCLUDE_DIRECTORIES "${wos_renderer_includes}"
    COMPILE_OPTIONS "-w")
  # The overlay updates the host brightness cvars through the SDK compatibility shim.
  set_source_files_properties(
    src/touch/overlay.cpp
    PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/native/compat")
  target_compile_definitions(wos_common PRIVATE WOS_ENABLE_NATIVE_RENDERER=1 PLUME_NO_VOLK_IMPLEMENTATION)
endif ()

if (ANDROID)
  # The physical-controller monitor resolves SDL3 symbols at runtime on Android, like the native
  # renderer's SDL lifecycle watch, and needs SDL's event/gamepad headers to name the event types.
  if (TARGET SDL3::Headers)
    target_include_directories(wos_common SYSTEM PRIVATE
                               $<TARGET_PROPERTY:SDL3::Headers,INTERFACE_INCLUDE_DIRECTORIES>)
  elseif (TARGET SDL3::SDL3-shared)
    target_include_directories(wos_common SYSTEM PRIVATE
                               $<TARGET_PROPERTY:SDL3::SDL3-shared,INTERFACE_INCLUDE_DIRECTORIES>)
  elseif (REXSDK_DIR)
    target_include_directories(wos_common SYSTEM PRIVATE "${REXSDK_DIR}/thirdparty/sdl3/include")
  endif ()
endif ()

# ---------------------------------------------------------------------------
# The host
# ---------------------------------------------------------------------------
# Android's Gradle plugin names the output folders itself; it packages what lands there. Desktop
# builds put the host and the staged runtime next to each other under bin/.
if (NOT ANDROID)
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif ()

if (WOS_BUILD_TITLE)
  if (ANDROID)
    # SDL's Java activity loads libmain.so and calls SDL_main, which main.cpp defines itself on
    # Android so that the startup self-test runs before the arguments are parsed.
    add_library(main SHARED src/main.cpp $<TARGET_OBJECTS:wos_common>)
    set_target_properties(main PROPERTIES OUTPUT_NAME "main")
    set(WOS_HOST_TARGET main)
  elseif (WIN32)
    add_executable(wos WIN32 src/main.cpp $<TARGET_OBJECTS:wos_common>)
    set(WOS_HOST_TARGET wos)
  else ()
    add_executable(wos src/main.cpp $<TARGET_OBJECTS:wos_common>)
    set(WOS_HOST_TARGET wos)
  endif ()

  # The host's entry point names the game too (the window title it hands to TitleApp).
  target_compile_definitions(${WOS_HOST_TARGET} PRIVATE WOS_GAME_NAME="${WOS_GAME_NAME}"
                                                  WOS_GAME_TITLE="${WOS_GAME_TITLE}")
  if (ANDROID)
    rexglue_setup_target(main)
    if (WOS_ENABLE_LTO AND CMAKE_BUILD_TYPE STREQUAL "Release")
      foreach (_wos_lto_tgt wos_plume wos_renderer wos_zerofg wos_winfg main)
        if (TARGET ${_wos_lto_tgt})
          target_compile_options(${_wos_lto_tgt} PRIVATE -flto=thin -ffunction-sections -fdata-sections)
        endif ()
      endforeach ()
      target_link_options(main PRIVATE -flto=thin -Wl,--gc-sections)
    endif ()
    if (WOS_PGO_MODE STREQUAL "gen")
      foreach (_wos_pgo_tgt wos_plume wos_renderer main)
        if (TARGET ${_wos_pgo_tgt})
          target_compile_options(${_wos_pgo_tgt} PRIVATE -fprofile-generate)
        endif ()
      endforeach ()
      target_link_options(main PRIVATE -fprofile-generate)
    elseif (WOS_PGO_MODE STREQUAL "use" AND WOS_PGO_PROFILE)
      foreach (_wos_pgo_tgt wos_plume wos_renderer main)
        if (TARGET ${_wos_pgo_tgt})
          target_compile_options(${_wos_pgo_tgt} PRIVATE "-fprofile-use=${WOS_PGO_PROFILE}" -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date)
        endif ()
      endforeach ()
    endif ()
    if (WOS_ENABLE_NATIVE_RENDERER)
      target_sources(
        main PRIVATE
        $<TARGET_OBJECTS:wos_plume>
        $<TARGET_OBJECTS:wos_renderer>
        $<TARGET_OBJECTS:wos_renderer_zstd>
        $<TARGET_OBJECTS:wos_zerofg>
        $<TARGET_OBJECTS:wos_winfg>
        $<TARGET_OBJECTS:wos_renderer_shader_cache>)
      target_compile_definitions(main PRIVATE WOS_ENABLE_NATIVE_RENDERER=1)
    endif ()
    target_link_libraries(main PRIVATE log dl android z)
    target_compile_definitions(main PRIVATE WOS_HAVE_ADRENOTOOLS=1)
    if (TARGET adrenotools)
      target_link_libraries(main PRIVATE adrenotools)
      add_dependencies(main main_hook file_redirect_hook gsl_alloc_hook hook_impl)
    endif ()
    # The host never links SDL3 - the provider modules load it at runtime - but SDL_main.h's rename
    # of main to SDL_main needs SDL's headers, and its generated SDL_config.h lives in SDL's build
    # tree: both are the SDL3::Headers interface target's include directories, nothing to link.
    if (TARGET SDL3::Headers)
      target_include_directories(main SYSTEM PRIVATE
                                 $<TARGET_PROPERTY:SDL3::Headers,INTERFACE_INCLUDE_DIRECTORIES>)
    elseif (TARGET SDL3::SDL3-shared)
      target_include_directories(
        main SYSTEM PRIVATE $<TARGET_PROPERTY:SDL3::SDL3-shared,INTERFACE_INCLUDE_DIRECTORIES>)
    else ()
      target_include_directories(main SYSTEM PRIVATE "${REXSDK_DIR}/thirdparty/sdl3/include")
    endif ()
  else ()
    rexglue_setup_target(wos)
    target_link_libraries(wos PRIVATE z)
    set_target_properties(wos PROPERTIES OUTPUT_NAME "${WOS_GAME_NAME}")
  endif ()
else ()
  # The default target builds this: the SDK's libraries and modules for the target, then the port
  # sources. (wos_common is an object library, which does not pull its link dependencies in.)
  add_custom_target(wos_port_code)
  add_dependencies(wos_port_code wos_common)
  message(STATUS "wos: building the port code only (WOS_BUILD_TITLE=${WOS_BUILD_TITLE}); run the "
                 "codegen step to link the title, see BUILDING.md")
endif ()

# ---------------------------------------------------------------------------
# Tests: the touch model with the standard library only, so they run on any host.
# ---------------------------------------------------------------------------
if (WOS_BUILD_TESTS)
  enable_testing()
  add_executable(wos_touch_test tests/touch_test.cpp src/touch/json.cpp src/touch/layout.cpp
                                     src/touch/state.cpp src/touch/smart_context.cpp
                                     src/touch/controller_mode.cpp
                                     src/touch/sprites.cpp
                                     src/touch/kenney_sprites.cpp src/touch/wos_touch_sprites.cpp
                                     src/hooks/game_state_model.cpp)
  target_include_directories(wos_touch_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_touch_test PRIVATE cxx_std_23)
  add_test(NAME wos_touch_test COMMAND wos_touch_test)

  add_executable(wos_runtime_test tests/unresolved_hook_test.cpp src/hooks/ppc_interpreter.cpp
                                       src/wos/loose_gamepad.cpp src/hooks/game_state_model.cpp)
  target_include_directories(wos_runtime_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_runtime_test PRIVATE cxx_std_23)
  add_test(NAME wos_runtime_test COMMAND wos_runtime_test)

  add_executable(wos_bind_memo_test tests/bind_memo_test.cpp)
  target_include_directories(wos_bind_memo_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_bind_memo_test PRIVATE cxx_std_23)
  add_test(NAME wos_bind_memo_test COMMAND wos_bind_memo_test)

  add_executable(wos_swapchain_rotation_test tests/swapchain_rotation_test.cpp)
  target_include_directories(wos_swapchain_rotation_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_swapchain_rotation_test PRIVATE cxx_std_23)
  add_test(NAME wos_swapchain_rotation_test COMMAND wos_swapchain_rotation_test)

  add_executable(wos_wallcrawl_flicker_test tests/wallcrawl_flicker_test.cpp)
  target_compile_definitions(wos_wallcrawl_flicker_test PRIVATE
    WOS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_features(wos_wallcrawl_flicker_test PRIVATE cxx_std_23)
  add_test(NAME wos_wallcrawl_flicker_test COMMAND wos_wallcrawl_flicker_test)

  add_executable(wos_render_fence_progress_test tests/render_fence_progress_test.cpp)
  target_compile_definitions(wos_render_fence_progress_test PRIVATE
    WOS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_features(wos_render_fence_progress_test PRIVATE cxx_std_23)
  add_test(NAME wos_render_fence_progress_test COMMAND wos_render_fence_progress_test)

  add_executable(wos_tex_mods_test tests/tex_mods_test.cpp src/wos/tex_mods.cpp
                                  src/wos/tpf_loader.cpp src/wos/asset_pack.cpp)
  target_include_directories(wos_tex_mods_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(wos_tex_mods_test PRIVATE z)
  target_compile_features(wos_tex_mods_test PRIVATE cxx_std_23)
  add_test(NAME wos_tex_mods_test COMMAND wos_tex_mods_test)

  add_executable(wos_tpf_loader_test tests/tpf_loader_test.cpp src/wos/tpf_loader.cpp
                                     src/wos/tex_mods.cpp src/wos/asset_pack.cpp)
  target_include_directories(wos_tpf_loader_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(wos_tpf_loader_test PRIVATE z)
  target_compile_definitions(wos_tpf_loader_test PRIVATE
    WOS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_features(wos_tpf_loader_test PRIVATE cxx_std_23)
  add_test(NAME wos_tpf_loader_test COMMAND wos_tpf_loader_test)

  wos_add_texture_bc_test()
  wos_add_fiber_switch_test()
endif ()
