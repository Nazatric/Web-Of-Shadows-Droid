#!/usr/bin/env bash
# Tests scripts/fetch-game.sh without a release and without the game: a synthetic dump is archived
# and encrypted with the command BUILDING.md documents, `gh release download` is replaced by a stub
# that hands the archive over, and the script has to decrypt, extract and report.
#
#   1. default.xex at the archive's root         -> game: present, the files intact
#   2. default.xex one folder deep               -> game: present, the folder flattened
#   3. the wrong key                             -> failure, and no partial game/ tree
#   4. a missing WOS_GAME_* secret               -> failure before anything is touched
#
# What this cannot cover is the download itself (a real release asset). Prints one line per case.
set -uo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

# A stand-in for `gh release download <tag> --pattern <asset> --dir <dir>`.
mkdir -p "$work/bin"
cat > "$work/bin/gh" <<'STUB'
#!/usr/bin/env bash
set -euo pipefail
dir="" pattern=""
while [ $# -gt 0 ]; do
  case "$1" in
    --dir) dir="$2"; shift 2 ;;
    --pattern) pattern="$2"; shift 2 ;;
    *) shift ;;
  esac
done
cp "$WOS_TEST_ARCHIVE_DIR/$pattern" "$dir/$pattern"
STUB
chmod +x "$work/bin/gh"

# The script resolves paths against its own location, so it runs from a scratch copy of the tree.
mkdir -p "$work/tree/scripts"
cp "$root/scripts/fetch-game.sh" "$work/tree/scripts/"
chmod +x "$work/tree/scripts/fetch-game.sh"

archive_dir="$work/archives"
mkdir -p "$archive_dir"
export WOS_TEST_ARCHIVE_DIR="$archive_dir"

failures=0
make_archive() {  # make_archive <layout: root|nested> <key>
  local layout="$1" key="$2"
  rm -rf "$archive_dir" && mkdir -p "$archive_dir/dump/data"
  printf 'XEX2 synthetic executable: not a real game file\n' > "$archive_dir/dump/default.xex"
  printf 'synthetic data\n' > "$archive_dir/dump/data/synthetic.pak"
  local source="$archive_dir/dump"
  if [ "$layout" = nested ]; then
    mkdir -p "$archive_dir/outer"
    mv "$source" "$archive_dir/outer/WoS"
    source="$archive_dir/outer/WoS"
  fi
  tar cf - -C "$source" . | openssl enc -aes-256-cbc -pbkdf2 -iter 200000 -salt \
    -out "$archive_dir/wos-game.tar.enc" -pass "pass:$key"
}

run_case() {  # run_case <name> <layout> <key> ; sets status/out
  local layout="$1" key="$2"
  make_archive "$layout" "$key"
  rm -rf "$work/tree/game"
  status=0
  out="$(cd "$work/tree" && WOS_GAME_RELEASE=game-v1 WOS_GAME_ASSET=wos-game.tar.enc \
    WOS_GAME_KEY="$key" PATH="$work/bin:$PATH" scripts/fetch-game.sh 2>&1)" || status=$?
}

check() {  # check <description> <condition...>
  local what="$1"; shift
  if "$@"; then
    echo "ok   $what"
  else
    echo "FAIL $what" >&2
    failures=$((failures + 1))
  fi
}

run_case root right-key
check "root layout: exit 0" [ "$status" -eq 0 ]
check "root layout: reports game: present" grep -qx "game: present" <<<"$out"
check "root layout: default.xex is byte identical" \
  cmp -s "$work/tree/game/default.xex" <(printf 'XEX2 synthetic executable: not a real game file\n')
check "root layout: the dump's other files come too" [ -f "$work/tree/game/data/synthetic.pak" ]

run_case nested right-key
check "nested layout: exit 0" [ "$status" -eq 0 ]
check "nested layout: reports game: present" grep -qx "game: present" <<<"$out"
check "nested layout: the folder is flattened" [ -f "$work/tree/game/default.xex" ]
check "nested layout: siblings move with it" [ -f "$work/tree/game/data/synthetic.pak" ]

# The script reports success at once when game/default.xex is already there, so the tree is clean
# before each of the two failure cases.
run_case root right-key
rm -rf "$work/tree/game"
status=0
out="$(cd "$work/tree" && WOS_GAME_RELEASE=game-v1 WOS_GAME_ASSET=wos-game.tar.enc \
  WOS_GAME_KEY=wrong-key PATH="$work/bin:$PATH" scripts/fetch-game.sh 2>&1)" || status=$?
check "wrong key: fails" [ "$status" -ne 0 ]
check "wrong key: leaves no partial game/ tree" [ ! -e "$work/tree/game/default.xex" ]

rm -rf "$work/tree/game"
status=0
out="$(cd "$work/tree" && WOS_GAME_ASSET=wos-game.tar.enc WOS_GAME_KEY=k \
  PATH="$work/bin:$PATH" scripts/fetch-game.sh 2>&1)" || status=$?
check "missing WOS_GAME_RELEASE: fails" [ "$status" -ne 0 ]

if [ "$failures" -ne 0 ]; then
  echo "$failures check(s) failed" >&2
  exit 1
fi
echo "fetch-game.sh: all checks passed"
