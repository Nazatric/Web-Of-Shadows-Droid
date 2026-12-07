# Game files

Put the Xbox 360 version's files here, with `default.xex` at the top level:

```
game/
  default.xex          <- Spider-Man: Web of Shadows (Xbox 360), Title ID 41560815
  <the rest of the disc's files and folders>
```

How the executable reaches a build:

- Locally: put it here. The folder is ignored by git (`.gitignore`), so a local copy is never
  committed by accident; a local build recompiles it in place.
- On GitHub: either the owner adds `default.xex` to the repository (the CI then finds it in the
  checkout), or they upload an encrypted archive as a release asset and set the `WOS_GAME_*`
  secrets (BUILDING.md, "Providing the game files to CI"). Only the executable is needed to build:
  the game's data comes from the player's own ISO, extracted on the device.

On Android the player's ISO is extracted into `Internal storage/WOB/game` on the device, next to
`WOB/LOGS/` (BUILDING.md).
