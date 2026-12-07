#!/usr/bin/env python3
"""Source of the ReXGlue SDK Android enablement patch series.

Run from third_party/rexglue-sdk (a clean checkout of the pinned tag). Each patch_* function applies
one logical change with exact-anchor replacements, so an upstream edit that moves a line fails loudly
instead of skipping. regenerate.sh diffs the tree after each function and stores the result under
patches/rexglue-sdk/. See ARCHITECTURE.md for what each patch is for.
"""
import os
import pathlib
import sys

ROOT = pathlib.Path(
    os.environ.get("REXSDK_DIR")
    or (pathlib.Path(__file__).resolve().parents[2] / "third_party" / "rexglue-sdk")
)


def replace(path, old, new, count=1):
    p = ROOT / path
    text = p.read_text()
    if text.count(old) != count:
        sys.exit(f"anchor mismatch in {path}: expected {count} occurrence(s) of\n{old}")
    p.write_text(text.replace(old, new))
    print(f"patched {path}")


def write(path, content):
    p = ROOT / path
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(content)
    print(f"wrote {path}")


def patch_base_android_platform_shims():
    # rex/main_android.h: Xenia's header the SDK still includes under REX_PLATFORM_ANDROID.
    write(
        "include/rex/main_android.h",
        '''/**
 * @file        main_android.h
 * @brief       Android API level query for the runtime's dlopen'd libc/libandroid paths
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

namespace rex {

/**
 * Returns the API level of the Android device the process runs on, 0 off Android.
 */
int GetAndroidAPILevel();

}  // namespace rex
''',
    )

    # Definition next to the only user that dlopens libc for API 26+ symbols.
    replace(
        "src/base/threading_posix.cpp",
        "#if REX_PLATFORM_ANDROID\n#include <dlfcn.h>\n\n#include <rex/main_android.h>\n#endif\n",
        "#if REX_PLATFORM_ANDROID\n#include <dlfcn.h>\n#include <android/api-level.h>\n\n#include <rex/main_android.h>\n#endif\n",
    )
    replace(
        "src/base/threading_posix.cpp",
        "namespace rex::platform {\n\n#if REX_PLATFORM_ANDROID\nstatic void* g_android_libc;",
        "namespace rex {\n\n#if REX_PLATFORM_ANDROID\nint GetAndroidAPILevel() { return android_get_device_api_level(); }\n#endif\n\n}  // namespace rex\n\n"
        "namespace rex::platform {\n\n#if REX_PLATFORM_ANDROID\nstatic void* g_android_libc;",
    )

    # <linux/ashmem.h> is not in every NDK sysroot; the fallback path below API 26 needs three constants.
    replace(
        "src/base/memory_posix.cpp",
        "#include <sys/ioctl.h>\n\n#include <linux/ashmem.h>\n",
        "#include <sys/ioctl.h>\n\n// The kernel's <linux/ashmem.h> values, which not every NDK sysroot ships. Only the pre-API 26\n"
        "// fallback below uses them.\n"
        "#define ASHMEM_NAME_DEF \"ashmem\"\n"
        "#define ASHMEM_NAME_LEN 32\n"
        "#define ASHMEM_SET_NAME 0x41007701  // _IOW('A', 1, char[32])\n"
        "#define ASHMEM_SET_SIZE 0x40087703  // _IOW('A', 2, size_t)\n",
    )

    # Upstream's Android code in threading_posix.cpp was never compiled: bionic has no robust
    # mutexes (the condition base falls back to std::mutex as on macOS), the copy helper lives in
    # rex::string, and the current thread is g_current_thread.
    replace(
        "src/base/threading_posix.cpp",
        "#include <rex/assert.h>\n#include <rex/logging/log_category.h>\n",
        "#include <rex/assert.h>\n#include <rex/logging/log_category.h>\n#include <rex/string/text.h>\n",
    )
    replace(
        "src/base/threading_posix.cpp",
        "  PosixConditionBase() {\n#if REX_PLATFORM_LINUX\n    pthread_mutexattr_t attr;\n",
        "  PosixConditionBase() {\n"
        "#if REX_PLATFORM_LINUX && !REX_PLATFORM_ANDROID  // bionic has no robust mutexes\n"
        "    pthread_mutexattr_t attr;\n",
    )
    replace(
        "src/base/threading_posix.cpp",
        "  bool Lock() {\n#if REX_PLATFORM_LINUX\n"
        "    auto native_mutex = static_cast<pthread_mutex_t*>(mutex_.native_handle());\n",
        "  bool Lock() {\n"
        "#if REX_PLATFORM_LINUX && !REX_PLATFORM_ANDROID  // bionic has no robust mutexes\n"
        "    auto native_mutex = static_cast<pthread_mutex_t*>(mutex_.native_handle());\n",
    )
    replace(
        "src/base/threading_posix.cpp",
        "rex::copy_truncating(",
        "rex::string::CopyTruncating(",
        count=2,
    )
    replace(
        "src/base/threading_posix.cpp",
        "        std::lock_guard<std::mutex> lock(android_pre_api_26_name_mutex_);\n",
        "        std::lock_guard<std::mutex> name_lock(android_pre_api_26_name_mutex_);\n",
    )
    replace(
        "src/base/threading_posix.cpp",
        "  if (!g_android_pthread_getname_np && current_thread) {\n"
        "    current_thread->GetCondition().SetAndroidPreAPI26Name(name);\n",
        "  if (!g_android_pthread_getname_np && g_current_thread) {\n"
        "    g_current_thread->GetCondition().SetAndroidPreAPI26Name(name);\n",
    )

    # bionic has no renameat2 wrapper; the syscall is on every kernel Android 8 runs on.
    replace(
        "src/filesystem/host_file_posix.cpp",
        "#include <rex/string/text.h>\n\nnamespace rex::filesystem {\n",
        "#include <rex/string/text.h>\n\n"
        "#if defined(__ANDROID__)\n#include <sys/syscall.h>\n#ifndef RENAME_NOREPLACE\n"
        "#define RENAME_NOREPLACE (1 << 0)\n#endif\n#endif\n\n"
        "namespace rex::filesystem {\n",
    )
    replace(
        "src/filesystem/host_file_posix.cpp",
        "#if defined(__linux__)\n"
        "  if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {\n",
        "#if defined(__linux__)\n"
        "#if defined(__ANDROID__)\n"
        "  if (syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {\n"
        "#else\n"
        "  if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {\n"
        "#endif\n",
    )

    # memory_posix.cpp: BuildSHMName and these two parameters serve only the shm_open branches,
    # which Android does not take (it has ashmem / ASharedMemory instead).
    replace(
        "src/base/memory_posix.cpp",
        "static std::string BuildSHMName(const std::filesystem::path& path) {\n",
        "[[maybe_unused]] static std::string BuildSHMName(const std::filesystem::path& path) {\n",
    )
    replace(
        "src/base/memory_posix.cpp",
        "                                          PageAccess access, [[maybe_unused]] bool commit) {\n",
        "                                          [[maybe_unused]] PageAccess access,\n"
        "                                          [[maybe_unused]] bool commit) {\n",
    )
    replace(
        "src/base/memory_posix.cpp",
        "void CloseFileMappingHandle(FileMappingHandle handle, const std::filesystem::path& path) {\n",
        "void CloseFileMappingHandle(FileMappingHandle handle,\n"
        "                            [[maybe_unused]] const std::filesystem::path& path) {\n",
    )

    # memory_posix.cpp's Android branch calls rex::GetAndroidAPILevel(), declared in main_android.h.
    replace(
        "src/base/memory_posix.cpp",
        "#include <rex/logging/log_category.h>\n#include <rex/math.h>\n#include <rex/memory/virtual_memory.h>\n",
        "#if REX_PLATFORM_ANDROID\n#include <rex/main_android.h>\n#endif\n\n"
        "#include <rex/logging/log_category.h>\n#include <rex/math.h>\n#include <rex/memory/virtual_memory.h>\n",
    )

    # bionic has no execinfo.h before API 33.
    replace(
        "src/base/crash_posix.cpp",
        "#include <execinfo.h>\n#include <pthread.h>\n",
        "#if REX_PLATFORM_ANDROID\n#include <unwind.h>\n#else\n#include <execinfo.h>\n#endif\n#include <pthread.h>\n",
    )
    replace(
        "src/base/crash_posix.cpp",
        "void LogBacktrace() {\n  void* frames[kBacktraceFrames] = {};\n  const int count = backtrace(frames, kBacktraceFrames);\n",
        "#if REX_PLATFORM_ANDROID\n// bionic has no execinfo.h before API 33. libunwind's _Unwind_Backtrace is on every level.\n"
        "struct UnwindCapture {\n  void** frames;\n  int capacity;\n  int count = 0;\n};\n\n"
        "_Unwind_Reason_Code UnwindFrame(struct _Unwind_Context* context, void* user) {\n"
        "  auto* capture = static_cast<UnwindCapture*>(user);\n"
        "  if (capture->count >= capture->capacity) {\n    return _URC_END_OF_STACK;\n  }\n"
        "  capture->frames[capture->count++] =\n"
        "      reinterpret_cast<void*>(_Unwind_GetIP(context));\n"
        "  return _URC_NO_REASON;\n}\n\n"
        "int CaptureBacktrace(void** frames, int capacity) {\n  UnwindCapture capture{frames, capacity};\n"
        "  _Unwind_Backtrace(UnwindFrame, &capture);\n  return capture.count;\n}\n#else\n"
        "int CaptureBacktrace(void** frames, int capacity) { return backtrace(frames, capacity); }\n#endif\n\n"
        "void LogBacktrace() {\n  void* frames[kBacktraceFrames] = {};\n  const int count = CaptureBacktrace(frames, kBacktraceFrames);\n",
    )
    replace(
        "src/base/crash_posix.cpp",
        "[[nodiscard]] Result<void> InstallPlatform() {\n  void* primed = nullptr;\n  backtrace(&primed, 1);\n",
        "[[nodiscard]] Result<void> InstallPlatform() {\n  void* primed = nullptr;\n  CaptureBacktrace(&primed, 1);\n",
    )

    # bionic has no iconv. The Linux path already returns the source when no converter opens, which is
    # what the Android build does for every call: the debug text of Japanese titles stays in CP932.
    replace(
        "src/base/utf8_posix.cpp",
        "#include <iconv.h>\n",
        "#if REX_PLATFORM_ANDROID\n// bionic ships no iconv. See the note in Convert.\n#else\n#include <iconv.h>\n#endif\n",
    )
    replace(
        "src/base/utf8_posix.cpp",
        "bool IsInvalidConverter(iconv_t converter) {\n"
        "  return reinterpret_cast<std::uintptr_t>(converter) == ~std::uintptr_t{0};\n"
        "}\n",
        "#if !REX_PLATFORM_ANDROID\n"
        "bool IsInvalidConverter(iconv_t converter) {\n"
        "  return reinterpret_cast<std::uintptr_t>(converter) == ~std::uintptr_t{0};\n"
        "}\n"
        "#endif\n",
    )
    replace(
        "src/base/utf8_posix.cpp",
        "size_t UTF8SequenceLength(u8 lead, size_t available) {",
        "[[maybe_unused]] size_t UTF8SequenceLength(u8 lead, size_t available) {",
    )
    replace(
        "src/base/utf8_posix.cpp",
        "  const iconv_t converter = iconv_open(to, from);\n",
        "#if REX_PLATFORM_ANDROID\n  // Without iconv the text passes through unchanged, as it does below when iconv_open fails.\n"
        "  static_cast<void>(to);\n  static_cast<void>(from);\n  static_cast<void>(utf8_source);\n"
        "  return std::string(source);\n#else\n  const iconv_t converter = iconv_open(to, from);\n",
    )
    replace(
        "src/base/utf8_posix.cpp",
        "  iconv_close(converter);\n  return result;\n}\n",
        "  iconv_close(converter);\n  return result;\n#endif\n}\n",
    )

    # bionic: pthread and dl live in libc, there is no librt, and there is no Iconv package.
    replace(
        "src/base/CMakeLists.txt",
        "elseif (UNIX)\n  target_link_libraries(rexbase PRIVATE pthread rt dl)\nendif ()\n",
        "elseif (ANDROID)\n  target_link_libraries(rexbase PRIVATE log)\nelseif (UNIX)\n  target_link_libraries(rexbase PRIVATE pthread rt dl)\nendif ()\n",
    )
    replace(
        "src/base/CMakeLists.txt",
        "  target_link_libraries(rexbase PRIVATE winmm ws2_32)\nelse ()\n  find_package(Iconv REQUIRED)\n  target_link_libraries(rexbase PUBLIC Iconv::Iconv)\nendif ()\n",
        "  target_link_libraries(rexbase PRIVATE winmm ws2_32)\nelseif (NOT ANDROID)\n  find_package(Iconv REQUIRED)\n  target_link_libraries(rexbase PUBLIC Iconv::Iconv)\nendif ()\n",
    )


def patch_cmake_android_platform():
    # Platform detection: Android is a CMAKE_SYSTEM_NAME of its own, so it never reached a branch.
    replace(
        "CMakeLists.txt",
        "elseif (UNIX AND NOT APPLE)\n  if (REX_TARGET_PROCESSOR MATCHES \"AMD64|x86_64\")\n    set(REX_PLATFORM \"linux-amd64\")",
        "elseif (ANDROID)\n  if (REX_TARGET_PROCESSOR MATCHES \"aarch64|ARM64|arm64\")\n    set(REX_PLATFORM \"android-arm64\")\n  else ()\n"
        "    message(FATAL_ERROR \"Unsupported Android architecture: ${REX_TARGET_PROCESSOR}\")\n  endif ()\n"
        "elseif (UNIX AND NOT APPLE)\n  if (REX_TARGET_PROCESSOR MATCHES \"AMD64|x86_64\")\n    set(REX_PLATFORM \"linux-amd64\")",
    )
    # Android 15+ devices may have 16 KiB pages: every ELF segment aligned for them, with a build id.
    replace(
        "CMakeLists.txt",
        "if (NOT WIN32)\n  # Position-independent code for all targets\n  set(CMAKE_POSITION_INDEPENDENT_CODE ON)\nendif ()\n",
        "if (NOT WIN32)\n  # Position-independent code for all targets\n  set(CMAKE_POSITION_INDEPENDENT_CODE ON)\nendif ()\n\n"
        "if (ANDROID)\n  add_link_options(-Wl,-z,max-page-size=16384 -Wl,--build-id=sha1)\nendif ()\n",
    )
    # The 0xE0000000 view offset: a cross build defaults to OFF; the option lets a 16 KiB page device build
    # turn it on.
    replace(
        "cmake/rexglue_physical_offset.cmake",
        'elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _rex_offset_arm64)\n  set(_rex_offset_default OFF)\n',
        'elseif ((CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID) AND _rex_offset_arm64)\n  set(_rex_offset_default OFF)\n',
    )
    # Android surfaces come from ANativeWindow through VK_KHR_android_surface; no X11 or Wayland there.
    replace(
        "src/gpu/CMakeLists.txt",
        "if (NOT WIN32 AND NOT APPLE)\n  find_package(PkgConfig REQUIRED)\n",
        "if (NOT WIN32 AND NOT APPLE AND NOT ANDROID)\n  find_package(PkgConfig REQUIRED)\n",
    )


def patch_android_surface_and_sdl_touch():
    replace(
        "include/rex/platform/native_window.h",
        "    kX11,     /**< window is an X11 Window id stored as an integer and display a Display pointer. */\n  };",
        "    kX11,     /**< window is an X11 Window id stored as an integer and display a Display pointer. */\n"
        "    kAndroid, /**< window is an ANativeWindow pointer, presented through VK_KHR_android_surface. */\n  };",
    )
    replace(
        "src/gpu/xenos/host/surface.h",
        "    kTypeIndexCAMetalLayer, /**< Presented via MoltenVK with VK_EXT_metal_surface. */\n  };",
        "    kTypeIndexCAMetalLayer, /**< Presented via MoltenVK with VK_EXT_metal_surface. */\n"
        "    kTypeIndexAndroidSurface, /**< An ANativeWindow through VK_KHR_android_surface. */\n  };",
    )
    replace(
        "src/gpu/xenos/host/surface.h",
        "    kTypeFlagCAMetalLayer = static_cast<TypeFlags>(1) << kTypeIndexCAMetalLayer,\n  };",
        "    kTypeFlagCAMetalLayer = static_cast<TypeFlags>(1) << kTypeIndexCAMetalLayer,\n"
        "    kTypeFlagAndroidSurface = static_cast<TypeFlags>(1) << kTypeIndexAndroidSurface,\n  };",
    )
    replace(
        "src/gpu/xenos/host/surface.h",
        "  void* GetHWND() const { return window_.window; }\n",
        "  void* GetHWND() const { return window_.window; }\n\n"
        "  /** The ANativeWindow pointer on Android. */\n  void* GetAndroidWindow() const { return window_.window; }\n",
    )
    replace(
        "src/gpu/xenos/host/surface.cpp",
        "    case NativeWindow::Type::kCocoa:\n      return kTypeIndexCAMetalLayer;\n",
        "    case NativeWindow::Type::kCocoa:\n      return kTypeIndexCAMetalLayer;\n"
        "    case NativeWindow::Type::kAndroid:\n      return kTypeIndexAndroidSurface;\n",
    )
    replace(
        "src/gpu/xenos/host/vulkan/vulkan_presenter.cpp",
        "#if REX_PLATFORM_GNU_LINUX\n#include <X11/Xlib-xcb.h>\n#endif\n",
        "#if REX_PLATFORM_GNU_LINUX\n#include <X11/Xlib-xcb.h>\n#endif\n"
        "#if REX_PLATFORM_ANDROID\n#include <android/native_window.h>\n#endif\n",
    )
    replace(
        "src/gpu/xenos/host/vulkan/vulkan_presenter.cpp",
        "#if REX_PLATFORM_WIN32\n  if (instance_extensions.ext_KHR_win32_surface) {\n    type_flags |= gpu::Surface::kTypeFlagWin32HWND;\n  }\n#endif\n",
        "#if REX_PLATFORM_ANDROID\n  if (instance_extensions.ext_KHR_android_surface) {\n    type_flags |= gpu::Surface::kTypeFlagAndroidSurface;\n  }\n#endif\n"
        "#if REX_PLATFORM_WIN32\n  if (instance_extensions.ext_KHR_win32_surface) {\n    type_flags |= gpu::Surface::kTypeFlagWin32HWND;\n  }\n#endif\n",
    )
    replace(
        "src/gpu/xenos/host/vulkan/vulkan_presenter.cpp",
        "#if REX_PLATFORM_WIN32\n      case gpu::Surface::kTypeIndexWin32HWND: {",
        "#if REX_PLATFORM_ANDROID\n      case gpu::Surface::kTypeIndexAndroidSurface: {\n"
        "        auto& android_surface = static_cast<const gpu::NativeSurface&>(new_surface);\n"
        "        VkAndroidSurfaceCreateInfoKHR surface_create_info;\n"
        "        surface_create_info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;\n"
        "        surface_create_info.pNext = nullptr;\n        surface_create_info.flags = 0;\n"
        "        surface_create_info.window =\n"
        "            static_cast<ANativeWindow*>(android_surface.GetAndroidWindow());\n"
        "        if (!surface_create_info.window) {\n"
        "          REXUI_WARN(\"VulkanPresenter: Android native window is unavailable\");\n"
        "          return SurfacePaintConnectResult::kFailureSurfaceUnusable;\n"
        "        }\n"
        "        vulkan_surface_create_result = ifn.vkCreateAndroidSurfaceKHR(\n"
        "            instance, &surface_create_info, nullptr, &paint_context_.vulkan_surface);\n      } break;\n#endif\n"
        "#if REX_PLATFORM_WIN32\n      case gpu::Surface::kTypeIndexWin32HWND: {",
    )
    # The SDL3 UI driver: the Android native window, and finger events as TouchEvents for the listeners.
    replace(
        "src/ui/sdl3/sdl3_ui_driver.cpp",
        '  SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");\n',
        '  SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");\n'
        "#if REX_PLATFORM_ANDROID\n"
        '  SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");\n'
        "#endif\n",
    )
    replace(
        "src/ui/sdl3/sdl3_ui_driver.cpp",
        "  NativeWindow result;\n  result.sdl = s.window;\n  const SDL_PropertiesID props = SDL_GetWindowProperties(s.window);\n",
        "  NativeWindow result;\n  result.sdl = s.window;\n  const SDL_PropertiesID props = SDL_GetWindowProperties(s.window);\n"
        "  if (void* native_window =\n          SDL_GetPointerProperty(props, SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr)) {\n"
        "    result.type = NativeWindow::Type::kAndroid;\n    result.window = native_window;\n    return result;\n  }\n",
    )
    replace(
        "src/ui/sdl3/sdl3_ui_driver.cpp",
        "  void Process(const SDL_Event& event) {\n    if (event.type == wakeup_event) {\n      return;\n    }\n",
        "  void HandleTouch(const SDL_Event& event) const {\n"
        "    TouchEvent::Action action = TouchEvent::Action::kMove;\n"
        "    switch (event.type) {\n      case SDL_EVENT_FINGER_DOWN:\n        action = TouchEvent::Action::kDown;\n        break;\n"
        "      case SDL_EVENT_FINGER_UP:\n        action = TouchEvent::Action::kUp;\n        break;\n"
        "      case SDL_EVENT_FINGER_CANCELED:\n        action = TouchEvent::Action::kCancel;\n        break;\n"
        "      default:\n        break;\n    }\n"
        "    int width = 0;\n    int height = 0;\n    if (window) {\n"
        "      SDL_GetWindowSizeInPixels(window, &width, &height);\n"
        "      if (width <= 0 || height <= 0) {\n"
        "        SDL_GetWindowSize(window, &width, &height);\n"
        "        const f32 density = GetPixelDensity();\n"
        "        width = static_cast<int>(std::trunc(static_cast<f32>(width) * density));\n"
        "        height = static_cast<int>(std::trunc(static_cast<f32>(height) * density));\n"
        "      }\n"
        "    }\n"
        "    TouchEvent e(UIEvent::Type::kTouch, static_cast<u32>(event.tfinger.fingerID), action,\n"
        "                 std::trunc(event.tfinger.x * static_cast<f32>(width)),\n"
        "                 std::trunc(event.tfinger.y * static_cast<f32>(height)));\n"
        "    Deliver(e);\n  }\n\n"
        "  void Process(const SDL_Event& event) {\n    if (event.type == wakeup_event) {\n      return;\n    }\n",
    )
    replace(
        "src/ui/sdl3/sdl3_ui_driver.cpp",
        "      case SDL_EVENT_DROP_FILE:\n        if (event.drop.windowID == window_id) {\n",
        "      case SDL_EVENT_FINGER_DOWN:\n      case SDL_EVENT_FINGER_MOTION:\n      case SDL_EVENT_FINGER_UP:\n      case SDL_EVENT_FINGER_CANCELED:\n"
        "        if (event.tfinger.windowID == window_id) {\n          HandleTouch(event);\n        }\n        break;\n"
        "      case SDL_EVENT_DROP_FILE:\n        if (event.drop.windowID == window_id) {\n",
    )


def patch_ppc_unresolved_function_handler():
    replace(
        "include/rex/ppc/kernel_hook.h",
        "REX_PPC_API void SetKernelHooks(const KernelHooks* hooks);\n",
        "REX_PPC_API void SetKernelHooks(const KernelHooks* hooks);\n\n"
        "/**\n * A project's handler for an indirect call to a guest address that no recompiled function covers,\n"
        " * such as a leaf function that the function table of the image omits. It returns the host function\n"
        " * to run, or null when it has none.\n */\n"
        "using UnresolvedFunctionHandler = PPCFunc* (*)(u32 guest_address);\n\n"
        "/**\n * Sets the handler that ResolveFunction asks after the kernel hooks and before it returns the\n"
        " * trap function.\n *\n * @param handler The handler, null for none.\n */\n"
        "REX_PPC_API void SetUnresolvedFunctionHandler(UnresolvedFunctionHandler handler);\n",
    )
    replace(
        "src/ppc/kernel_hook.cpp",
        "std::atomic<const KernelHooks*> g_hooks{nullptr};\n",
        "std::atomic<const KernelHooks*> g_hooks{nullptr};\nstd::atomic<UnresolvedFunctionHandler> g_unresolved{nullptr};\n",
    )
    replace(
        "src/ppc/kernel_hook.cpp",
        "BoundThread GetBoundThread() {",
        "void SetUnresolvedFunctionHandler(UnresolvedFunctionHandler handler) {\n"
        "  g_unresolved.store(handler, std::memory_order_release);\n}\n\nBoundThread GetBoundThread() {",
    )
    replace(
        "src/ppc/kernel_hook.cpp",
        "    if (PPCFunc* func = hooks->resolve_function(guest_address)) {\n      return func;\n    }\n  }\n  return &InvalidFunctionTrap;\n",
        "    if (PPCFunc* func = hooks->resolve_function(guest_address)) {\n      return func;\n    }\n  }\n"
        "  if (UnresolvedFunctionHandler handler = g_unresolved.load(std::memory_order_acquire)) {\n"
        "    if (PPCFunc* func = handler(guest_address)) {\n      return func;\n    }\n  }\n  return &InvalidFunctionTrap;\n",
    )


def patch_android_module_dlopen():
    # An APK may keep its libraries inside the archive (extractNativeLibs=false). /proc/self/exe then
    # names "base.apk!/lib/arm64-v8a/libmain.so", which no plain path can join a sibling to. The
    # linker does find a bare soname in the application's library folder, so ask it by name.
    replace(
        "src/base/library_name.cpp",
        "  const std::filesystem::path found = rex::detail::FindLibraryFile(file_name, folders);\n"
        "  return Load(found.empty() ? folders.front() / file_name : found, mode);\n",
        "  const std::filesystem::path found = rex::detail::FindLibraryFile(file_name, folders);\n"
        "#if REX_PLATFORM_ANDROID\n"
        "  if (found.empty()) {\n"
        "    return Load(file_name, mode);\n"
        "  }\n"
        "#endif\n"
        "  return Load(found.empty() ? folders.front() / file_name : found, mode);\n",
    )


def patch_cross_compile_host_tool():
    # A cross build (the NDK) cannot run the rexglue codegen tool it builds for the target. Let the
    # project name a host executable with REXGLUE_HOST_TOOL instead of the in-tree target, and
    # keep the target-built tool out of the default target: nothing can run it.
    replace(
        "CMakeLists.txt",
        "add_subdirectory(src/codegen)\nadd_subdirectory(src/rexglue)\n",
        "add_subdirectory(src/codegen)\n"
        "if (CMAKE_CROSSCOMPILING)\n"
        "  add_subdirectory(src/rexglue EXCLUDE_FROM_ALL)\n"
        "else ()\n"
        "  add_subdirectory(src/rexglue)\n"
        "endif ()\n",
    )
    replace(
        "cmake/rexglue_project.cmake",
        "  rexglue_add_codegen(\n    ${name}_codegen\n    MANIFEST \"${CMAKE_CURRENT_SOURCE_DIR}/${name}_manifest.toml\"\n"
        "    OUTPUT_DIR \"${CMAKE_CURRENT_SOURCE_DIR}/${_rexglue_project_OUTPUT_DIR}\"\n"
        "    WORKING_DIRECTORY \"${CMAKE_CURRENT_SOURCE_DIR}\"\n"
        "    TOOL $<TARGET_FILE:rex::rexglue> ${_rexglue_codegen_max_file_size}\n",
        "  if (CMAKE_CROSSCOMPILING)\n"
        "    if (NOT REXGLUE_HOST_TOOL)\n"
        "      # A project that builds without the codegen step (no title yet) never runs the tool.\n"
        "      message(WARNING \"A cross build cannot run the rexglue tool it builds for the target. Set \"\n"
        "                      \"REXGLUE_HOST_TOOL to a host rexglue executable before building a target \"\n"
        "                      \"that depends on codegen.\")\n"
        "    endif ()\n"
        "    set(_rexglue_codegen_tool \"${REXGLUE_HOST_TOOL}\")\n"
        "  else ()\n"
        "    set(_rexglue_codegen_tool \"$<TARGET_FILE:rex::rexglue>\")\n"
        "  endif ()\n"
        "  rexglue_add_codegen(\n    ${name}_codegen\n    MANIFEST \"${CMAKE_CURRENT_SOURCE_DIR}/${name}_manifest.toml\"\n"
        "    OUTPUT_DIR \"${CMAKE_CURRENT_SOURCE_DIR}/${_rexglue_project_OUTPUT_DIR}\"\n"
        "    WORKING_DIRECTORY \"${CMAKE_CURRENT_SOURCE_DIR}\"\n"
        "    TOOL ${_rexglue_codegen_tool} ${_rexglue_codegen_max_file_size}\n",
    )


def patch_android_aarch64_fibers():
    # bionic has no getcontext, setcontext, makecontext or swapcontext, and the SDK's fiber code
    # (guest Xbox 360 fibers) is written against them. The arm64 switch works on the kernel's
    # ucontext_t, which is what a signal frame holds on every arm64 Linux-like system, so
    # fiber_posix.cpp stays as it is: it maps the four POSIX names onto these for Android only,
    # and tests/fiber_ucontext_test.cpp runs the same switch on a Linux arm64 host.
    write(
        "src/base/fiber_ucontext_aarch64.h",
        """/** \\file fiber_ucontext_aarch64.h
 * @brief getcontext, setcontext, makecontext and swapcontext for arm64 Linux-like systems, for
 *        bionic, which lacks them.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/platform.h>

#if REX_PLATFORM_LINUX && defined(__aarch64__)

#include <ucontext.h>

namespace rex::platform::fiber_ucontext {

/** Records the caller in the context, as getcontext; returns 0. */
int GetContext(ucontext_t* ucp);

/** Switches to the context, saving the calling context first, as swapcontext; returns 0 once
 * the calling context is resumed. */
int SwapContext(ucontext_t* save, const ucontext_t* load);

/** Prepares the context to run func(argc, ...) on uc_stack, continuing in uc_link when it
 * returns, as makecontext. */
void MakeContext(ucontext_t* ucp, void (*func)(), int argc, ...);

}  // namespace rex::platform::fiber_ucontext

#endif
""",
    )

    write(
        "src/base/fiber_ucontext_aarch64.cpp",
        """// getcontext, setcontext, makecontext and swapcontext for arm64 Linux-like systems, written for
// bionic, which has none of them. The context is the kernel's ucontext_t: the registers live in uc_mcontext, a struct
// sigcontext, and the switch itself is rex_fiber_switch in fiber_ucontext_aarch64.S. The fiber
// code (fiber_posix.cpp) reaches these through the POSIX names.

#include "base/fiber_ucontext_aarch64.h"

#if REX_PLATFORM_LINUX && defined(__aarch64__)

#include <asm/sigcontext.h>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <signal.h>
#include <ucontext.h>

namespace rex::platform::fiber_ucontext {

namespace {

using Reg = __u64;

// The assembly addresses the registers from &regs[0]. These hold as long as the kernel's struct
// sigcontext keeps its order: x0..x30, sp, pc, pstate, then the FP/SIMD area.
static_assert(offsetof(struct sigcontext, sp) - offsetof(struct sigcontext, regs) ==
              31 * sizeof(Reg));
static_assert(offsetof(struct sigcontext, pc) - offsetof(struct sigcontext, regs) ==
              32 * sizeof(Reg));
static_assert(offsetof(struct sigcontext, __reserved) - offsetof(struct sigcontext, regs) ==
              35 * sizeof(Reg));
static_assert(sizeof(struct fpsimd_context) == 528);

// Records the caller in *save unless it is null, then resumes *load unless it is null, returning
// 0 where it lands.
extern "C" Reg rex_fiber_switch(Reg* save, const Reg* load);

// The entry of a context made by MakeContext: calls the function in x20, then continues in the
// context in x19 (uc_link) or exits.
extern "C" void rex_fiber_start_context();

Reg* Registers(ucontext_t* ucp) { return ucp->uc_mcontext.regs; }
const Reg* Registers(const ucontext_t* ucp) { return ucp->uc_mcontext.regs; }

[[noreturn]] void SetContext(const ucontext_t* ucp) {
  sigprocmask(SIG_SETMASK, &ucp->uc_sigmask, nullptr);
  rex_fiber_switch(nullptr, Registers(ucp));
  std::abort();  // not reached: the switch lands in the resumed context
}

}  // namespace

int GetContext(ucontext_t* ucp) {
  rex_fiber_switch(Registers(ucp), nullptr);
  return 0;
}

int SwapContext(ucontext_t* save, const ucontext_t* load) {
  sigprocmask(SIG_SETMASK, &load->uc_sigmask, &save->uc_sigmask);
  rex_fiber_switch(Registers(save), Registers(load));
  return 0;
}

void MakeContext(ucontext_t* ucp, void (*func)(), int argc, ...) {
  // As glibc's makecontext: x19 holds uc_link and x20 the function, the entry stub calls it on
  // the stack given, with the first eight arguments in x0..x7 and the rest at the top of the
  // stack, which stays 16 byte aligned.
  Reg* sp = reinterpret_cast<Reg*>(reinterpret_cast<uintptr_t>(ucp->uc_stack.ss_sp) +
                                   ucp->uc_stack.ss_size);
  sp -= argc < 8 ? 0 : argc - 8;
  sp = reinterpret_cast<Reg*>(reinterpret_cast<uintptr_t>(sp) & ~uintptr_t{15});
  Reg* const regs = Registers(ucp);
  regs[19] = reinterpret_cast<Reg>(ucp->uc_link);
  regs[20] = reinterpret_cast<Reg>(func);
  regs[29] = 0;
  regs[30] = 0;
  ucp->uc_mcontext.sp = reinterpret_cast<Reg>(sp);
  ucp->uc_mcontext.pc = reinterpret_cast<Reg>(&rex_fiber_start_context);
  va_list args;
  va_start(args, argc);
  for (int i = 0; i < argc; ++i) {
    const Reg value = va_arg(args, Reg);
    if (i < 8) {
      regs[i] = value;
    } else {
      sp[i - 8] = value;
    }
  }
  va_end(args);
}

}  // namespace rex::platform::fiber_ucontext

extern "C" [[noreturn]] void rex_fiber_set_context(const ucontext_t* ucp) {
  rex::platform::fiber_ucontext::SetContext(ucp);
}

#endif
""",
    )

    write(
        "src/base/fiber_ucontext_aarch64.S",
        """// Fiber context switch for Android arm64. bionic has no getcontext or swapcontext, so the SDK's
// fiber code (fiber_posix.cpp) uses these on the kernel's ucontext_t: the register block is
// uc_mcontext, a struct sigcontext, and the FP/SIMD state goes into its reserved area as the
// struct fpsimd_context record a signal frame carries. Offsets are relative to &regs[0], and
// fiber_ucontext_aarch64.cpp asserts them against the headers.
//
//   rex_fiber_switch(save, load)
//     save  &regs[0] of the context the caller is recorded in, or null
//     load  &regs[0] of the context to resume, or null
//   Records the callee-saved state of the caller in *save (if any) and resumes *load (if any);
//   without a load it returns 0 to its caller. The caller's x1..x17 are not kept, a switch
//   being a call, but its x0 is recorded as 0, which is what a resumed context returns, and
//   x0..x7 of the loaded context are restored, MakeContext putting a new context's arguments
//   there.

#define REG(n) (8 * (n))
#define SP (8 * 31)
#define PC (8 * 32)
#define FPSIMD (8 * 35)
#define FPSIMD_V8 (16 + 8 * 16)
#define FPSIMD_MAGIC 0x46508001
#define FPSIMD_SIZE 528

	.text
	.align 2

	.globl rex_fiber_switch
	.type rex_fiber_switch, %function
rex_fiber_switch:
	cbz	x0, .Lresume
	str	xzr, [x0, #REG(0)]
	stp	x19, x20, [x0, #REG(19)]
	stp	x21, x22, [x0, #REG(21)]
	stp	x23, x24, [x0, #REG(23)]
	stp	x25, x26, [x0, #REG(25)]
	stp	x27, x28, [x0, #REG(27)]
	stp	x29, x30, [x0, #REG(29)]
	mov	x9, sp
	str	x9, [x0, #SP]
	str	x30, [x0, #PC]
	add	x9, x0, #FPSIMD
	movz	w10, #0x8001
	movk	w10, #0x4650, lsl #16  // FPSIMD_MAGIC
	mov	w11, #FPSIMD_SIZE
	stp	w10, w11, [x9]
	mrs	x10, fpsr
	mrs	x11, fpcr
	stp	w10, w11, [x9, #8]
	stp	q8, q9, [x9, #FPSIMD_V8]
	stp	q10, q11, [x9, #(FPSIMD_V8 + 32)]
	stp	q12, q13, [x9, #(FPSIMD_V8 + 64)]
	stp	q14, q15, [x9, #(FPSIMD_V8 + 96)]
.Lresume:
	cbz	x1, .Lreturn
	mov	x10, x1
	add	x16, x1, #FPSIMD
	ldp	q8, q9, [x16, #FPSIMD_V8]
	ldp	q10, q11, [x16, #(FPSIMD_V8 + 32)]
	ldp	q12, q13, [x16, #(FPSIMD_V8 + 64)]
	ldp	q14, q15, [x16, #(FPSIMD_V8 + 96)]
	ldp	w9, w11, [x16, #8]
	msr	fpsr, x9
	msr	fpcr, x11
	ldp	x0, x1, [x10, #REG(0)]
	ldp	x2, x3, [x10, #REG(2)]
	ldp	x4, x5, [x10, #REG(4)]
	ldp	x6, x7, [x10, #REG(6)]
	ldp	x19, x20, [x10, #REG(19)]
	ldp	x21, x22, [x10, #REG(21)]
	ldp	x23, x24, [x10, #REG(23)]
	ldp	x25, x26, [x10, #REG(25)]
	ldp	x27, x28, [x10, #REG(27)]
	ldp	x29, x30, [x10, #REG(29)]
	ldr	x9, [x10, #SP]
	mov	sp, x9
	ldr	x16, [x10, #PC]
	br	x16
.Lreturn:
	mov	x0, #0
	ret
	.size	rex_fiber_switch, . - rex_fiber_switch

// The entry of a context made by MakeContext: calls the function in x20 on the stack it was
// given, then continues in uc_link (x19) or exits, as glibc's __start_context does.
	.globl	rex_fiber_start_context
	.type	rex_fiber_start_context, %function
rex_fiber_start_context:
	blr	x20
	mov	x0, x19
	cbz	x0, .Lexit
	bl	rex_fiber_set_context
.Lexit:
	mov	x0, #0
	bl	exit
	.size	rex_fiber_start_context, . - rex_fiber_start_context

	.section .note.GNU-stack,"",%progbits
""",
    )

    replace(
        "src/base/fiber_posix.cpp",
        "#include <rex/platform.h>\n#if REX_PLATFORM_LINUX || REX_PLATFORM_MAC\n",
        "#include <rex/platform.h>\n#if REX_PLATFORM_LINUX || REX_PLATFORM_MAC\n\n"
        "#if REX_PLATFORM_ANDROID\n"
        "// bionic has no ucontext functions; fiber_ucontext_aarch64 provides them for arm64.\n"
        "#include \"base/fiber_ucontext_aarch64.h\"\n"
        "#define getcontext(ucp) ::rex::platform::fiber_ucontext::GetContext(ucp)\n"
        "#define makecontext ::rex::platform::fiber_ucontext::MakeContext\n"
        "#define swapcontext(save, load) ::rex::platform::fiber_ucontext::SwapContext(save, load)\n"
        "#endif\n",
    )

    # The assembler builds the .S (CMake drops assembly sources unless the language is enabled).
    replace(
        "CMakeLists.txt",
        "add_compile_options(\n  -Wall -Wextra -Wshadow -Wshadow-field -Wshadow-field-in-constructor-modified -Werror\n"
        ")\n\nadd_subdirectory(src/base)\n",
        "add_compile_options(\n  -Wall -Wextra -Wshadow -Wshadow-field -Wshadow-field-in-constructor-modified -Werror\n"
        ")\n\n"
        "if (ANDROID)\n"
        "  # The arm64 fiber context switch (src/base/fiber_ucontext_aarch64.S) is assembly.\n"
        "  enable_language(ASM)\n"
        "endif ()\n\n"
        "add_subdirectory(src/base)\n",
    )

    replace(
        "src/base/CMakeLists.txt",
        "  set_source_files_properties(\n"
        "    exception_handler_posix.cpp fiber_posix.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON\n"
        "  )\n"
        "endif ()\n",
        "  set_source_files_properties(\n"
        "    exception_handler_posix.cpp fiber_posix.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON\n"
        "  )\n"
        "endif ()\n\n"
        "if (ANDROID)\n"
        "  if (NOT CMAKE_SYSTEM_PROCESSOR MATCHES \"aarch64|ARM64|arm64\")\n"
        "    message(FATAL_ERROR \"The Android fiber switch is written for arm64, not \"\n"
        "                            \"${CMAKE_SYSTEM_PROCESSOR}\")\n"
        "  endif ()\n"
        "  # bionic has no ucontext functions; these provide them for the fiber code above.\n"
        "  target_sources(rexbase PRIVATE fiber_ucontext_aarch64.cpp fiber_ucontext_aarch64.S)\n"
        "endif ()\n",
    )


def patch_android_plain_blocks():
    # Android: the host allocator hands out plain malloc blocks.
    #
    # Every rex library carries a private copy of the allocator's new/delete forwarders (the link audit wants them
    # hidden), so each one prepends the 16-byte Header to the blocks it hands out and strips it on release. The
    # other DSOs of an Android process do not: libc++_shared.so, whose out-of-line std::string members run for
    # every extern-template string operation, allocate through its own operator new, which is plain malloc. A block
    # made by one side and released by the other reads a foreign header and frees ptr - <garbage>. Nothing reads
    # the header back except DeleteBlock (and HostSize, which has no callers), so on Android both sides are made
    # the same: no Header, AllocBlock is malloc (or posix_memalign above 16 bytes), DeleteBlock is free(ptr).
    replace(
        "src/base/host_alloc.cpp",
        "#ifdef NDEBUG\nconstexpr bool kChecks = false;\n#else\nconstexpr bool kChecks = true;\n#endif\n",
        "#ifdef NDEBUG\nconstexpr bool kChecks = false;\n#else\nconstexpr bool kChecks = true;\n#endif\n"
        "\n"
        "// Android: blocks are plain malloc blocks, with no Header in front of the user pointer. See the\n"
        "// comment on AllocBlock.\n"
        "#if REX_PLATFORM_ANDROID\nconstexpr bool kPlainBlocks = true;\n#else\nconstexpr bool kPlainBlocks = false;\n#endif\n",
    )
    replace(
        "src/base/host_alloc.cpp",
        "  const size_t offset = effective;\n  void* base = BackendAlloc(offset + size, effective);\n",
        "  if constexpr (kPlainBlocks) {\n"
        "    // Every DSO in an Android process that hands out memory does so as a plain malloc block. The rex\n"
        "    // libraries are not the only ones touching std::string storage: libc++_shared.so's extern-template\n"
        "    // members allocate through its own operator new, so a Header here would be read as a foreign\n"
        "    // header there (or theirs here) and the freed address would be derived from garbage. Blocks are\n"
        "    // therefore plain, and DeleteBlock is free(ptr). The allocation is still counted; the free is\n"
        "    // counted with the size a sized deallocation reports, 0 otherwise.\n"
        "    void* user = BackendAlloc(size, effective);\n"
        "    if (!user) {\n"
        "      return nullptr;\n"
        "    }\n"
        "    CountAlloc(t_thread.tag, size);\n"
        "    return user;\n"
        "  }\n"
        "  const size_t offset = effective;\n  void* base = BackendAlloc(offset + size, effective);\n",
    )
    replace(
        "src/base/host_alloc.cpp",
        "  Header* header = HeaderOf(ptr);\n  if constexpr (kChecks) {\n",
        "  if constexpr (kPlainBlocks) {\n"
        "    // Nothing precedes ptr: no header to read, no validation to do, no address to derive.\n"
        "    CountFree(t_thread.tag, size);\n"
        "    std::free(ptr);\n"
        "    return;\n"
        "  }\n"
        "  Header* header = HeaderOf(ptr);\n  if constexpr (kChecks) {\n",
    )
    replace(
        "src/base/host_alloc.cpp",
        "size_t HostSize(const void* ptr) noexcept {\n"
        "  const Header* header = reinterpret_cast<const Header*>(static_cast<const u8*>(ptr) - kHeaderSize);\n"
        "  return static_cast<size_t>(header->packed & kSizeMask);\n"
        "}\n",
        "size_t HostSize(const void* ptr) noexcept {\n"
        "#if REX_PLATFORM_ANDROID\n"
        "  // Plain blocks keep no record of the requested size; report what malloc will.\n"
        "  return ptr ? malloc_usable_size(const_cast<void*>(ptr)) : 0;\n"
        "#else\n"
        "  const Header* header = reinterpret_cast<const Header*>(static_cast<const u8*>(ptr) - kHeaderSize);\n"
        "  return static_cast<size_t>(header->packed & kSizeMask);\n"
        "#endif\n"
        "}\n",
    )
    replace(
        "src/base/host_alloc.cpp",
        "#if REX_PLATFORM_WIN32\n#include <malloc.h>\n#endif\n",
        "#if REX_PLATFORM_WIN32\n#include <malloc.h>\n#endif\n"
        "#if REX_PLATFORM_ANDROID\n#include <malloc.h>  // malloc_usable_size\n#endif\n",
    )


def patch_vulkan_android_device_requirements():
    # Arm Mali GPUs (most MediaTek and Exynos phones; the owner's Poco X7 Pro reports a Mali-G720 MC7)
    # do not support the Vulkan feature vertexPipelineStoresAndAtomics, which lets a vertex shader
    # write storage buffers. The SDK refuses such a device twice: in VulkanDevice::CreateIfSupported
    # and in the command processor's Initialize, and fails the first draw whose vertex shader uses
    # memory export. Nothing in the Vulkan backend needs the feature except memory export: the
    # translator already emits no stores for a memexport vertex shader when the feature is absent
    # (SPIRVShaderTranslator::IsMemExportSupported), and its compute-shader conversion for that case
    # is a TODO in Xenia too (xenia-canary vulkan_command_processor.cc: "convert the vertex shader
    # to a compute shader and dispatch it after the draw"). The draw then runs without the writes,
    # as in Xenia, which skips the memexport ranges when the feature is missing.
    #
    # With this patch the feature is required only where it is always present (desktop drivers), on
    # Android it is not: vulkan.require_vertex_pipeline_stores_and_atomics defaults to false there
    # and keeps the SDK's behaviour elsewhere. The two failures become warnings; the draw-time one
    # is logged once.
    #
    # The same gate, one run later, for the two rasterization features the SDK requires everywhere
    # but macOS: fillModeNonSolid (Mali has none) and geometryShader (the G720 reports it, older
    # Mali does not). Both have the SDK's own fallbacks, taken when the settings are off: "Line/
    # point polygon modes will fall back to solid fill" and "Primitive fallback conversion/
    # expansion paths will be used", the paths macOS already takes. Their defaults exclude Android
    # too; a title can still insist on them through the settings.
    replace(
        "src/gpu/xenos/host/vulkan/vulkan_settings.h",
        "  REX_SETTING(bool, require_fill_mode_non_solid, !REX_PLATFORM_MAC,\n"
        "              \"Require fillModeNonSolid support, disable to allow the fallback to solid fill for \"\n"
        "              \"line and point polygon modes\",\n"
        "              kInitOnly);\n",
        "  REX_SETTING(bool, require_fill_mode_non_solid, !REX_PLATFORM_MAC,\n"
        "              \"Require fillModeNonSolid support, disable to allow the fallback to solid fill for \"\n"
        "              \"line and point polygon modes\",\n"
        "              kInitOnly);\n"
        "  REX_SETTING(bool, require_vertex_pipeline_stores_and_atomics, !REX_PLATFORM_ANDROID,\n"
        "              \"Require vertexPipelineStoresAndAtomics support. Off on Android, where Arm Mali \"\n"
        "              \"devices lack it: vertex shader memory export writes are dropped instead of the \"\n"
        "              \"device being refused\",\n"
        "              kInitOnly);\n",
    )
    replace(
        "src/gpu/xenos/host/vulkan/vulkan_device.cpp",
        "    if (!supported_features.vertexPipelineStoresAndAtomics) {\n"
        "      REXUI_WARN(\n"
        "          \"Vulkan device '{}' doesn't support vertexPipelineStoresAndAtomics, which \"\n"
        "          \"is required for Vulkan GPU emulation parity\",\n"
        "          std::string_view{properties.deviceName});\n"
        "      return nullptr;\n"
        "    }\n",
        "    if (settings.require_vertex_pipeline_stores_and_atomics.Get() &&\n"
        "        !supported_features.vertexPipelineStoresAndAtomics) {\n"
        "      REXUI_WARN(\n"
        "          \"Vulkan device '{}' doesn't support vertexPipelineStoresAndAtomics, but \"\n"
        "          \"vulkan.require_vertex_pipeline_stores_and_atomics=true\",\n"
        "          std::string_view{properties.deviceName});\n"
        "      return nullptr;\n"
        "    }\n",
    )
    replace(
        "src/gpu/xenos/vulkan/command_processor.cpp",
        "  if (!device_properties.vertexPipelineStoresAndAtomics) {\n"
        "    REXGPU_FAIL(false,\n"
        "                \"Vulkan vertexPipelineStoresAndAtomics is required for GPU emulation and \"\n"
        "                \"D3D12 parity, but unsupported by the selected device\");\n"
        "  }\n",
        "  if (!device_properties.vertexPipelineStoresAndAtomics) {\n"
        "    REXGPU_WARN(\n"
        "        \"Vulkan vertexPipelineStoresAndAtomics is not supported by the device (Arm Mali, \"\n"
        "        \"for example): vertex shader memory export writes are dropped, as in Xenia. Set \"\n"
        "        \"vulkan.require_vertex_pipeline_stores_and_atomics=true to refuse such a device\");\n"
        "  }\n",
    )
    replace(
        "src/gpu/xenos/vulkan/command_processor.cpp",
        "  bool memexport_used_vertex = vertex_shader->GetMemExportEMWritten() != 0;\n"
        "  if (memexport_used_vertex) {\n"
        "    if (!device_properties.vertexPipelineStoresAndAtomics) {\n"
        "      REXGPU_FAIL(false,\n"
        "                  \"Vertex shader memexport draw encountered without \"\n"
        "                  \"vertexPipelineStoresAndAtomics support\");\n"
        "    }\n"
        "    draw_state::AddMemExportRanges(regs, *vertex_shader, memexport_ranges_);\n"
        "  }\n",
        "  bool memexport_used_vertex = vertex_shader->GetMemExportEMWritten() != 0;\n"
        "  if (memexport_used_vertex && !device_properties.vertexPipelineStoresAndAtomics) {\n"
        "    // The translator emits no stores for this shader (IsMemExportSupported is false), so\n"
        "    // there are no ranges to flush either. Xenia skips them the same way; its conversion of\n"
        "    // the shader to a compute shader is a TODO there.\n"
        "    if (!memexport_without_vertex_stores_warned_) {\n"
        "      memexport_without_vertex_stores_warned_ = true;\n"
        "      REXGPU_WARN(\n"
        "          \"A vertex shader uses memory export, but the device has no \"\n"
        "          \"vertexPipelineStoresAndAtomics: its writes are dropped (logged once)\");\n"
        "    }\n"
        "    memexport_used_vertex = false;\n"
        "  }\n"
        "  if (memexport_used_vertex) {\n"
        "    draw_state::AddMemExportRanges(regs, *vertex_shader, memexport_ranges_);\n"
        "  }\n",
    )
    replace(
        "src/gpu/xenos/vulkan/command_processor.h",
        "  std::vector<draw_state::MemExportRange> memexport_ranges_;\n"
        "};\n",
        "  std::vector<draw_state::MemExportRange> memexport_ranges_;\n"
        "  // Logged once: a draw whose vertex shader uses memory export the device cannot perform.\n"
        "  bool memexport_without_vertex_stores_warned_ = false;\n"
        "};\n",
    )
    replace(
        "src/gpu/xenos/host/vulkan/vulkan_provider.cpp",
        "  if (with_presentation) {\n"
        "    provider->ui_samplers_ = UISamplerSet::Create(provider->vulkan_device_.get());\n",
        "  if (with_gpu_emulation) {\n"
        "    // What the device actually has, for the log a player sends: the features the Xenos driver\n"
        "    // branches on, and the limits that decide its fallbacks.\n"
        "    const VulkanDevice::Properties& chosen = provider->vulkan_device_->GetProperties();\n"
        "    REXUI_INFO(\n"
        "        \"Vulkan device in use: '{}' (API {}.{}.{}, driver 0x{:08x}), features: \"\n"
        "        \"fullDrawIndexUint32 {}, geometryShader {}, tessellationShader {}, \"\n"
        "        \"vertexPipelineStoresAndAtomics {}, fragmentStoresAndAtomics {}, \"\n"
        "        \"fillModeNonSolid {}, shaderClipDistance {}, shaderCullDistance {}, \"\n"
        "        \"imageViewFormatSwizzle {}, uniformBufferStandardLayout {}, scalarBlockLayout {}\",\n"
        "        std::string_view{chosen.deviceName}, VK_API_VERSION_MAJOR(chosen.apiVersion),\n"
        "        VK_API_VERSION_MINOR(chosen.apiVersion), VK_API_VERSION_PATCH(chosen.apiVersion),\n"
        "        chosen.driverVersion, chosen.fullDrawIndexUint32, chosen.geometryShader,\n"
        "        chosen.tessellationShader, chosen.vertexPipelineStoresAndAtomics,\n"
        "        chosen.fragmentStoresAndAtomics, chosen.fillModeNonSolid, chosen.shaderClipDistance,\n"
        "        chosen.shaderCullDistance, chosen.imageViewFormatSwizzle,\n"
        "        chosen.uniformBufferStandardLayout, chosen.scalarBlockLayout);\n"
        "    REXUI_INFO(\n"
        "        \"Vulkan device limits: maxStorageBufferRange {}, maxPerStageDescriptorSamplers {}, \"\n"
        "        \"maxPerStageDescriptorStorageBuffers {}, maxPerStageDescriptorSampledImages {}, \"\n"
        "        \"maxVertexOutputComponents {}, maxFragmentCombinedOutputResources {}, \"\n"
        "        \"maxImageDimension2D {}\",\n"
        "        chosen.maxStorageBufferRange, chosen.maxPerStageDescriptorSamplers,\n"
        "        chosen.maxPerStageDescriptorStorageBuffers, chosen.maxPerStageDescriptorSampledImages,\n"
        "        chosen.maxVertexOutputComponents, chosen.maxFragmentCombinedOutputResources,\n"
        "        chosen.maxImageDimension2D);\n"
        "  }\n"
        "\n"
        "  if (with_presentation) {\n"
        "    provider->ui_samplers_ = UISamplerSet::Create(provider->vulkan_device_.get());\n",
    )
    replace(
        "docs/site/pages/reference/cvars.md",
        "| `gpu.vulkan.prefer_vertex_pipeline_stores_and_atomics` | `bool` | `true` | init only | When selecting a device automatically, prefer devices that support vertexPipelineStoresAndAtomics. |\n",
        "| `gpu.vulkan.prefer_vertex_pipeline_stores_and_atomics` | `bool` | `true` | init only | When selecting a device automatically, prefer devices that support vertexPipelineStoresAndAtomics. |\n"
        "| `gpu.vulkan.require_vertex_pipeline_stores_and_atomics` | `bool` | `true` (`false` on Android) | init only | Refuse devices without vertexPipelineStoresAndAtomics (Arm Mali). When false, vertex shader memory export writes are dropped and a warning is logged. |\n",
    )
    replace(
        "docs/site/pages/reference/cvars.md",
        "| `vulkan.require_fill_mode_non_solid` | `gpu.vulkan.require_fill_mode_non_solid` |\n",
        "| `vulkan.require_fill_mode_non_solid` | `gpu.vulkan.require_fill_mode_non_solid` |\n"
        "| `vulkan.require_vertex_pipeline_stores_and_atomics` | `gpu.vulkan.require_vertex_pipeline_stores_and_atomics` |\n",
    )
    replace(
        "src/gpu/xenos/host/vulkan/vulkan_settings.h",
        "  REX_SETTING(bool, require_geometry_shader, !REX_PLATFORM_MAC,\n"
        "              \"Require geometryShader support, disable to allow the fallback primitive emulation \"\n"
        "              \"paths\",\n"
        "              kInitOnly);\n"
        "  REX_SETTING(bool, require_fill_mode_non_solid, !REX_PLATFORM_MAC,\n"
        "              \"Require fillModeNonSolid support, disable to allow the fallback to solid fill for \"\n"
        "              \"line and point polygon modes\",\n"
        "              kInitOnly);\n",
        "  REX_SETTING(bool, require_geometry_shader, !REX_PLATFORM_MAC && !REX_PLATFORM_ANDROID,\n"
        "              \"Require geometryShader support, disable to allow the fallback primitive emulation \"\n"
        "              \"paths (off on macOS and Android, where Mali GPUs have no geometry shaders)\",\n"
        "              kInitOnly);\n"
        "  REX_SETTING(bool, require_fill_mode_non_solid, !REX_PLATFORM_MAC && !REX_PLATFORM_ANDROID,\n"
        "              \"Require fillModeNonSolid support, disable to allow the fallback to solid fill for \"\n"
        "              \"line and point polygon modes (off on macOS and Android, where Mali GPUs lack it)\",\n"
        "              kInitOnly);\n",
    )
    replace(
        "docs/site/pages/reference/cvars.md",
        "| `gpu.vulkan.require_geometry_shader` | `bool` | `true` | init only | Require geometryShader support. Turn it off to allow the fallback primitive emulation paths. |\n",
        "| `gpu.vulkan.require_geometry_shader` | `bool` | `true` (`false` on Android and macOS) | init only | Require geometryShader support. Turn it off to allow the fallback primitive emulation paths. |\n",
    )
    replace(
        "docs/site/pages/reference/cvars.md",
        "| `gpu.vulkan.require_fill_mode_non_solid` | `bool` | `true` | init only | Require fillModeNonSolid support. Turn it off to fall back to solid fill for line and point polygon modes. |\n",
        "| `gpu.vulkan.require_fill_mode_non_solid` | `bool` | `true` (`false` on Android and macOS) | init only | Require fillModeNonSolid support. Turn it off to fall back to solid fill for line and point polygon modes. |\n",
    )


def patch_ui_window_size_query():
    # The host's touch controls live in physical pixels, the space the SDL driver delivers its
    # mouse and touch events in (event coordinates x pixel density), and the ImGui host turns them
    # into logical units with the same content scale. To place and hit-test them, the host needs the
    # window's size in pixels. IUISystem only exposes GetVideoMode(), the size the title sees, and
    # the pixel size reaches the outside in no other way: the resize is a UIEvent (kResize) that
    # carries no size, the InputEvent::kResize built from it goes to the input system alone, and
    # the size is read from the driver inside the dispatch, before listeners run. The state already
    # holds it (window_width/window_height, set on every resize); this adds the one query.
    replace(
        "include/rex/ui/ui_system.h",
        "  /** Returns the video mode built from ui.resolution and ui.video_mode_*. Any thread. */\n"
        "  virtual VideoMode GetVideoMode() const = 0;\n",
        "  /** Returns the video mode built from ui.resolution and ui.video_mode_*. Any thread. */\n"
        "  virtual VideoMode GetVideoMode() const = 0;\n"
        "\n"
        "  /**\n"
        "   * Returns the window's client area in pixels, the space mouse and touch events are in. Zero\n"
        "   * before the window opened. UI thread.\n"
        "   */\n"
        "  virtual ui::WindowSize GetWindowSize() const = 0;\n",
    )
    replace(
        "src/ui/ui_system.h",
        "  VideoMode GetVideoMode() const override;\n",
        "  VideoMode GetVideoMode() const override;\n"
        "  ui::WindowSize GetWindowSize() const override;\n",
    )
    replace(
        "src/ui/ui_system.cpp",
        "bool UISystem::HasWindow() const {\n"
        "  return state_->window_open.load();\n"
        "}\n",
        "bool UISystem::HasWindow() const {\n"
        "  return state_->window_open.load();\n"
        "}\n"
        "\n"
        "ui::WindowSize UISystem::GetWindowSize() const {\n"
        "  return ui::WindowSize{state_->window_width, state_->window_height};\n"
        "}\n",
    )


def patch_android_sdl3_lifecycle():
    # Deliver Android background/foreground and process termination events synchronously to detach
    # the Vulkan swapchain and VkSurfaceKHR BEFORE Android's surfaceDestroyed() frees ANativeWindow
    # (preventing "Failed to get Vulkan surface capabilities" / BLASTBufferQueue mutex crash), and
    # re-query the recreated ANativeWindow* on foreground/surface restore.
    replace(
        "include/rex/gpu/graphics_driver.h",
        "  [[nodiscard]] virtual Result<void> SetSurface(const NativeWindow& window) {\n"
        "    (void)window;\n"
        "    return {};\n"
        "  }\n",
        "  [[nodiscard]] virtual Result<void> SetSurface(const NativeWindow& window) {\n"
        "    (void)window;\n"
        "    return {};\n"
        "  }\n\n"
        "  /** Detaches presentation from the host window surface before it becomes invalid. */\n"
        "  virtual void SuspendSurface() {}\n\n"
        "  /** Reattaches presentation to a recreated host window surface at the given pixel size. */\n"
        "  [[nodiscard]] virtual Result<void> ResumeSurface(const NativeWindow& window,\n"
        "                                                   [[maybe_unused]] u32 width,\n"
        "                                                   [[maybe_unused]] u32 height) {\n"
        "    return SetSurface(window);\n"
        "  }\n",
    )
    replace(
        "src/gpu/graphics_control.h",
        "#include <rex/platform.h>\n",
        "#include <rex/platform.h>\n"
        "#include <rex/platform/native_window.h>\n",
    )
    replace(
        "src/gpu/graphics_control.h",
        "  virtual void OnSurfaceResized(u32 width, u32 height) = 0;\n",
        "  virtual void OnSurfaceResized(u32 width, u32 height) = 0;\n"
        "  virtual void OnSurfaceSuspended() = 0;\n"
        "  virtual void OnSurfaceResumed(const NativeWindow& window, u32 width, u32 height) = 0;\n",
    )
    replace(
        "src/gpu/graphics_state.h",
        "  std::mutex resize_mutex;\n"
        "  bool resize_pending = false;\n"
        "  u32 width = 0;\n"
        "  u32 height = 0;\n",
        "  std::mutex resize_mutex;\n"
        "  bool resize_pending = false;\n"
        "  u32 width = 0;\n"
        "  u32 height = 0;\n\n"
        "  std::mutex surface_mutex;\n"
        "  std::atomic<bool> surface_suspended{false};\n"
        "  void* last_native_window = nullptr;\n",
    )
    replace(
        "src/gpu/graphics_system.h",
        "  void OnSurfaceResized(u32 width, u32 height) override;\n",
        "  void OnSurfaceResized(u32 width, u32 height) override;\n"
        "  void OnSurfaceSuspended() override;\n"
        "  void OnSurfaceResumed(const NativeWindow& window, u32 width, u32 height) override;\n",
    )
    replace(
        "src/gpu/graphics_system.cpp",
        "void GraphicsSystem::OnSurfaceResized(u32 width, u32 height) {\n"
        "  std::lock_guard lock(state_->resize_mutex);\n"
        "  state_->width = width;\n"
        "  state_->height = height;\n"
        "  state_->resize_pending = true;\n"
        "}\n",
        "void GraphicsSystem::OnSurfaceResized(u32 width, u32 height) {\n"
        "  std::lock_guard lock(state_->resize_mutex);\n"
        "  state_->width = width;\n"
        "  state_->height = height;\n"
        "  state_->resize_pending = true;\n"
        "}\n\n"
        "void GraphicsSystem::OnSurfaceSuspended() {\n"
        "  state_->surface_suspended.store(true, std::memory_order_release);\n"
        "  std::lock_guard surface_lock(state_->surface_mutex);\n"
        "  if (state_->driver != nullptr) {\n"
        "    state_->driver->SuspendSurface();\n"
        "  }\n"
        "}\n\n"
        "void GraphicsSystem::OnSurfaceResumed(const NativeWindow& window, u32 width, u32 height) {\n"
        "  if (window.type == NativeWindow::Type::kAndroid && window.window == nullptr) {\n"
        "    return;\n"
        "  }\n"
        "  {\n"
        "    std::lock_guard surface_lock(state_->surface_mutex);\n"
        "    if (state_->driver != nullptr) {\n"
        "      const bool was_suspended = state_->surface_suspended.load(std::memory_order_acquire);\n"
        "      if (!was_suspended && state_->last_native_window == nullptr) {\n"
        "        state_->last_native_window = window.window;\n"
        "      } else if (was_suspended ||\n"
        "                 (window.window != nullptr && window.window != state_->last_native_window)) {\n"
        "        if (auto resumed = state_->driver->ResumeSurface(window, width, height); !resumed) {\n"
        "          REXGPU_WARN(\"gpu: failed to resume surface, {}\", resumed.error().message);\n"
        "          return;\n"
        "        }\n"
        "        state_->last_native_window = window.window;\n"
        "        state_->surface_suspended.store(false, std::memory_order_release);\n"
        "      }\n"
        "    }\n"
        "  }\n"
        "  if (width > 0 && height > 0) {\n"
        "    OnSurfaceResized(width, height);\n"
        "  }\n"
        "}\n",
    )
    replace(
        "src/gpu/present_thread.cpp",
        "    if (resize) {\n"
        "      driver->ResizeSurface(new_width, new_height);\n"
        "    }\n\n"
        "    if (!driver->BeginPresent()) {\n"
        "      SleepUntil(std::chrono::steady_clock::now() + kSkipDelay, stop);\n"
        "      continue;\n"
        "    }\n"
        "    {\n"
        "      std::lock_guard lock(hook_mutex);\n"
        "      if (overlay_hook) {\n"
        "        overlay_hook(*driver);\n"
        "      }\n"
        "    }\n"
        "    driver->EndPresent();\n",
        "    if (surface_suspended.load(std::memory_order_acquire)) {\n"
        "      SleepUntil(std::chrono::steady_clock::now() + kSkipDelay, stop);\n"
        "      continue;\n"
        "    }\n\n"
        "    bool presenting = false;\n"
        "    {\n"
        "      // Hold surface_mutex only around driver surface calls (never across overlay_hook,\n"
        "      // which calls UISystem::RunSynchronous and could deadlock a synchronous pause).\n"
        "      std::lock_guard surface_lock(surface_mutex);\n"
        "      if (!surface_suspended.load(std::memory_order_acquire)) {\n"
        "        if (resize) {\n"
        "          driver->ResizeSurface(new_width, new_height);\n"
        "        }\n"
        "        presenting = driver->BeginPresent();\n"
        "      }\n"
        "    }\n"
        "    if (!presenting) {\n"
        "      SleepUntil(std::chrono::steady_clock::now() + kSkipDelay, stop);\n"
        "      continue;\n"
        "    }\n"
        "    {\n"
        "      std::lock_guard lock(hook_mutex);\n"
        "      if (overlay_hook) {\n"
        "        overlay_hook(*driver);\n"
        "      }\n"
        "    }\n"
        "    {\n"
        "      std::lock_guard surface_lock(surface_mutex);\n"
        "      driver->EndPresent();\n"
        "    }\n",
    )
    replace(
        "src/gpu/xenos/host/xenos_presentation.h",
        "  void Present();\n",
        "  void Present();\n"
        "  void Detach();\n"
        "  bool Resume(const NativeWindow& window, u32 width, u32 height);\n"
        "  bool IsSuspended() const { return suspended_; }\n",
    )
    replace(
        "src/gpu/xenos/host/xenos_presentation.h",
        "  NativeSurface surface_;\n",
        "  std::unique_ptr<NativeSurface> surface_;\n"
        "  bool suspended_ = false;\n",
    )
    replace(
        "src/gpu/xenos/host/xenos_presentation.cpp",
        "XenosPresentation::XenosPresentation(const NativeWindow& window) : surface_(window) {}\n",
        "XenosPresentation::XenosPresentation(const NativeWindow& window)\n"
        "    : surface_(std::make_unique<NativeSurface>(window)) {}\n",
    )
    replace(
        "src/gpu/xenos/host/xenos_presentation.cpp",
        "XenosPresentation::~XenosPresentation() {\n"
        "  if (presenter_) {\n"
        "    presenter_->RemoveOverlayLayer(this);\n"
        "    presenter_->Attach(nullptr, nullptr);\n"
        "  }\n",
        "XenosPresentation::~XenosPresentation() {\n"
        "  Detach();\n"
        "  if (presenter_) {\n"
        "    presenter_->RemoveOverlayLayer(this);\n"
        "  }\n",
    )
    replace(
        "src/gpu/xenos/host/xenos_presentation.cpp",
        "void XenosPresentation::Resize(u32 width, u32 height) {\n"
        "  surface_.SetSize(width, height);\n"
        "  if (attached_) {\n"
        "    presenter_->OnSurfaceResize();\n"
        "  }\n"
        "}\n\n"
        "bool XenosPresentation::ConnectToWindow() {\n"
        "  u32 width = 0;\n"
        "  u32 height = 0;\n"
        "  if (!surface_.GetSize(width, height)) {\n"
        "    return false;\n"
        "  }\n"
        "  if (!attached_) {\n"
        "    attached_ = presenter_->Attach(this, &surface_);\n"
        "  }\n"
        "  return attached_;\n"
        "}\n\n"
        "void XenosPresentation::SetOverlays(ImDrawData& draw_data) {\n"
        "  overlay_->UpdateTextures(draw_data);\n"
        "  draw_data_ = &draw_data;\n"
        "}\n\n"
        "void XenosPresentation::Present() {\n"
        "  presenter_->Paint(true);\n"
        "  draw_data_ = nullptr;\n"
        "}\n",
        "void XenosPresentation::Detach() {\n"
        "  suspended_ = true;\n"
        "  draw_data_ = nullptr;\n"
        "  if (attached_ && presenter_) {\n"
        "    presenter_->Attach(nullptr, nullptr);\n"
        "    attached_ = false;\n"
        "  }\n"
        "}\n\n"
        "bool XenosPresentation::Resume(const NativeWindow& window, u32 width, u32 height) {\n"
        "  Detach();\n"
        "  surface_ = std::make_unique<NativeSurface>(window);\n"
        "  if (width > 0 && height > 0) {\n"
        "    surface_->SetSize(width, height);\n"
        "  }\n"
        "  if (window.type == NativeWindow::Type::kAndroid && window.window == nullptr) {\n"
        "    suspended_ = true;\n"
        "    return false;\n"
        "  }\n"
        "  suspended_ = false;\n"
        "  return ConnectToWindow();\n"
        "}\n\n"
        "void XenosPresentation::Resize(u32 width, u32 height) {\n"
        "  if (!surface_) {\n"
        "    return;\n"
        "  }\n"
        "  surface_->SetSize(width, height);\n"
        "  if (!suspended_ && attached_) {\n"
        "    presenter_->OnSurfaceResize();\n"
        "  }\n"
        "}\n\n"
        "bool XenosPresentation::ConnectToWindow() {\n"
        "  if (suspended_ || !surface_ || !presenter_) {\n"
        "    return false;\n"
        "  }\n"
        "  u32 width = 0;\n"
        "  u32 height = 0;\n"
        "  if (!surface_->GetSize(width, height) || width == 0 || height == 0) {\n"
        "    return false;\n"
        "  }\n"
        "  if (!attached_) {\n"
        "    attached_ = presenter_->Attach(this, surface_.get());\n"
        "  }\n"
        "  return attached_;\n"
        "}\n\n"
        "void XenosPresentation::SetOverlays(ImDrawData& draw_data) {\n"
        "  overlay_->UpdateTextures(draw_data);\n"
        "  draw_data_ = &draw_data;\n"
        "}\n\n"
        "void XenosPresentation::Present() {\n"
        "  if (!suspended_ && attached_ && presenter_) {\n"
        "    presenter_->Paint(true);\n"
        "  }\n"
        "  draw_data_ = nullptr;\n"
        "}\n",
    )
    replace(
        "src/gpu/xenos/xenos_graphics_driver_base.h",
        "  [[nodiscard]] Result<void> SetSurface(const NativeWindow& window) override;\n",
        "  [[nodiscard]] Result<void> SetSurface(const NativeWindow& window) override;\n"
        "  void SuspendSurface() override;\n"
        "  [[nodiscard]] Result<void> ResumeSurface(const NativeWindow& window, u32 width,\n"
        "                                           u32 height) override;\n",
    )
    replace(
        "src/gpu/xenos/xenos_graphics_driver_base.cpp",
        "void XenosGraphicsDriverBase::ResizeSurface(u32 width, u32 height) {\n",
        "void XenosGraphicsDriverBase::SuspendSurface() {\n"
        "  if (presentation_) {\n"
        "    presentation_->Detach();\n"
        "  }\n"
        "}\n\n"
        "Result<void> XenosGraphicsDriverBase::ResumeSurface(const NativeWindow& window, u32 width,\n"
        "                                                    u32 height) {\n"
        "  if (!presentation_) {\n"
        "    return SetSurface(window);\n"
        "  }\n"
        "  (void)presentation_->Resume(window, width, height);\n"
        "  return Ok();\n"
        "}\n\n"
        "void XenosGraphicsDriverBase::ResizeSurface(u32 width, u32 height) {\n",
    )
    replace(
        "src/gpu/xenos/host/vulkan/vulkan_presenter.cpp",
        "    if (paint_context_.swapchain == VK_NULL_HANDLE) {\n"
        "      paint_context_.DestroySwapchainAndVulkanSurface();\n"
        "    }\n",
        "    if (paint_context_.swapchain == VK_NULL_HANDLE) {\n"
        "      paint_context_.DestroySwapchainAndVulkanSurface();\n"
        "      if (surface_unusable) {\n"
        "        return SurfacePaintConnectResult::kFailureSurfaceUnusable;\n"
        "      }\n"
        "    }\n",
    )
    replace(
        "src/gpu/xenos/host/vulkan/vulkan_presenter.cpp",
        "  if (ifn.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, surface,\n"
        "                                                    &surface_capabilities) != VK_SUCCESS) {\n"
        "    REXUI_ERROR(\"VulkanPresenter: Failed to get Vulkan surface capabilities\");\n"
        "    return VK_NULL_HANDLE;\n"
        "  }\n",
        "  VkResult surface_caps_result = ifn.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(\n"
        "      physical_device, surface, &surface_capabilities);\n"
        "  if (surface_caps_result != VK_SUCCESS) {\n"
        "    if (surface_caps_result == VK_ERROR_SURFACE_LOST_KHR) {\n"
        "      ui_surface_unusable_out = true;\n"
        "    }\n"
        "    REXUI_ERROR(\"VulkanPresenter: Failed to get Vulkan surface capabilities\");\n"
        "    return VK_NULL_HANDLE;\n"
        "  }\n",
    )
    replace(
        "src/gpu/xenos/host/vulkan/vulkan_presenter.cpp",
        "    case VK_ERROR_OUT_OF_DATE_KHR:\n"
        "    case VK_ERROR_SURFACE_LOST_KHR:\n"
        "    case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT:\n"
        "      // Not an error, as this may occur normally while resizing on some platforms.\n"
        "      REXUI_INFO(\n"
        "          \"VulkanPresenter: Presentation to the swapchain image has been \"\n"
        "          \"dropped as the swapchain or the surface has become outdated\");\n"
        "      return PaintResult::kNotPresentedConnectionOutdated;\n",
        "    case VK_ERROR_OUT_OF_DATE_KHR:\n"
        "    case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT:\n"
        "      // Not an error, as this may occur normally while resizing on some platforms.\n"
        "      REXUI_INFO(\n"
        "          \"VulkanPresenter: Presentation to the swapchain image has been \"\n"
        "          \"dropped as the swapchain or the surface has become outdated\");\n"
        "      return PaintResult::kNotPresentedConnectionOutdated;\n"
        "    case VK_ERROR_SURFACE_LOST_KHR:\n"
        "      REXUI_INFO(\n"
        "          \"VulkanPresenter: Presentation surface was lost, dropping swapchain and \"\n"
        "          \"surface\");\n"
        "      paint_context_.DestroySwapchainAndVulkanSurface();\n"
        "      return PaintResult::kNotPresentedConnectionOutdated;\n",
        count=2,
    )
    replace(
        "include/rex/ui/ui_driver.h",
        "#include <rex/ui/window.h>\n",
        "#include <rex/ui/window.h>\n"
        "#include <rex/utility.h>\n",
    )
    replace(
        "include/rex/ui/ui_driver.h",
        "  virtual void SetClipboardText(std::string_view text) = 0;\n",
        "  virtual void SetClipboardText(std::string_view text) = 0;\n\n"
        "  /**\n"
        "   * Registers an immediate lifecycle watch invoked synchronously as OS background or window\n"
        "   * destruction events arrive (may be called on a platform thread).\n"
        "   */\n"
        "  virtual void SetLifecycleWatch(MoveOnlyFunction<void(UIEvent::Type)> watch) {\n"
        "    (void)watch;\n"
        "  }\n",
    )
    replace(
        "src/ui/sdl3/sdl3_ui_driver.h",
        "  void SetClipboardText(std::string_view text) override;\n",
        "  void SetClipboardText(std::string_view text) override;\n"
        "  void SetLifecycleWatch(MoveOnlyFunction<void(UIEvent::Type)> watch) override;\n",
    )
    replace(
        "src/ui/sdl3/sdl3_ui_driver.cpp",
        "#include <format>\n#include <string>\n#include <thread>\n",
        "#include <format>\n#include <mutex>\n#include <string>\n#include <thread>\n",
    )
    replace(
        "src/ui/sdl3/sdl3_ui_driver.cpp",
        "  std::thread::id main_thread;\n  IUIEventListener* listener = nullptr;\n",
        "  std::thread::id main_thread;\n  IUIEventListener* listener = nullptr;\n"
        "  std::mutex lifecycle_watch_mutex;\n"
        "  MoveOnlyFunction<void(UIEvent::Type)> lifecycle_watch;\n\n"
        "  static bool SDLCALL EventWatch(void* userdata, SDL_Event* event) {\n"
        "    if (!userdata || !event) {\n"
        "      return true;\n"
        "    }\n"
        "    auto* s = static_cast<State*>(userdata);\n"
        "    const auto type = event->type;\n"
        "    if (type == SDL_EVENT_WILL_ENTER_BACKGROUND ||\n"
        "        type == SDL_EVENT_DID_ENTER_BACKGROUND ||\n"
        "        type == SDL_EVENT_TERMINATING ||\n"
        "        (type == SDL_EVENT_WINDOW_DESTROYED && s->window_id != 0 &&\n"
        "         event->window.windowID == s->window_id)) {\n"
        "      std::lock_guard watch_lock(s->lifecycle_watch_mutex);\n"
        "      if (s->lifecycle_watch) {\n"
        "        s->lifecycle_watch(type == SDL_EVENT_TERMINATING ? UIEvent::Type::kClose\n"
        "                                                         : UIEvent::Type::kMinimized);\n"
        "      }\n"
        "    }\n"
        "    return true;\n"
        "  }\n",
    )
    replace(
        "src/ui/sdl3/sdl3_ui_driver.cpp",
        "      case SDL_EVENT_WINDOW_RESTORED: {\n"
        "        UIEvent e(UIEvent::Type::kRestored);\n"
        "        Deliver(e);\n"
        "        break;\n"
        "      }\n",
        "#if REX_PLATFORM_ANDROID\n"
        "      case SDL_EVENT_WINDOW_EXPOSED:\n"
        "#endif\n"
        "      case SDL_EVENT_WINDOW_RESTORED: {\n"
        "        UIEvent e(UIEvent::Type::kRestored);\n"
        "        Deliver(e);\n"
        "        break;\n"
        "      }\n",
    )
    replace(
        "src/ui/sdl3/sdl3_ui_driver.cpp",
        "      case SDL_EVENT_QUIT: {\n"
        "        quit_requested = true;\n"
        "        UIEvent e(UIEvent::Type::kClose);\n"
        "        Deliver(e);\n"
        "        break;\n"
        "      }\n",
        "      case SDL_EVENT_QUIT:\n"
        "      case SDL_EVENT_TERMINATING: {\n"
        "        quit_requested = true;\n"
        "        UIEvent e(UIEvent::Type::kClose);\n"
        "        Deliver(e);\n"
        "        break;\n"
        "      }\n"
        "      case SDL_EVENT_WILL_ENTER_BACKGROUND: {\n"
        "        has_focus = false;\n"
        "        UISetupEvent focus_lost(UIEvent::Type::kFocus);\n"
        "        Deliver(focus_lost);\n"
        "        UIEvent minimized(UIEvent::Type::kMinimized);\n"
        "        Deliver(minimized);\n"
        "        break;\n"
        "      }\n"
        "      case SDL_EVENT_DID_ENTER_FOREGROUND: {\n"
        "        UIEvent restored(UIEvent::Type::kRestored);\n"
        "        Deliver(restored);\n"
        "        has_focus = true;\n"
        "        UISetupEvent focus_gained(UIEvent::Type::kFocus);\n"
        "        Deliver(focus_gained);\n"
        "        UISetupEvent resized(UIEvent::Type::kResize);\n"
        "        Deliver(resized);\n"
        "        break;\n"
        "      }\n",
    )
    replace(
        "src/ui/sdl3/sdl3_ui_driver.cpp",
        "  s.window_id = SDL_GetWindowID(s.window);\n"
        "  s.fullscreen = config.fullscreen;\n",
        "  s.window_id = SDL_GetWindowID(s.window);\n"
        "  if (!s.event_watch) {\n"
        "    s.event_watch = SDL_AddEventWatch(&State::EventWatch, &s);\n"
        "  }\n"
        "  s.fullscreen = config.fullscreen;\n",
    )
    replace(
        "src/ui/sdl3/sdl3_ui_driver.cpp",
        "void SDL3UIDriver::CloseUIWindow() {\n  State& s = *state_;\n",
        "void SDL3UIDriver::CloseUIWindow() {\n"
        "  State& s = *state_;\n"
        "  if (s.event_watch) {\n"
        "    SDL_RemoveEventWatch(&State::EventWatch, &s);\n"
        "    s.event_watch = false;\n"
        "  }\n"
        "  {\n"
        "    std::lock_guard watch_lock(s.lifecycle_watch_mutex);\n"
        "    if (s.window && s.lifecycle_watch) {\n"
        "      s.lifecycle_watch(UIEvent::Type::kClose);\n"
        "    }\n"
        "  }\n",
    )
    replace(
        "src/ui/sdl3/sdl3_ui_driver.cpp",
        "void SDL3UIDriver::SetClipboardText(std::string_view text) {\n"
        "  SDL_SetClipboardText(std::string(text).c_str());\n"
        "}\n",
        "void SDL3UIDriver::SetClipboardText(std::string_view text) {\n"
        "  SDL_SetClipboardText(std::string(text).c_str());\n"
        "}\n\n"
        "void SDL3UIDriver::SetLifecycleWatch(MoveOnlyFunction<void(UIEvent::Type)> watch) {\n"
        "  std::lock_guard watch_lock(state_->lifecycle_watch_mutex);\n"
        "  state_->lifecycle_watch = std::move(watch);\n"
        "}\n",
    )
    replace(
        "src/ui/ui_control.h",
        "  virtual void SetResizeHandler(MoveOnlyFunction<void(u32, u32)> handler) = 0;\n",
        "  virtual void SetResizeHandler(MoveOnlyFunction<void(u32, u32)> handler) = 0;\n"
        "  virtual void SetSuspendHandler(MoveOnlyFunction<void()> handler) = 0;\n"
        "  virtual void SetRestoreHandler(MoveOnlyFunction<void(u32, u32)> handler) = 0;\n",
    )
    replace(
        "src/ui/ui_state.h",
        "  MoveOnlyFunction<void(u32, u32)> resize_handler;\n",
        "  MoveOnlyFunction<void(u32, u32)> resize_handler;\n"
        "  MoveOnlyFunction<void()> suspend_handler;\n"
        "  MoveOnlyFunction<void(u32, u32)> restore_handler;\n",
    )
    replace(
        "src/ui/ui_system.h",
        "  void SetResizeHandler(MoveOnlyFunction<void(u32, u32)> handler) override;\n",
        "  void SetResizeHandler(MoveOnlyFunction<void(u32, u32)> handler) override;\n"
        "  void SetSuspendHandler(MoveOnlyFunction<void()> handler) override;\n"
        "  void SetRestoreHandler(MoveOnlyFunction<void(u32, u32)> handler) override;\n",
    )
    replace(
        "src/ui/ui_system.cpp",
        "  if (!s.headless.load()) {\n    s.OpenWindow();\n  }\n",
        "  if (ui_driver && !s.headless.load()) {\n"
        "    ui_driver->SetLifecycleWatch([this](ui::UIEvent::Type type) {\n"
        "      if ((type == ui::UIEvent::Type::kMinimized || type == ui::UIEvent::Type::kClose) &&\n"
        "          state_->suspend_handler) {\n"
        "        state_->suspend_handler();\n"
        "      }\n"
        "    });\n"
        "  }\n"
        "  if (!s.headless.load()) {\n    s.OpenWindow();\n  }\n",
    )
    replace(
        "src/ui/ui_system.cpp",
        "  s.CloseWindow();\n  s.ExecutePosts();\n",
        "  if (s.driver) {\n"
        "    s.driver->SetLifecycleWatch({});\n"
        "  }\n"
        "  s.CloseWindow();\n  s.ExecutePosts();\n",
    )
    replace(
        "src/ui/ui_event.cpp",
        "    case Type::kResize: {\n"
        "      const ui::WindowSize size = driver->GetWindowSize();\n"
        "      window_width = size.width_px;\n"
        "      window_height = size.height_px;\n"
        "      content_scale = driver->GetContentScale();\n"
        "      break;\n"
        "    }\n",
        "    case Type::kResize:\n"
        "    case Type::kRestored: {\n"
        "      const ui::WindowSize size = driver->GetWindowSize();\n"
        "      window_width = size.width_px;\n"
        "      window_height = size.height_px;\n"
        "      content_scale = driver->GetContentScale();\n"
        "      break;\n"
        "    }\n",
    )
    replace(
        "src/ui/ui_event.cpp",
        "    case Type::kResize: {\n"
        "      if (resize_handler) {\n"
        "        resize_handler(window_width, window_height);\n"
        "      }\n"
        "      if (input) {\n"
        "        InputEvent resized{\n"
        "            .type = InputEvent::Type::kResize, .width = window_width, .height = window_height};\n"
        "        input->OnInputEvent(resized);\n"
        "      }\n"
        "      break;\n"
        "    }\n",
        "    case Type::kMinimized: {\n"
        "      if (suspend_handler) {\n"
        "        suspend_handler();\n"
        "      }\n"
        "      break;\n"
        "    }\n"
        "    case Type::kRestored: {\n"
        "      if (restore_handler) {\n"
        "        restore_handler(window_width, window_height);\n"
        "      }\n"
        "      break;\n"
        "    }\n"
        "    case Type::kResize: {\n"
        "      if (restore_handler) {\n"
        "        restore_handler(window_width, window_height);\n"
        "      } else if (resize_handler) {\n"
        "        resize_handler(window_width, window_height);\n"
        "      }\n"
        "      if (input) {\n"
        "        InputEvent resized{\n"
        "            .type = InputEvent::Type::kResize, .width = window_width, .height = window_height};\n"
        "        input->OnInputEvent(resized);\n"
        "      }\n"
        "      break;\n"
        "    }\n",
    )
    replace(
        "src/ui/ui_event.cpp",
        "void UISystem::SetResizeHandler(MoveOnlyFunction<void(u32, u32)> handler) {\n"
        "  state_->resize_handler = std::move(handler);\n"
        "}\n",
        "void UISystem::SetResizeHandler(MoveOnlyFunction<void(u32, u32)> handler) {\n"
        "  state_->resize_handler = std::move(handler);\n"
        "}\n\n"
        "void UISystem::SetSuspendHandler(MoveOnlyFunction<void()> handler) {\n"
        "  state_->suspend_handler = std::move(handler);\n"
        "}\n\n"
        "void UISystem::SetRestoreHandler(MoveOnlyFunction<void(u32, u32)> handler) {\n"
        "  state_->restore_handler = std::move(handler);\n"
        "}\n",
    )
    replace(
        "src/app/app.cpp",
        "    state.ui_control->SetResizeHandler([graphics = state.graphics_control](u32 width, u32 height) {\n"
        "      graphics->OnSurfaceResized(width, height);\n"
        "    });\n",
        "    state.ui_control->SetResizeHandler([graphics = state.graphics_control](u32 width, u32 height) {\n"
        "      graphics->OnSurfaceResized(width, height);\n"
        "    });\n"
        "    state.ui_control->SetSuspendHandler([graphics = state.graphics_control] {\n"
        "      graphics->OnSurfaceSuspended();\n"
        "    });\n"
        "    state.ui_control->SetRestoreHandler(\n"
        "        [ui = state.ui, graphics = state.graphics_control](u32 width, u32 height) {\n"
        "          if (auto win = ui->GetNativeWindow()) {\n"
        "            graphics->OnSurfaceResumed(*win, width, height);\n"
        "          }\n"
        "        });\n",
    )
    replace(
        "src/app/app.cpp",
        "  if (state.ui_control) {\n"
        "    state.ui_control->SetCloseHandler({});\n"
        "    state.ui_control->SetResizeHandler({});\n"
        "    state.ui_control->BeginStop();\n"
        "  }\n",
        "  if (state.ui_control) {\n"
        "    state.ui_control->SetCloseHandler({});\n"
        "    state.ui_control->SetResizeHandler({});\n"
        "    state.ui_control->SetSuspendHandler({});\n"
        "    state.ui_control->SetRestoreHandler({});\n"
        "    state.ui_control->BeginStop();\n"
        "  }\n",
    )


if __name__ == "__main__":
    globals()[sys.argv[1]]()
