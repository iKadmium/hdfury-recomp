# hdfury-recomp

A static recomp of Wipeout HD / Fury. WIP.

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
