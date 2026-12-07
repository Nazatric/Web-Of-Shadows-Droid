#!/usr/bin/env bash
# Builds the SDK's rexglue codegen tool for the host.
#
# Codegen runs on the build machine, not on the target: a cross build cannot run the tool it
# builds for Android, so the tool is built separately. The SDK compiles only with clang 20 or
# newer and reads libstdc++'s headers from a GCC install, hence the two toolchains below.
#
# Prints the tool's path and, in GitHub Actions, exports it as WOS_HOST_TOOL. Ends by running
# the tool, so a build that links but does not start is a failure here rather than in codegen.
set -euo pipefail

sdk_dir="${1:-third_party/rexglue-sdk}"
build_dir="${2:-out/host-tool}"

if [ ! -f "$sdk_dir/CMakeLists.txt" ]; then
  echo "no SDK at $sdk_dir: run 'git submodule update --init $sdk_dir' first" >&2
  exit 1
fi

# A runner sometimes loses one package to a connection failure (seen: security.ubuntu.com, run
# 46668955326); apt has no retry of its own, so a failing install is tried again, refreshed.
apt_install() {
  for attempt in 1 2 3; do
    if sudo apt-get install -y "$@"; then
      return 0
    fi
    echo "apt-get install failed (attempt $attempt of 3); refreshing the package lists and retrying"
    sudo apt-get update
  done
  return 1
}

if ! command -v clang-20 >/dev/null 2>&1; then
  echo "::group::Installing clang 20 and the SDK's host dependencies"
  sudo apt-get update
  apt_install wget gnupg lsb-release ninja-build libgtk-3-dev libx11-dev \
    libxcb1-dev libx11-xcb-dev libxss-dev libwayland-dev libxkbcommon-dev libdecor-0-dev \
    libasound2-dev libpulse-dev libpipewire-0.3-dev libusb-1.0-0-dev
  wget -q https://apt.llvm.org/llvm.sh
  chmod +x llvm.sh
  sudo ./llvm.sh 20
  apt_install clang-20 lld-20 g++-13 libstdc++-13-dev
  rm -f llvm.sh
  echo "::endgroup::"
fi

gcc_dir="/usr/lib/gcc/$(g++-13 -dumpmachine)/13"
echo "clang: $(clang-20 --version | head -n1)"
echo "libstdc++ headers: $gcc_dir"

cmake -S "$sdk_dir" -B "$build_dir" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DREXGLUE_BUILD_TESTS=OFF -DREXGLUE_ENABLE_TRACY=OFF \
  -DCMAKE_C_COMPILER=clang-20 -DCMAKE_CXX_COMPILER=clang++-20 \
  -DREXGLUE_GCC_INSTALL_DIR="$gcc_dir"
cmake --build "$build_dir" --target rexglue

# The SDK sets its own runtime output directory (its tree's out/<platform>/), so the tool is not
# under the build directory. Look in both, and take an executable named exactly rexglue first: a
# debug or RelWithDebInfo build would carry the SDK's postfix instead.
tool=""
for candidate in $(find "$build_dir" "$sdk_dir/out" -type f -name rexglue -perm -u+x 2>/dev/null); do
  tool="$candidate"
  break
done
if [ -z "$tool" ]; then
  for candidate in $(find "$build_dir" "$sdk_dir/out" -type f -name 'rexglue*' -perm -u+x 2>/dev/null); do
    tool="$candidate"
    break
  done
fi
if [ -z "$tool" ]; then
  echo "the build produced no executable named rexglue*; what it did produce:" >&2
  find "$build_dir" "$sdk_dir/out" -type f -perm -u+x 2>/dev/null | sed -n 1,10p >&2
  exit 1
fi
tool="$(cd "$(dirname "$tool")" && pwd)/$(basename "$tool")"
echo "tool: $tool"
if [ -n "${GITHUB_ENV:-}" ]; then
  echo "WOS_HOST_TOOL=$tool" >> "$GITHUB_ENV"
fi

echo "--- the tool runs: ---"
"$tool" --help
