# Player's guide

New here? Start with [Getting started](../README.md#getting-started). This page
has the details.

- [Your disc image](#your-disc-image)
- [Controls](#controls)
- [Settings](#settings)
- [Saves and trophies](#saves-and-trophies)
- [Where the game files live](#where-the-game-files-live)
- [Known issues](#known-issues)
- [Installing from the command line](#installing-from-the-command-line)
- [Overriding settings](#overriding-settings)

## Your disc image

You need the European disc, `BCES00664`, as one **decrypted** ISO file. First
run checks it and says what's wrong if it can't be used:

| Message | What to do |
|---|---|
| That isn't WipEout HD Fury | It's another game, or another region's version. Only `BCES00664` works. |
| This disc image is still encrypted | Dump the disc again with a tool that writes a decrypted ISO. |
| That isn't a PS3 disc image | Choose the `.iso` file itself. |
| That file can't be read | Check that it's still there and that you can open it. |

The game also needs Sony's four official updates (02.10, 02.30, 02.50 and
02.51). First run downloads them, or choose **I have the files** and point it
at a folder that has all four.

If your handheld has no file picker, put the ISO in Downloads, Documents, the
desktop, your home folder or next to the game: first run lists the images it
finds there.

## Controls

A controller is best. These are the game's default controls; you can change
them in its own Options menu.

| | PlayStation | Xbox | Keyboard |
|---|---|---|---|
| Steer, pitch | Left stick or D-pad | Left stick or D-pad | Arrow keys |
| Accelerate | ✕ | A | Z |
| Fire weapon | □ | X | A |
| Absorb weapon | ○ | B | X |
| Left / right airbrake | L2 / R2 | LT / RT | 1 / 2 |
| Game's pause menu | Start / Options | Menu | Enter |
| Port's menu and settings | Select / Create | View | Esc |

The keyboard's other keys are S (△), Q (L1) and W (R1). It works in races when
no controller is connected. **F11** or **Alt+Enter** switches fullscreen.

Tap an airbrake twice to side-shift. The game's own screens always show
PlayStation buttons.

## Settings

Open them from the launcher, or in the game with **Select** (**Esc**). The game
pauses and goes quiet while the menu is open. Settings are saved as you change
them; the menu says when one waits for the next start.

| Tab | Setting | What it does |
|---|---|---|
| Display | Resolution | 720p, 1080p, 1440p, 2160p or your display's. Higher is sharper and works the GPU harder. |
| | Aspect ratio | 16:9, 16:10, 21:9 or your display's. Wider shows more at the sides. |
| | Display mode | Window or fullscreen (PC only). Goes back by itself after 10 seconds unless you keep it. |
| | Edge smoothing | Smooths jagged edges, for a little GPU time. |
| | Frame rate limit | 60, as the game was made, or Display: as fast as your screen refreshes (experimental). |
| | Frame rate | Shows an fps counter. |
| | Prepare shaders | See below. |
| Controls | Vibration | Rumble, on controllers that have it. |
| | Button prompts | Which labels the port's menus show: automatic, Xbox, PlayStation or Nintendo. |
| | Swap confirm and back | Swaps the two buttons in the port's menus. |
| Audio | Volume | Everything at once. The game's Options menu has separate levels. |
| Saves | Save folder | Where your saves and trophies go. |
| General | Skip intro | Goes straight to the title screen. |
| | Start in | The launcher, or straight into the game. |

**Prepare shaders.** Shaders are small programs your graphics chip needs, and
building them takes time. The port builds them ahead, never while you race. *As
needed* builds what every race uses while you're in the menus, and the rest as
each race loads. *Everything* also builds all the other tracks and ships in the
menus, so later races load quickly; it takes more storage and, on a handheld,
battery.

**Too slow?** Lower the resolution first, then turn off edge smoothing.

## Saves and trophies

They're kept in a folder of their own, apart from the game files:

| | Folder |
|---|---|
| Windows | `Saved Games\hdfury-recomp`, in your user folder |
| Linux | `~/.local/share/hdfury-recomp/saves` |
| Android | In the app's own storage, unless you choose a folder |

Pick another in **Settings > Saves > Save folder**, for example one that a sync
tool watches. On a PC your saves are copied there the next time the game
starts. On Android they're mirrored to the folder you choose, and newer ones
are read back in when the game starts. Nothing is ever deleted.

On Android, choose a save folder before you uninstall the app: uninstalling
removes the app's own copy.

## Where the game files live

First run installs into:

| | Folder |
|---|---|
| Windows | `%LOCALAPPDATA%\hdfury-recomp` |
| Linux | `~/.local/share/hdfury-recomp` (or under `$XDG_DATA_HOME`) |

**To keep them somewhere else**, set the environment variable `HDFURY_DATA` to
a folder before starting the game. **For a portable install**, name that folder
`data` and put it next to `hdfury.exe` or the AppImage.

The game looks in `HDFURY_DATA`, then `data` next to itself, then the folder
above, and opens first run when none of them is complete. A complete one has:

```
elf/EBOOT.elf             the game's 02.51 program, decrypted
extracted/disc/PS3_GAME/  the disc's contents
hdd0/game/BCES00664/      the installed updates
```

## Known issues

- Switching between fullscreen and a window stalls the game for about 2 seconds.
- Music can have gaps in races when the CPU is very slow.
- Online play doesn't work.
- Android has no touch controls in the game yet: use a controller.
- The Linux AppImages need glibc 2.38 or newer (Ubuntu 24.04, for example).

Each [release's notes](https://github.com/iKadmium/hdfury-recomp/releases) list
the issues of that version. Found something else?
[Report it](https://github.com/iKadmium/hdfury-recomp/issues), with your device,
the version and what you were doing.

## Installing from the command line

`hdfury-setup` does what first run does. It's in the Windows zip; on Linux, run
the AppImage with `setup` in front (`<AppImage> setup install ...`).

```sh
hdfury-setup install --iso "WipEout HD Fury (Europe).iso" --download
hdfury-setup install --iso "WipEout HD Fury (Europe).iso" --updates <folder>
```

The first downloads the updates from Sony; the second uses ones you already
have. It checks the disc and that all four updates are there, copies the disc,
installs the updates in order, and decrypts the 02.51 program and checks it
against the one this port was built from. `--out <folder>` picks where it goes;
otherwise it's the folder above.

`hdfury <folder>` starts the game on a particular set of game files.

## Overriding settings

Settings are in `settings.ini`, in `%APPDATA%\hdfury-recomp` on Windows and
`~/.config/hdfury-recomp` (or under `$XDG_CONFIG_HOME`) on Linux. A file that
can't be read is renamed `settings.ini.bad`, and the defaults are used.

These environment variables win over the file:

| Variable | Overrides |
|---|---|
| `HDFURY_RESOLUTION` | Resolution: `720`, `1080`, `1440`, `2160`, `display`, or `<width>x<height>` |
| `HDFURY_ASPECT` | Aspect ratio: `16:9`, `16:10`, `21:9` or `display` |
| `HDFURY_AA` | Edge smoothing: `0` or `1` |
| `HDFURY_SKIP_INTRO` | Skip intro: `0` or `1` |
| `HDFURY_LAUNCHER` | `0` starts straight in the game |
| `PS3RECOMP_FULLSCREEN` | Fullscreen: `0` or `1` |
| `HDFURY_DATA` | Where the game files are |
| `HDFURY_SAVES` | Where saves and trophies go |
| `HDFURY_CONFIG_DIR` | Where `settings.ini` is |
