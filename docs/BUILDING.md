# Building from source

For developers. To play the game you don't need any of this: see
[PLAYING.md](PLAYING.md).

The port is a static recompilation built on
[ps3recomp](https://github.com/sp00nznet/ps3recomp).

**No game data is included or ever committed.** Building needs only the
game's 02.51 executable, which the setup tool takes from Sony's official 02.51
update; no disc needed. Running the build needs your own copy of WipEout HD
Fury (Europe, `BCES00664`) as a decrypted ISO.

## Requirements

Docker (Docker Desktop on Windows, run from Git Bash). Everything else runs in
the dev container (`.devcontainer/`): use it from VS Code ("Reopen in
Container"), or put `tools/dev.sh` in front of each command, as below. Build
trees live in the `hdfury-recomp-build` Docker volume, as `build/<preset>`.

## Getting started

Four steps, all from the repository root. None of them needs the disc.

```sh
git clone --recursive https://github.com/iKadmium/hdfury-recomp
cd hdfury-recomp

# 1. Build the setup tool. It needs no game data, so this configure skips
#    the game itself.
tools/dev.sh cmake --preset linux-x64-debug
tools/dev.sh cmake --build --preset linux-x64-debug --target hdfury-setup

# 2. (Optional) Download the game's four updates from Sony into data/updates
#    (~36 MB, each checked against Sony's SHA-1). Step 3 fetches 02.51 by
#    itself if you skip this; you need all four later to play.
tools/dev.sh build/linux-x64-debug/setup/hdfury-setup updates --dir data/updates

# 3. Extract the game's executable from the 02.51 update: decrypted and
#    checked against the one this port is built from.
tools/dev.sh build/linux-x64-debug/setup/hdfury-setup eboot --dir data/updates --out data/elf/EBOOT.elf
#    or, from a 02.51 package you already have (no network):
#    ... eboot --pkg data/updates/EP9000-BCES00664_00-WHDPATCH25100000-A0251-V0100-PE.pkg --out data/elf/EBOOT.elf

# 4. Build the game. Configuring again finds data/elf/EBOOT.elf and lifts it
#    to C++. The first lift and build take a long time (the release machine,
#    with 64 GB, takes well under an hour). Later builds reuse the lift.
tools/dev.sh cmake --preset linux-x64-debug
tools/dev.sh cmake --build --preset linux-x64-debug         # -> build/linux-x64-debug/game/hdfury
tools/dev.sh cmake --preset windows-x64-debug               # Windows: cross-compiled in the container
tools/dev.sh cmake --build --preset windows-x64-debug       # -> build/windows-x64-debug/game/hdfury.exe
```

Other presets: `*-release` (optimised, with debug info) and `linux-arm64-*`.
Each lifted file needs ~2.3 GB of memory to compile, so only a few compile at
once (`HDFURY_LIFT_JOBS`, default 4). Lower it if the container runs out of
memory.

## Running your build

To *run* the build you also need the game's data from your disc. With the
ISO in `data/`, this makes the repository's `data/` a complete data root
([PLAYING.md](PLAYING.md#where-the-game-files-live)), reusing the updates from
step 2:

```sh
tools/dev.sh build/linux-x64-debug/setup/hdfury-setup install --iso "data/WipEout HD Fury (Europe).iso" --updates data/updates --out data
```

`tools/run-windows.sh` then copies the Windows build out of the volume and runs
it on that data. All the scripts in `tools/` are listed in
[tools/README.md](../tools/README.md).

Useful when developing:

- `PS3RECOMP_VK_WINDOW=0` runs headless: no window, no menus. When the game
  data is incomplete it says where it looked and what each place lacked,
  instead of opening first run.
- `HDFURY_LAUNCHER=0` starts straight in the game.
- `hdfury-menus --first-run <dir>` runs the first-run screens alone.
- `hdfury <EBOOT.elf> [disc root] [hdd0 root]`, the older command line, still
  works (`tools/run-windows.sh` and the ARM64 driver use it).

## Releases

Releases are built the same way as steps 1-4, without a disc
(`tools/build-release.sh`): [RELEASING.md](RELEASING.md).

## More for developers

| Document | About |
|---|---|
| [PLAN.md](PLAN.md) | Decisions, progress and what's next |
| [RENDERER.md](RENDERER.md) | The native Vulkan renderer |
| [SPU_JOBS.md](SPU_JOBS.md) | How the PS3's SPU work runs on ordinary CPU threads |
| [MENUS.md](MENUS.md) | The launcher and settings: the spec |
| [RELEASING.md](RELEASING.md) | Making a release |
| [tools/README.md](../tools/README.md) | The scripts |
