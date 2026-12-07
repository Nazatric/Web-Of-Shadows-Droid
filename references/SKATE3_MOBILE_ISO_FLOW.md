# Skate 3 Mobile: how a static recompilation port takes the player's ISO

Researched 2026-12-01 from <https://github.com/Buku313/Skate3-Mobile> (and its README, releases and
`android/` sources), because it is the closest thing to what this project wants to be: an Xbox 360
game running as native ARM64 code on Android through static recompilation, on **the same ReXGlue
SDK this port uses**, distributed as one APK that asks the player for their own disc image.

The repository has **no license**, so nothing below is copied into this project: it is a design
reference, and `android/app/src/main/java/io/github/nazatric/wos/{LauncherActivity,XboxIsoExtractor}.java`
are written from the format and the flow, with attribution here.

## 1. What it is

| | |
|---|---|
| Game | Skate 3 (Xbox 360), statically recompiled |
| Method | `rexglue codegen` translates the guest PowerPC functions to C++ on a host; Android clang compiles them as ARM64 libraries with the rexglue runtime. "This is not an Xbox 360 emulator." |
| Origin | A fork of Alex McHugh's Skate3Recomp (upstream history and authorship preserved); the fork adds the Android ARM64 port, SDL integration, a handheld graphics profile, touch controls |
| Rendering | The upstream project's native Vulkan renderer (runtime hooks rebuild the scene), not the original GPU pipeline |
| Android plumbing | SDL3 for window, physical controllers and audio; libadrenotools for optional custom GPU drivers; FFmpeg |
| Distribution | A signed APK on GitHub Releases, plus an in-app update check that verifies the next APK by SHA-256 |
| Requirements | Android 13+, ARM64 (ARMv8.2 with FP16 and dot product), Vulkan, ~8 GiB free **after** the ISO is already on the device (~15 GiB peak if the ISO is also copied to internal storage) |

## 2. The flow a player goes through

1. Install the APK and open it. A **launcher** (its own activity, not the game) shows one primary
   button: **Select My Skate 3 ISO**.
2. The button opens **Android's system file picker** (`ACTION_OPEN_DOCUMENT`, any MIME type,
   `CATEGORY_OPENABLE`, read permission on the returned URI). The ISO is read where it lies -
   Downloads, an SD card, a USB drive - and "is never modified or uploaded".
3. The app **extracts** the disc into its own storage (about 6.0 GiB for Skate 3) while the player
   keeps the app open, showing progress and the file being written.
4. It **verifies** the executables it extracted against the supported builds with SHA-256, then
   installs the exact Title Update 3 payload (1.7 MiB, downloaded and verified, or picked by hand).
5. The button becomes **Play Skate 3**, which starts the SDL activity. Every later launch goes
   straight to it; the ISO can be deleted.

The game's **code** is in the APK, compiled at build time from the author's own dump. The player's
ISO supplies the **data**, and its executable has to be the build the code was compiled from - which
is what the SHA-256 check enforces. That is also why such a port cannot "run any ISO": the code is
not translated on the phone.

## 3. How the disc image is read

The image is XDVDFS (also called GDFX), the Xbox 360's disc format, as implemented there:

- 2048 byte sectors; every offset in the metadata is a sector number.
- A **volume descriptor** 32 sectors into the *game partition*: the 20 byte signature
  `MICROSOFT*XBOX*MEDIA`, then the root directory's sector and its size (32 bit little endian).
- The game partition starts at different offsets depending on the layout, because a video partition
  of varying size precedes it. The candidate offsets probed there are
  `0x00000000` (a bare image), `0x0000FB20`, `0x00020600`, `0x02080000`, `0x0FD90000`.
- **Directory entries**: a 14 byte header - left sibling offset and right sibling offset (16 bit,
  in units of 4 bytes, addressing entries in the same directory's table), the file's sector, its
  length, the attributes (bit `0x10` = directory), the name length - followed by the name.
  A directory entry's sector is where that directory's own table starts, with its size in the length
  field; a file's sector is where its bytes start.
- Traversal is a worklist over the tree, with a cap on the entries visited, bounds checks of every
  file against the image's size, and rejection of names or paths that could escape the target
  folder (`/`, `\`, `.`, `..`).
- Reading uses positional reads on a `FileChannel` obtained from the picker's file descriptor, so
  nothing is copied first; a provider that cannot serve a positional read gets a message telling the
  player to copy the ISO to local or USB storage.

## 4. How the extracted game is kept and found

- Extracted into app-owned storage (`getExternalFilesDir(null)/game`), written into a **staging
  folder first and moved into place** when complete, so an interrupted extraction never looks like an
  installed game. A setup log is written beside it.
- Readiness is "the folder holds `default.xex`". An older install in shared storage
  (`/sdcard/skate3`) is still honoured when the app has All files access; the ISO flow itself needs
  no permission.
- The native side learns the folders from **environment variables set in Java** by the SDL activity
  (`internal files dir`, `native library dir`), and a native in-app install wizard covers the desktop
  builds, where a file dialog can be used instead.

## 5. What this port takes, and what it does differently

Taken (design, re-implemented):

| There | Here |
|---|---|
| A launcher activity, then the SDL activity | `LauncherActivity` (the LAUNCHER entry) starts `MainActivity` when the game is in place |
| SAF picker, image read in place | the same, through `ParcelFileDescriptor.getFileChannel()` |
| XDVDFS reading with the offsets above | `XboxIsoExtractor`, in plain Java so a host JVM test can build images and read them back |
| Staging folder, then a move into place | `game-partial` → `game` inside `getFilesDir()` |
| SHA-256 of the executables against the supported builds | the CI writes the hash of the `default.xex` it recompiled into an asset; the launcher compares |
| A build state that tells the player what is missing | a build without the game says so and keeps Play disabled |

Not taken: the Title Update download and install (out of scope here), bundled mods, the in-app
updater and bug reporter, custom GPU driver import, the desktop install wizard, the legacy shared
storage folder as a *primary* location (here it is only a fallback, and the only path that needs the
shared storage permission).

## 6. Numbers worth remembering when planning a device

- ~6.0 GiB extracted for Skate 3; *Web of Shadows*' disc is of the same generation, so several GiB
  are to be expected. The launcher checks the free space against the image's total before copying.
- The extraction is bounded by storage speed, not by the reader: a 4 MiB copy buffer is what the
  reference uses, and what this port uses.
- The reference's first verified device is a handheld (Anbernic RG406V, Unisoc T820, Mali-G57); it
  notes newer Snapdragon/Adreno devices as untested candidates. Performance work there is a
  handheld graphics profile (lower internal resolution, reduced draw distance), which is a tuning
  task for this port too once a title build exists (WOS-VER-05).
