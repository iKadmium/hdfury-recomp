# hdfury-recomp

A static recomp of Wipeout HD / Fury. WIP. Licensed under the GNU GPL v3 (LICENSE).

Built on [ps3recomp](https://github.com/sp00nznet/ps3recomp), with much help
from others: see [Credits](#credits). [docs/PLAN.md](docs/PLAN.md) has
decisions and progress.

**No game data is included or ever committed.** Building needs only the
game's 02.51 executable, which the setup tool takes from Sony's official 02.51
update; no disc needed. Playing needs your own copy of WipEout HD Fury
(Europe, `BCES00664`) as a decrypted ISO.

## Requirements

Docker (Docker Desktop on Windows, run from Git Bash). Everything else runs in
the dev container (`.devcontainer/`): use it from VS Code ("Reopen in
Container"), or put `tools/dev.sh` in front of each command, as below. Build
trees live in the `hdfury-recomp-build` Docker volume, as `build/<preset>`.

## Getting started (development)

Four steps, all from the repository root. None of them needs the disc.

```sh
git clone --recursive <this repo>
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

To *run* the build you also need the game's data from your disc. With the
ISO in `data/`, this makes the repository's `data/` a complete data root
(what `tools/run-windows.sh` uses), reusing the updates from step 2:

```sh
tools/dev.sh build/linux-x64-debug/setup/hdfury-setup install --iso "data/WipEout HD Fury (Europe).iso" --updates data/updates --out data
```

The scripts in `tools/` are listed in [tools/README.md](tools/README.md).

## Setting up the game files

`hdfury-setup` (`setup/`; no Docker needed to run it) turns your disc image
and the game's four official updates (02.10, 02.30, 02.50, 02.51) into a data
root (see "Running"). It can fetch the updates from Sony's update server
itself, or use packages you already have (e.g. step 2 above):

```sh
hdfury-setup install --iso "WipEout HD Fury (Europe).iso" --download
hdfury-setup install --iso "WipEout HD Fury (Europe).iso" --updates data/updates
```

It checks the disc is BCES00664 and that all four updates are there, copies
the disc (2 GB), installs the updates in order, and decrypts the 02.51
executable, checked against the one this port was built from. `--out <dir>`
picks where; the default is the per-user data directory the game looks in.

Releases are built the same way as steps 1-4, without a disc
(`tools/build-release.sh`, docs/RELEASING.md).

## Running

The game reads its files from a *data root*: the layout `hdfury-setup install`
writes (with `--out data`, the repository's `data/` is one).

```
<data root>/elf/EBOOT.elf             the decrypted 02.51 executable
<data root>/extracted/disc/PS3_GAME/  the disc's contents
<data root>/hdd0/game/BCES00664/      the installed 02.51 patch (saves go in hdd0/ too)
```

`hdfury <data root>` uses that one. With no arguments it looks, in order, in:

1. `$HDFURY_DATA`;
2. `data/` next to the executable (a portable install), or next to the
   AppImage file when run from one;
3. the per-user data directory: `%LOCALAPPDATA%\hdfury-recomp` on Windows,
   `$XDG_DATA_HOME/hdfury-recomp` (default `~/.local/share/hdfury-recomp`)
   elsewhere.

If none is complete, the game opens on **first run**: choose your disc image,
let it download the updates (or point it at a folder of them), and it
installs everything into `$HDFURY_DATA`, or the per-user data directory
when that is not set, then starts. Headless (`PS3RECOMP_VK_WINDOW=0`) it
says where it looked and what each lacked instead. The menus alone run it
with `hdfury-menus --first-run <dir>`. The older
form, `hdfury <EBOOT.elf> [disc root] [hdd0 root]`, still works
(`tools/run-windows.sh` and the ARM64 driver use it).

### Menus

The game opens on a launcher (Play, Quit). In the game, **Select** opens
the menu over it (Esc on a keyboard): the game pauses, its sound is muted,
and B, Select or Start resume. Select is the menu's alone; the game never
sees it. F11 or Alt+Enter switches fullscreen. `HDFURY_LAUNCHER=0` starts
straight in the game; `PS3RECOMP_VK_WINDOW=0` runs headless (no window,
no menus). The design and plans: [docs/MENUS.md](docs/MENUS.md).

On handhelds whose controls go through InputPlumber (the Odin on Armada
OS), the controller is found with or without Steam running.


### Settings

Settings (in the launcher, and from the Select menu in the game): Display
(resolution, aspect ratio, display mode with a 10 s "Keep this display mode?", edge
smoothing), Controls (vibration, button prompts, swap confirm and back),
Audio (volume), Saves (the save folder) and General (skip intro, start in
the launcher or the game). They are saved as they change, in `settings.ini`:
`%APPDATA%\hdfury-recomp` on Windows, `$XDG_CONFIG_HOME/hdfury-recomp`
(default `~/.config/hdfury-recomp`) elsewhere; `HDFURY_CONFIG_DIR` picks
another folder. A file that cannot be read is set aside as
`settings.ini.bad` and the defaults used. Environment variables still win
over the file (`HDFURY_RESOLUTION`, `HDFURY_ASPECT`, `HDFURY_AA`, `HDFURY_SKIP_INTRO`,
`HDFURY_LAUNCHER`, `PS3RECOMP_FULLSCREEN`).
### Saves

Saves and trophies live in their own folder, apart from the game data, so a
sync tool (Syncthing, OneDrive, ...) can be pointed at just them:

- Windows: `Saved Games\hdfury-recomp` (in your user folder)
- Linux: `$XDG_DATA_HOME/hdfury-recomp/saves` (default `~/.local/share/hdfury-recomp/saves`)
- `HDFURY_SAVES=<dir>` picks another; Android will let you choose the folder.

Each save is a directory in it (`BCES00664-AUTO-`, ...), trophies in
`trophies/`. Saves a build before this one wrote under `gamedata/` in the
working directory are copied in the first time the folder is empty.

## Credits

This port stands on other people's work. Thank you to:

- **Studio Liverpool**, who made WipEout HD and Fury. This project is not made
  or endorsed by Sony, and has none of the game's data in it.
- **[ps3recomp](https://github.com/sp00nznet/ps3recomp)** by Ned Heller and its
  contributors: the toolkit that turns a PS3 game into native code, and the
  runtime under this one. Our changes to it are in
  [patches/ps3recomp](patches/ps3recomp), for anyone who can use them.
- **[RPCS3](https://rpcs3.net)**, the PS3 emulator. None of its code is here,
  but it is how we check what the game should look and sound like.

Then there is the management:

- **Jesse Higginson**, Chief AI Wrangler. Directs the project, in the sense of
  making demands and throwing tokens at Claude until the work gets done.
- **Claude**, who does the actual work, and is told "Yes please" a lot.

And the libraries the port is made with:

| | For | Licence |
|---|---|---|
| [SDL](https://libsdl.org) | The window, controllers and sound | Zlib |
| [RmlUi](https://github.com/mikke89/RmlUi) | The menus | MIT |
| [FreeType](https://freetype.org) | The menus' text | FreeType License |
| [glslang](https://github.com/KhronosGroup/glslang), [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools) | Building the shaders | BSD and others, Apache 2.0 |
| [minimp3](https://github.com/lieff/minimp3) | Playing the music | CC0 |
| [FFmpeg](https://ffmpeg.org), by way of [PPSSPP](https://www.ppsspp.org) | The ATRAC3 sound decoder | LGPL 2.1 |
| [Mbed TLS](https://github.com/Mbed-TLS/mbedtls), [miniz](https://github.com/richgel999/miniz), [stb](https://github.com/nothings/stb) | Reading the game's files | Apache 2.0, MIT, MIT |
| [envytools](https://github.com/envytools/envytools) | How the PS3's graphics memory is laid out | MIT |
| [Atkinson Hyperlegible Next](https://www.brailleinstitute.org/freefont), [Chakra Petch](https://github.com/cadsondemak/Chakra-Petch) | The menus' fonts | OFL 1.1 |
| [AppImage](https://github.com/AppImage/type2-runtime) | The Linux packages | MIT |

Every package has their licences in full, in `THIRD-PARTY-NOTICES.txt`
(`tools/third-party-notices.py` writes it). The game's launcher has a Credits
page too.
