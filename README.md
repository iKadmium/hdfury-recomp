# hdfury-recomp

A static recomp of Wipeout HD / Fury. WIP. Licensed under the GNU GPL v3 (LICENSE).

Built on [ps3recomp](https://github.com/sp00nznet/ps3recomp). See [docs/PLAN.md](docs/PLAN.md)
for decisions and progress.

**No game data is included or ever committed.** You need your own copy of
WipEout HD Fury (Europe, `BCES00664`) as a decrypted ISO.

## Requirements

Docker. Everything else runs in the dev container (`.devcontainer/`). Use it
from VS Code ("Reopen in Container"), or prefix commands with `tools/dev.sh`.

## Getting started

```sh
git clone --recursive <this repo>

# 1. Game files. Put the ISO in data/ and the official 02.10, 02.30, 02.50
#    and 02.51 update PKGs in data/updates/ (listed at
#    https://a0.ww.np.dl.playstation.net/tpl/np/BCES00664/BCES00664-ver.xml), then:
tools/prepare-game.sh            # -> data/elf/EBOOT.elf

# 2. Build (Windows binaries are cross-compiled inside the container)
tools/dev.sh cmake --preset windows-x64-debug
tools/dev.sh cmake --build --preset windows-x64-debug
tools/dev.sh cmake --preset linux-x64-debug
tools/dev.sh cmake --build --preset linux-x64-debug
```

Build trees live in the `hdfury-recomp-build` Docker volume.

## Setting up the game files (no Docker)

`hdfury-setup` (built with everything else; `setup/`) turns your disc image and
the game's four official updates (02.10, 02.30, 02.50, 02.51) into a data root
(see "Running"). It can fetch the updates from Sony's update server itself:

```sh
hdfury-setup install --iso "WipEout HD Fury (Europe).iso" --download
hdfury-setup install --iso "WipEout HD Fury (Europe).iso" --updates data/updates   # or packages you have
```

It checks the disc is BCES00664 and that all four updates are there, copies
the disc (2 GB), installs the updates in order, and decrypts the 02.51
executable, checked against the one this port was built from. `--out <dir>`
picks where; the default is the per-user data directory the game looks in.
`tools/prepare-game.sh` (Docker, RPCS3) does the same for development.

### Building the game without the disc

The build itself needs only the game's 02.51 executable: its code is
recompiled from it. `hdfury-setup eboot` fetches the 02.51 update from Sony's
update server, decrypts its EBOOT.BIN and checks it against the one this port
is built from, writing `data/elf/EBOOT.elf`:

```sh
hdfury-setup eboot --out data/elf/EBOOT.elf --dir data/updates
```

That is how releases are built (`tools/release.sh`, docs/RELEASING.md): the
game for Windows x64, Linux x64 and Linux arm64, on a build machine of our own
over SSH. Playing still needs your disc image (the game's data) and the four updates, through
`hdfury-setup install`.

## Running

The game reads its files from a *data root*: the layout `tools/prepare-game.sh`
writes, so the repository's `data/` is one.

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

If none is complete it says where it looked and what each lacked. The older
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
(resolution, display mode with a 10 s "Keep this display mode?", edge
smoothing), Controls (vibration, button prompts, swap confirm and back),
Audio (volume), Saves (the save folder) and General (skip intro, start in
the launcher or the game). They are saved as they change, in `settings.ini`:
`%APPDATA%\hdfury-recomp` on Windows, `$XDG_CONFIG_HOME/hdfury-recomp`
(default `~/.config/hdfury-recomp`) elsewhere; `HDFURY_CONFIG_DIR` picks
another folder. A file that cannot be read is set aside as
`settings.ini.bad` and the defaults used. Environment variables still win
over the file (`HDFURY_RESOLUTION`, `HDFURY_AA`, `HDFURY_SKIP_INTRO`,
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
