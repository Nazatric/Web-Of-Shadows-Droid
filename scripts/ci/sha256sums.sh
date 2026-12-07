#!/usr/bin/env bash
# Writes the SHA-256 sums of a packaged folder, in one of two shapes:
#
#   sha256sums.sh <folder>    sums of every file below <folder> into <folder>/SHA256SUMS.txt, with
#                             ./file paths, so `sha256sum -c SHA256SUMS.txt` works inside it
#   sha256sums.sh             in a directory of artifact folders: sums of every file below every
#                             folder into ./SHA256SUMS.txt, with Folder/file paths, so one listing
#                             covers a whole release
#
# Two things this has to get right, both of which the plain one-liner gets wrong: the sum file is
# created before find runs, so it must be excluded by name rather than by timing, and a folder with
# nothing to list must not make xargs hash standard input (that is where a line for "-" comes from).
set -euo pipefail

if [ "$#" -gt 1 ]; then
  echo "usage: $0 [<folder>]" >&2
  exit 2
fi

if [ "$#" -eq 1 ]; then
  if [ ! -d "$1" ]; then
    echo "no such folder: $1" >&2
    exit 1
  fi
  cd "$1"
  find . -type f ! -name SHA256SUMS.txt -print0 | sort -z | xargs -0 -r sha256sum > SHA256SUMS.txt
  cat SHA256SUMS.txt
  exit 0
fi

: > SHA256SUMS.txt
for dir in */; do
  [ -d "$dir" ] || continue
  find "$dir" -type f ! -name SHA256SUMS.txt -print0 | sort -z | xargs -0 -r sha256sum >> SHA256SUMS.txt
done
cat SHA256SUMS.txt
