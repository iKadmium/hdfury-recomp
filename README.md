<p align="center">
  <img src="docs/images/logo-banner.svg" alt="HD Fury Recompiled" width="480">
</p>

<p align="center">
  <b>WipEout HD Fury, running natively on Windows, Linux and Android.</b><br>
  <a href="https://github.com/iKadmium/hdfury-recomp/releases/latest"><b>Download</b></a> ·
  <a href="#getting-started">Getting started</a> ·
  <a href="docs/PLAYING.md">Player's guide</a> ·
  <a href="https://github.com/iKadmium/hdfury-recomp/issues">Report a problem</a>
</p>

![Racing at The Amphiseum in 21:9 ultrawide](docs/images/ultrawide.jpg)

| ![Vineta K](docs/images/vineta-k.jpg) | ![Zone mode on Syncopia](docs/images/zone.jpg) |
|:---:|:---:|
| ![Vineta K's underwater tunnel](docs/images/tunnel.jpg) | ![The settings menu](docs/images/settings.jpg) |

## What is this?

HD Fury Recompiled is a fan-made port of the PS3 game **WipEout HD Fury**. It
isn't an emulator: the game's own code has been translated into a normal
program for your device, with a new graphics renderer built for modern PCs and
handhelds. You get the game you remember, sharper, wider and faster.

**You need your own copy of the game.** Nothing from the disc is included here.

It's a work in progress. You can race, play the campaign and save, but expect
some rough edges ([known issues](docs/PLAYING.md#known-issues)).

## Features

- **Sharper picture:** 720p, 1080p, 1440p, 4K or your screen's own resolution.
  The PS3 lowered its resolution when the action got heavy; this doesn't.
- **Ultrawide:** 16:9, 16:10 and 21:9. Wider screens show more of the track,
  and the HUD keeps its proper shape.
- **High frame rates:** 60 fps like the original, or as fast as your screen
  refreshes (experimental).
- **Less stutter:** shaders are prepared while you're in the menus and loading
  screens, not in the middle of a race.
- **Edge smoothing** for cleaner lines on the track and ships.
- **Made for handhelds too:** native ARM versions for Android and Linux, and
  menus you can read on a 6-inch screen and work entirely from a controller.
- **Plug in and play:** controllers work straight away, with vibration and
  Xbox, PlayStation or Nintendo button prompts. There are keyboard controls as
  well.
- **Easy setup:** choose your disc image and the game does the rest, including
  downloading Sony's official updates.
- **Saves you can take with you:** saves and trophies sit in a folder of your
  choice, ready for Syncthing, OneDrive or similar.

**Not there yet:** online play, and touch controls on Android (you need a
controller).

## Getting started

### What you need

- **WipEout HD Fury on disc, the European version** (`BCES00664`), copied to
  your device as a **decrypted ISO** (about 2.3 GB). Other versions, including
  the PSN download, don't work.
- About **5 GB** of free space.
- One of these, with graphics drivers that support **Vulkan 1.1**:

| | Download from the [latest release](https://github.com/iKadmium/hdfury-recomp/releases/latest) |
|---|---|
| **Windows** (64-bit) | `...-windows-x64.zip` |
| **Linux** PC | `...-linux-x64.AppImage` |
| **Linux** ARM handheld | `...-linux-arm64.AppImage` |
| **Android** 12 or newer (64-bit ARM) | `...-android-arm64.apk` |

### Install and play

1. **Download** the file for your device.
2. **Open it.**
   - Windows: extract the zip and run `hdfury.exe`.
   - Linux: make the AppImage executable, then run it.
   - Android: install the APK (allow installs from your browser or file
     manager if asked) and connect a controller.
3. **Choose your disc image** when asked, then **Download** to fetch the
   official updates (about 37 MB, straight from Sony).
4. Wait a few minutes for the install, then press **Play**.

The first launches spend a while building shaders. You can play in the meantime.

**In the game,** press **Select** (**Esc** on a keyboard) for the settings menu.
On a PC, **F11** switches fullscreen.

Stuck? The [player's guide](docs/PLAYING.md) covers controls, every setting,
where your files are and known issues.

## More information

- [Player's guide](docs/PLAYING.md): controls, settings, saves, troubleshooting
- [Building from source](docs/BUILDING.md), with links to the technical
  documents (renderer, performance, plans)
- [Credits](docs/CREDITS.md): everyone whose work this stands on

## Credits

WipEout HD and Fury were made by **Studio Liverpool**. This port is built on
[ps3recomp](https://github.com/sp00nznet/ps3recomp) by Ned Heller and
contributors, and checked against [RPCS3](https://rpcs3.net).
[Full credits](docs/CREDITS.md).

This project is not made or endorsed by Sony. It is free software under the
[GNU GPL v3](LICENSE).
