#!/usr/bin/env bash
# Applies the ReXGlue SDK patch series (patches/rexglue-sdk) to third_party/rexglue-sdk, in order.
# Idempotent: a patch whose reverse applies cleanly is skipped. The builds call this before configure.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="$ROOT/third_party/rexglue-sdk"
OUT="$ROOT/patches/rexglue-sdk"
PINNED="$(cat "$OUT/PINNED_COMMIT")"

if [ ! -e "$SDK/CMakeLists.txt" ]; then
  echo "third_party/rexglue-sdk is not checked out: git submodule update --init third_party/rexglue-sdk" >&2
  exit 1
fi

actual="$(git -C "$SDK" rev-parse HEAD)"
if [ "$actual" != "$PINNED" ]; then
  echo "third_party/rexglue-sdk is at $actual, the series targets $PINNED (see patches/rexglue-sdk/PINNED_COMMIT)" >&2
  exit 1
fi

applied=0
skipped=0
for patch in "$OUT"/[0-9][0-9][0-9][0-9]-*.patch; do
  if git -C "$SDK" apply --check --reverse "$patch" >/dev/null 2>&1; then
    skipped=$((skipped + 1))
    continue
  fi
  git -C "$SDK" apply --check "$patch"
  git -C "$SDK" apply "$patch"
  applied=$((applied + 1))
  echo "applied $(basename "$patch")"
done
echo "ReXGlue SDK patches: $applied applied, $skipped already present"
