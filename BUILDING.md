# Building

Two outcomes are possible from the same tree:

1. **With the title linked** (needs the Xbox 360 executable): `Spiderman-Web-Of-Shadows.exe` on
   Windows x64 and `Spiderman-Web-Of-Shadows-Android-ARM64.apk` on Android arm64.
2. **Port code only** (no executable): the SDK and this repository's sources compile and link for
   each target, which verifies everything except the title. This is what CI does when the
   `WOS_GAME_*` secrets are not set.

The recompiled code comes from `default.xex` of Spider-Man: Web of Shadows (Xbox 360, Title ID
41560815). Place the game's files in `game/` (`game/default.xex` at the top level). Nothing under
`game/` is committed (`game/README.md`).

## Prerequisites

See `references/TOOLS_AND_DEPENDENCIES.md`. In short:

- **Common**: git, CMake ≥ 3.25, Ninja, the SDK submodules
  (`git submodule update --init --recursive third_party/rexglue-sdk`).
- **Windows**: LLVM 22 (`clang`, `clang++`, MSVC ABI; VS 2022 Build Tools provide the headers and
  libraries), Ninja.
- **Linux**: clang-20, lld-20, g++-13/libstdc++-13-dev, gtk3/x11/xcb/xss/wayland/xkbcommon/libdecor,
  asound/pulse/pipewire development packages.
- **Android**: JDK 17, Android SDK with NDK **30.0.16248370** (r30, Clang 21), CMake 3.31.6,
  platform 34, build-tools 34.0.0, Gradle 8.14 (or Android Studio), and a Linux/Windows/macOS host
  build of the `rexglue` tool for the codegen step (cross builds cannot run the target's tool).

## Step 0 — check out and patch the SDK

```sh
git clone https://github.com/Nazatric/Web-of-shadows-android.git
cd Web-of-shadows-android
git submodule update --init --recursive third_party/rexglue-sdk   # large: SDL3, FFmpeg, glslang…
scripts/apply-sdk-patches.sh                                      # idempotent
```

`apply-sdk-patches.sh` refuses to run on any SDK commit other than
`patches/rexglue-sdk/PINNED_COMMIT`.

## Step 1 — codegen (needs `game/default.xex`)

`rexglue` is built as part of the SDK. On Windows and Linux (native builds) the project's CMake
runs it for you during the first build, so this step is only needed to see codegen's output on
its own or for the Android cross build:

```sh
# Windows (after "Step 2 — Windows" configured once, the tool is at out/build/windows-x64/bin/rexglue.exe)
# Linux:
cmake -S third_party/rexglue-sdk -B out/host-tool -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DREXGLUE_BUILD_TESTS=OFF -DREXGLUE_ENABLE_TRACY=OFF \
      -DCMAKE_C_COMPILER=clang-20 -DCMAKE_CXX_COMPILER=clang++-20 \
      -DREXGLUE_GCC_INSTALL_DIR="/usr/lib/gcc/$(g++-13 -dumpmachine)/13"
cmake --build out/host-tool --target rexglue
export WOS_HOST_TOOL="$PWD/$(find out/host-tool -type f -name rexglue | head -n1)"

"$WOS_HOST_TOOL" codegen wos_manifest.toml          # reads game/default.xex, writes generated/wos/
```

The output (`generated/wos/wos_init.h`, `wos_funcs.h`, `sources.cmake`, partitioned sources) is
git-ignored. If codegen reports functions it cannot resolve, declare them in
`wos_manifest.toml` under `[entrypoint.functions]` (`0xADDRESS = { size = 0x… }`) and rerun; the
runtime handler in `src/hooks/unresolved.cpp` names any that slip through at run time.

## Step 2 — Windows x64

```sh
cmake --preset windows-x64            # clang + Ninja, RelWithDebInfo, SDK in tree
cmake --build --preset windows-x64 --target wos
```

Result: `out/build/windows-x64/bin/Spiderman-Web-Of-Shadows.exe` with the SDK runtime and module
DLLs, SDL3 and the GPU driver next to it (`rexglue_setup_target` stages them). Copy the game's
files into `out/build/windows-x64/bin/game/` (or set `title.game_root` in `wos.toml`) and run.

## Step 3 — Linux x64 (development host; not a shipped target)

```sh
cmake --preset linux-x64
cmake --build --preset linux-x64 --target wos
```

## Step 4 — Android arm64 APK

```sh
export WOS_HOST_TOOL=/abs/path/to/rexglue          # from Step 1
cd android
gradle :app:assembleRelease                        # or Android Studio: open android/
# → android/app/build/outputs/apk/release/app-release.apk
```

Without `WOS_HOST_TOOL` or `generated/wos/wos_init.h`, `android/app/build.gradle` configures the
native build with `WOS_BUILD_TITLE=OFF`, which compiles the port sources for arm64 but produces
no `libmain.so`; there is then nothing to run. Signing: the release build uses the debug key
unless `WOS_KEYSTORE_FILE`, `WOS_KEYSTORE_PASSWORD`, `WOS_KEY_ALIAS` and `WOS_KEY_PASSWORD` are
set (CI maps `ANDROID_KEYSTORE_BASE64` to the file and accepts `KEYSTORE_PASSWORD`/`KEY_ALIAS`/
`KEY_PASSWORD`; the alias defaults to `release` and the key password to the keystore password).
When the CI has the game, it also
writes the SHA-256 of the `default.xex` it recompiled into `android/app/src/main/assets/wos-expected-xex.sha256`
(git-ignored; a hash, never the executable), which the launcher compares the player's disc against.

Install: `adb install -r app-release.apk`, open the app, grant "All files access" when it asks
(Android 11+; it makes `Internal storage/WOB/`), and choose the ISO of your own copy in the file
picker; it is extracted into `WOB/game` (about 8 GiB free) and the button becomes Play. Every run
signs with a fresh debug key unless the `ANDROID_KEYSTORE_*` secrets are set, so an update from
another run does not install over the previous APK: uninstall first, and pick the ISO again.
`gradle :app:assembleDebug` builds the debuggable variant the CI offers beside it. The game's log,
`launcher.log` and `logcat.txt` are in `WOB/LOGS/`; with a PC, `adb pull /sdcard/WOB/LOGS` gets
them. The config file is `WOB/wos.toml`.

### The disc image reader's tests

```sh
cd android && gradle :app:testDebugUnitTest
```

`android/app/src/test/java/io/github/nazatric/wos/XboxIsoExtractorTest.java` builds Xbox disc
images of its own - at a known layout's game partition offset, at one no tool is known for (so the
descriptor scan is covered), without an executable, with a name that would climb out of the game
folder, and truncated inside its directory - and checks that what the reader extracts is byte for
byte what went in, and that each bad image is refused with the reason. It runs on the host JVM, so
it needs no device and no game; the Android CI job runs it before packaging.
```sh
cmake -S . -B out/tests -G Ninja -DWOS_BUILD_TESTS=ON -DWOS_TOUCH_TESTS_ONLY=ON   # no SDK needed
cmake --build out/tests && ctest --test-dir out/tests --output-on-failure
```

The touch model is standard C++23; `-DWOS_TOUCH_TESTS_ONLY=ON` skips the SDK so this runs on any
host with a C++23 compiler (g++ 12 works locally).

On a Linux **arm64** host with the SDK submodule checked out and the patches applied
(`scripts/apply-sdk-patches.sh`), add `-DREXSDK_DIR=third_party/rexglue-sdk` to the configure
line: `wos_fiber_ucontext_test` then builds and runs the arm64 fiber context switch of patch 0007
(`tests/fiber_ucontext_test.cpp`). The CI's "Fiber switch tests (arm64 Linux)" job does exactly
this on `ubuntu-24.04-arm`; the job's log carries the result when no arm64 host is at hand.

`scripts/ci/test-fetch-game.sh` exercises `scripts/fetch-game.sh` without a release and without
the game: a synthetic dump is archived and encrypted with the command below, `gh release download`
is replaced by a stub, and the script has to decrypt, extract and report for both archive layouts,
and fail on a wrong key or a missing secret. The CI's tests job runs it; the download itself needs
a real release asset.

`scripts/ci/sha256sums.sh` writes the SHA-256 listings: of one packaged folder (into its own
`SHA256SUMS.txt`, `./file` paths) or of every artifact folder at once (`Folder/file` paths,
the listing a release carries). `scripts/ci/test-sha256sums.sh` checks both shapes, that they
verify with `sha256sum -c`, and that a listing neither includes itself nor gains a line for
standard input when a folder has nothing to list; the tests job runs it.

## CI (GitHub Actions)

`.github/workflows/build.yml` runs on every push, pull request, `v*` tag and manual dispatch:

| Job | Runner | Does |
|---|---|---|
| Touch model tests | ubuntu-24.04 | builds and runs `tests/touch_test.cpp` |
| Fiber switch tests (arm64 Linux) | ubuntu-24.04-arm | the touch model tests, plus `tests/fiber_ucontext_test.cpp` on the arm64 fiber switch of SDK patch 0007 (the patched SDK sources) |
| Host codegen tool (Linux x64) | ubuntu-24.04 | `scripts/ci/build-host-tool.sh`: clang 20 from apt.llvm.org, the SDK's host dependencies, the `rexglue` target, then the tool's `--help` — the recipe the Android job uses for codegen, run on every push so it is known to work before a title build needs it |
| Android arm64 APK | ubuntu-24.04 | NDK r30 via sdkmanager; with the game: the host `rexglue` (`scripts/ci/build-host-tool.sh`), codegen, `gradle :app:assembleRelease`; without: compiles the whole SDK and the port sources for arm64 with the NDK toolchain, then the Gradle shell (`WOS_BUILD_TITLE=OFF`: AGP, SDL's Java classes, manifest, resources, the NDK-driven CMake build; its APK has no `libmain.so` and is not packaged) |
| Windows x64 EXE | windows-latest | LLVM 22.1.8, Ninja; with the game: the `windows-x64` preset builds the EXE; without: the `port-code-only` preset compiles the whole SDK and the port sources |
| Checksums | ubuntu-24.04 | `SHA256SUMS.txt` over every packaged file, also in the job summary |
| Release | ubuntu-24.04, tags `v*` | zips of `Spiderman-Web-Of-Shadows-Android-ARM64/` and `Spiderman-Web-Of-Shadows-Windows-x64/` + checksums attached to the GitHub release |

Artifacts: `Spiderman-Web-Of-Shadows-Android-ARM64`, `Spiderman-Web-Of-Shadows-Windows-x64`,
`Spiderman-Web-Of-Shadows-SHA256SUMS`.

### Secrets

| Secret | Purpose |
|---|---|
| `ANDROID_KEYSTORE_BASE64` | PKCS12/JKS keystore, base64 (`base64 -w0 wos.keystore`) |
| `KEYSTORE_PASSWORD` (or `ANDROID_KEYSTORE_PASSWORD`) | keystore password — a release build needs this one |
| `KEY_ALIAS` (or `ANDROID_KEY_ALIAS`) | key alias; defaults to `release` |
| `KEY_PASSWORD` (or `ANDROID_KEY_PASSWORD`) | key password; defaults to the keystore password |
| `WOS_GAME_RELEASE` | tag of the release that holds the encrypted game archive (e.g. `game-v1`) |
| `WOS_GAME_ASSET` | the archive's file name (e.g. `wos-game.tar.enc`) |
| `WOS_GAME_KEY` | the passphrase the archive was encrypted with |

Without the keystore **and** its password the APK is signed with the debug key (installable, not for
distribution); a keystore alone is not used, because Gradle would fail in `:app:packageRelease`
reading the key. Without the game secrets the jobs build the port code only and say so in the
summary.

`android/app/build.gradle` already accepts both spellings, but the workflow's `env:` block still
passes only `secrets.ANDROID_*`. `docs/ci-release-signing.patch` is that one-step update; apply it
with the GitHub web editor, or with a token that has the `workflow` scope
(`gh auth refresh -s workflow && git apply docs/ci-release-signing.patch`). Until then, name the
secrets `ANDROID_KEYSTORE_PASSWORD` / `ANDROID_KEY_ALIAS` / `ANDROID_KEY_PASSWORD` so the existing
workflow finds them.

### Providing the executable to CI (owner only)

Two ways. The simple one: add `game/default.xex` to the repository (the owner did, `722efe0`); the jobs
find it in the checkout and build the title on every run. Only the executable is needed - the game's
data comes from each player's own ISO on the phone. The other keeps the executable out of the tree: an
encrypted tar as a release asset, plus the three `WOS_GAME_*` secrets.

```sh
cd /path/to/wos-dump            # contains default.xex and the game's data files
tar cf - . | openssl enc -aes-256-cbc -pbkdf2 -iter 200000 -salt -out wos-game.tar.enc -pass pass:KEY
gh release create game-v1 --title "Game archive v1" --notes "encrypted title dump for CI"
gh release upload game-v1 wos-game.tar.enc
# then set WOS_GAME_RELEASE=game-v1, WOS_GAME_ASSET=wos-game.tar.enc, WOS_GAME_KEY=KEY
```

`scripts/fetch-game.sh` downloads it with `gh release download`, decrypts with the same
parameters, unpacks into `game/`, and accepts `default.xex` at the root or one folder deep.

## Regenerating the SDK patches

After editing `scripts/sdk_patches/edit_sdk.py`:

```sh
scripts/sdk_patches/regenerate.sh     # diffs a clean v0.12.0 checkout after each function
scripts/apply-sdk-patches.sh          # re-apply in your tree
```
