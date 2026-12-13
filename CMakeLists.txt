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
# The touch model alone, for a quick test run without the SDK.
# ---------------------------------------------------------------------------
if (WOS_TOUCH_TESTS_ONLY)
  enable_testing()
  add_executable(wos_touch_test tests/touch_test.cpp src/touch/json.cpp src/touch/layout.cpp
                                     src/touch/state.cpp src/touch/sprites.cpp
                                     src/touch/kenney_sprites.cpp src/hooks/game_state_model.cpp)
  target_include_directories(wos_touch_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_touch_test PRIVATE cxx_std_23)
  add_test(NAME wos_touch_test COMMAND wos_touch_test)

  add_executable(wos_runtime_test tests/unresolved_hook_test.cpp src/hooks/ppc_interpreter.cpp
                                       src/wos/loose_gamepad.cpp src/hooks/game_state_model.cpp)
  target_include_directories(wos_runtime_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_runtime_test PRIVATE cxx_std_23)
  add_test(NAME wos_runtime_test COMMAND wos_runtime_test)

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
# Port sources, compiled into the host. OBJECT and never STATIC: the linker takes an object out of
# an archive only for a symbol still undefined, and the hash table hook replaces a weak generated
# symbol (see the SDK's hooks documentation).
# ---------------------------------------------------------------------------
add_library(
  wos_common OBJECT
  src/hooks/game_state.cpp
  src/hooks/game_state_model.cpp
  src/hooks/hash_table.cpp
  src/hooks/menu_options_hooks.cpp
  src/hooks/ppc_interpreter.cpp
  src/hooks/unresolved.cpp
  src/touch/json.cpp
  src/touch/layout.cpp
  src/touch/state.cpp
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
  src/wos/ui_assets.cpp
  src/wos/menu_font.cpp
  src/startup_selftest.cpp
  src/touch/sprites.cpp
  src/touch/kenney_sprites.cpp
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

# The menu's typeface (assets/fonts, SIL Open Font License) is embedded the same way, so the host,
# the APK and the tests all draw with the same vector face and no system font can change the look.
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/ChakraPetch-Regular.ttf WOS_MENU_FONT_HEX HEX)
string(REGEX REPLACE "(..)" "0x\\1, " WOS_MENU_FONT_BYTES "${WOS_MENU_FONT_HEX}")
string(STRIP "${WOS_MENU_FONT_BYTES}" WOS_MENU_FONT_BYTES)
configure_file(src/wos/menu_font_ttf.cpp.in ${WOS_GENERATED_DIR}/menu_font_ttf.cpp @ONLY)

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

target_sources(wos_common PRIVATE ${WOS_GENERATED_DIR}/kenney_atlas_png.cpp
                                  ${WOS_GENERATED_DIR}/menu_font_ttf.cpp)
# atlas.cpp compiles the SDK's stb_image.h privately (PNG only); third-party code, so not -Werror.
set_source_files_properties(src/touch/atlas.cpp src/touch/kenney_sprites.cpp
                            ${WOS_GENERATED_DIR}/kenney_atlas_png.cpp PROPERTIES COMPILE_OPTIONS -w)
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
    target_link_libraries(main PRIVATE log dl)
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
                                     src/touch/state.cpp src/touch/sprites.cpp
                                     src/touch/kenney_sprites.cpp src/hooks/game_state_model.cpp)
  target_include_directories(wos_touch_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_touch_test PRIVATE cxx_std_23)
  add_test(NAME wos_touch_test COMMAND wos_touch_test)

  add_executable(wos_runtime_test tests/unresolved_hook_test.cpp src/hooks/ppc_interpreter.cpp
                                       src/wos/loose_gamepad.cpp src/hooks/game_state_model.cpp)
  target_include_directories(wos_runtime_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_compile_features(wos_runtime_test PRIVATE cxx_std_23)
  add_test(NAME wos_runtime_test COMMAND wos_runtime_test)

  wos_add_fiber_switch_test()
endif ()
