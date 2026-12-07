#!/usr/bin/env bash
# Fetches the encrypted game archive from a release of this repository, decrypts it into game/ and
# reports whether game/default.xex is present. Used by the CI; nothing is uploaded anywhere.
#
# Secrets (repository): WOS_GAME_RELEASE (the tag that holds the asset), WOS_GAME_ASSET (the file
# name), WOS_GAME_KEY (the openssl passphrase). BUILDING.md shows how to make the archive:
#   tar cf - -C /path/to/game/dump . | openssl enc -aes-256-cbc -pbkdf2 -iter 200000 -salt \
#       -out wos-game.tar.enc -pass pass:KEY
#
# Prints "game: present" or "game: absent" as its last line and exits 0 either way; a corrupt
# archive is an error.
set -euo pipefail

cd "$(dirname "$0")/.."

present() { echo "game: $1"; }
absent() {
  rm -rf game
  present absent
  exit 0
}

: "${WOS_GAME_RELEASE:?}" "${WOS_GAME_ASSET:?}" "${WOS_GAME_KEY:?}"

if [ -f game/default.xex ]; then
  echo "game/default.xex is already in the tree"
  present present
  exit 0
fi

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

echo "Downloading $WOS_GAME_ASSET from release $WOS_GAME_RELEASE"
gh release download "$WOS_GAME_RELEASE" --pattern "$WOS_GAME_ASSET" --dir "$work"

export WOS_GAME_KEY
openssl enc -d -aes-256-cbc -pbkdf2 -iter 200000 -salt -in "$work/$WOS_GAME_ASSET" \
  -out "$work/game.tar" -pass env:WOS_GAME_KEY
unset WOS_GAME_KEY

mkdir -p game
tar -xf "$work/game.tar" -C game

# The archive holds the dump's files; accept either default.xex at the root or one folder deep.
if [ ! -f game/default.xex ]; then
  for candidate in game/*/default.xex; do
    if [ -f "$candidate" ]; then
      echo "Moving $(dirname "$candidate") to game/"
      find "$(dirname "$candidate")" -mindepth 1 -maxdepth 1 -exec mv -t game/ {} +
      break
    fi
  done
fi

if [ ! -f game/default.xex ]; then
  echo "The archive has no default.xex" >&2
  exit 1
fi
present present
