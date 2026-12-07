#!/usr/bin/env bash
# Tests scripts/ci/sha256sums.sh: the two shapes it writes, that both verify with sha256sum -c,
# and the two failure modes of the obvious one-liner (a sum file listing itself, a line for "-"
# when a folder has nothing to list).
set -uo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
sums="$here/sha256sums.sh"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

failures=0
# `sha256sum -c` inside a folder: the shape a player verifies a download in.
verifies_in() { (cd "$1" && sha256sum -c SHA256SUMS.txt >/dev/null 2>&1); }
# A pattern that must not appear in a listing (read from standard input).
lacks() { ! grep -q "$1"; }

check() {  # check <description> <condition...>
  local what="$1"; shift
  if "$@"; then
    echo "ok   $what"
  else
    echo "FAIL $what" >&2
    failures=$((failures + 1))
  fi
}

# --- one packaged folder ---
folder="$work/Spiderman-Web-Of-Shadows-Android-ARM64"
mkdir -p "$folder/sub"
printf 'the readme\n' > "$folder/README.txt"
printf 'a binary\n' > "$folder/payload.bin"
printf 'a nested file\n' > "$folder/sub/nested.txt"

out="$("$sums" "$folder")"
check "folder mode: lists the readme" grep -q '  \./README\.txt$' <<<"$out"
check "folder mode: lists files below the top" grep -q '  \./sub/nested\.txt$' <<<"$out"
check "folder mode: does not list itself" lacks 'SHA256SUMS\.txt$' <<<"$out"
check "folder mode: no line for standard input" lacks '  -$' <<<"$out"
check "folder mode: the listing verifies inside the folder" verifies_in "$folder"

# --- a directory of artifact folders, one of which holds nothing but its own sum file ---
artifacts="$work/artifacts"
mkdir -p "$artifacts/One-Android" "$artifacts/Two-Windows" "$artifacts/Three-SHA256SUMS"
printf 'readme one\n' > "$artifacts/One-Android/README.txt"
printf 'readme two\n' > "$artifacts/Two-Windows/README.txt"
printf 'the aggregate listing\n' > "$artifacts/Three-SHA256SUMS/SHA256SUMS.txt"

out="$(cd "$artifacts" && "$sums")"
check "release mode: lists both folders' files" [ "$(wc -l < "$artifacts/SHA256SUMS.txt")" -eq 2 ]
check "release mode: paths are Folder/file" grep -q '  One-Android/README\.txt$' <<<"$out"
check "release mode: no line for standard input" lacks '  -$' <<<"$out"
check "release mode: the listing verifies" verifies_in "$artifacts"

# --- a folder with nothing but a readme still lists it ---
only="$work/only-readme"
mkdir -p "$only" && printf 'just a readme\n' > "$only/README.txt"
out="$("$sums" "$only")"
check "readme-only folder: the readme is listed" grep -q '  \./README\.txt$' <<<"$out"

if [ "$failures" -ne 0 ]; then
  echo "$failures check(s) failed" >&2
  exit 1
fi
echo "sha256sums.sh: all checks passed"
