#!/usr/bin/env bash
# Rewrites patches/rexglue-sdk/NNNN-*.patch from edit_sdk.py, each against a clean checkout of the
# pinned SDK tag. Run after editing edit_sdk.py; the patches are what the builds apply.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SDK="$ROOT/third_party/rexglue-sdk"
OUT="$ROOT/patches/rexglue-sdk"
PINNED="$(cat "$OUT/PINNED_COMMIT")"

if [ ! -d "$SDK/.git" ] && [ ! -f "$SDK/.git" ]; then
  echo "third_party/rexglue-sdk is not checked out: git submodule update --init third_party/rexglue-sdk" >&2
  exit 1
fi

cd "$SDK"
actual="$(git rev-parse HEAD)"
if [ "$actual" != "$PINNED" ]; then
  echo "third_party/rexglue-sdk is at $actual, the series is made against $PINNED" >&2
  exit 1
fi

# name|edit_sdk.py function
patches=(
  "0001-base-android-platform-shims|patch_base_android_platform_shims"
  "0002-cmake-android-platform|patch_cmake_android_platform"
  "0003-android-surface-and-sdl3-touch|patch_android_surface_and_sdl_touch"
  "0004-ppc-unresolved-function-handler|patch_ppc_unresolved_function_handler"
  "0005-android-module-dlopen|patch_android_module_dlopen"
  "0006-cross-compile-host-tool|patch_cross_compile_host_tool"
  "0007-android-aarch64-fibers|patch_android_aarch64_fibers"
  "0008-android-plain-blocks|patch_android_plain_blocks"
  "0009-vulkan-android-device-requirements|patch_vulkan_android_device_requirements"
  "0010-ui-window-size-query|patch_ui_window_size_query"
  "0011-android-sdl3-lifecycle|patch_android_sdl3_lifecycle"
)

rm -f "$OUT"/[0-9][0-9][0-9][0-9]-*.patch
for entry in "${patches[@]}"; do
  name="${entry%%|*}"
  fn="${entry##*|}"
  git reset -q --hard
  git clean -fdq
  python3 "$ROOT/scripts/sdk_patches/edit_sdk.py" "$fn" >/dev/null
  git add -A
  git diff --cached --binary > "$OUT/$name.patch"
  echo "wrote $OUT/$name.patch ($(grep -c '^diff --git' "$OUT/$name.patch") file(s))"
done

git reset -q --hard
git clean -fdq
