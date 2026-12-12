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
