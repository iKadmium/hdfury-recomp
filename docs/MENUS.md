# Menus: the spec

The player-facing menus: first-run setup, the launcher, settings and the
pause overlay. Developer tools (Dear ImGui) are separate and never part of
these screens.

The bar is Dusklight's menus: **easy to navigate, readable, and they always
work.** Looking good comes after those three, but it isn't optional: nothing
may look like an afterthought. The failure to avoid is Ship of Harkinian's
menu bar: a developer's tool exposed to players, dense, mouse-first, every
switch at once.

The clickable mock-up (`docs/menus/mockup.html`) shows every screen below. It
is the reference for the look; this document is the reference for behaviour.

## Targets

| Device | Screen | Input |
|---|---|---|
| AYN Odin 3 (Armada OS, Android) | 6", 1920×1080, 16:9 | controller, touch |
| AYN Thor | 6", 1920×1080 main screen (the second screen is unused for now) | controller, touch |
| Lenovo Legion Tab Gen 3 | 8.8", 2560×1600, 16:10 | touch, paired controller |
| Samsung Galaxy Tab S9 | 11", 2560×1600, 16:10 | touch, paired controller |
| Windows / Linux desktop | any window, 16:9 to 16:10 and beyond | controller, keyboard, mouse |

The 6-inch handhelds set the minimum sizes. A layout that reads well on the
Odin at arm's length reads well everywhere else.

## Layout units

Screens are designed on a **1280×720 reference**. One unit (u) is
`screen height / 720`, so the Odin's 1080 lines give 1.5 px per unit. Wider
screens (16:10 tablets, ultrawide windows) keep the unit and gain width:
content columns have a maximum width and centre, they never stretch.

Minimums, in units (on the Odin, 1 u ≈ 0.1 mm):

| What | Size |
|---|---|
| Body text, setting values | 24 u (≈ 2.5 mm em) |
| Secondary text, descriptions | 20 u, never smaller |
| Screen titles | 40 u |
| Row height (anything you can select) | 64 u, so it's a comfortable touch target |
| Side margin | 48 u, plus the platform's safe-area inset (Android cutouts, rounded corners) |
| Text contrast | 7:1 for body text against its background, 4.5:1 for secondary |

## Input

The menus are built for a controller first, then touch, then mouse and
keyboard. Every screen is fully usable with any one of them alone.

| Action | Controller | Keyboard | Touch | Mouse |
|---|---|---|---|---|
| Move focus | D-pad, left stick | arrow keys | (tap selects) | hover |
| Confirm | A (south button) | Enter, Space | tap | click |
| Back | B (east button) | Esc, Backspace | Android back gesture; on-screen Back | on-screen Back, right click |
| Change a value | left / right on the row | left / right | tap the arrows, or tap to open the choices | click the arrows |
| Switch settings tab | LB / RB | Q / E, Tab / Shift+Tab | tap the tab | click the tab |
| Pause (in game) | Start / Menu | Esc | on-screen pause button | Esc |

Rules:
- **There is always exactly one focused item, and it is obvious**: a solid
  filled highlight, not a thin outline. Focus is restored when you come back
  to a screen.
- **Back always backs out**, one level at a time, and never loses anything
  without asking.
- Lists don't wrap (the ends are clear); tab bars do.
- The bottom bar always shows what the buttons do on this screen, with the
  connected controller's own glyphs (SDL3 reports the type). A setting can
  force Xbox, PlayStation or Nintendo glyphs. Confirm stays on the south
  button, whatever the label says.
- Touch and controller can be mixed freely; touching hides the focus
  highlight until the next controller input.

## "Always works"

- The menus run without the game: the launcher and settings open even with no
  game data, a missing Vulkan feature or a broken setting.
- Every failure is a screen with a plain explanation and a way forward
  (pick another file, retry, choose the update files by hand, open the folder).
  No raw error codes on their own, no dead ends.
- A display mode change, which could leave the screen
  unusable, asks "Keep this display mode?" and reverts after 10 seconds.
- Settings are saved as they change. A corrupt settings file is renamed aside
  and the defaults are used, with a note in the launcher.

## Screens

### 1. First run

Shown when no complete game data is found (`hdfury_find_game_data`).

1. **Welcome.** One sentence on what's needed: your own WipEout HD Fury disc
   (Europe, BCES00664) as a decrypted ISO. Button: **Choose disc image**.
2. **Choose disc image.** The operating system's file picker (SDL3's file
   dialog; Android's system picker). The image is checked at once: its title
   ID, that it is decrypted, that it is readable. Wrong disc, encrypted image
   and unreadable file each get their own message and **Choose another**.
3. **Updates.** "The game needs Sony's four official updates (about 37 MB).
   Download them now?" **Download** or **I have the files** (a folder picker).
   Download progress shows each package, the overall progress and the speed;
   a failure offers **Retry** and **I have the files**.
4. **Installing.** Copying the disc, installing the updates, preparing the
   executable: one progress bar with the current step named. Cancelable;
   a cancelled install leaves nothing half-written that the game would use.
5. **Done.** Where the data went and how much space it uses, the save folder
   (on Android: **Choose save folder**, optional, see Saves), then **Play**.

### 2. Launcher

Shown at start once the data is there.

- **Play** (focused at start; a setting can skip the launcher and boot straight
  into the game).
- **Settings**.
- **About**: version, licences (GPL-3.0, the libraries), where the data and
  saves are.
- **Credits**: one page, who made this possible and what for
  (`screens/credits.rml`; the README has the same list). Back returns.
- **Quit** (desktop only; Android leaves through the system).

### 3. Settings

Tabs: **Display, Controls, Audio, Saves, General**. Each row shows the
setting, its value, and a one-line description of the focused row in a panel
alongside. Changes apply live where they can; the description says when one
needs a restart.

| Tab | Setting | Values (default first) |
|---|---|---|
| Display | Resolution | 1080p, 720p, 1440p, 2160p, Display (lines; shown 720p first) |
| | Aspect ratio | 16:9, 16:10, 21:9, Display (the HUD keeps its 16:9 shape) |
| | Display mode | Fullscreen, Borderless window, Window (desktop only) |
| | Frame rate | 60 fps, 30 fps (battery saver) |
| | Edge smoothing | On, Off |
| | VSync | On, Off (desktop only) |
| Controls | Control style | Original, Modern, Custom. Original: the PS3 layout. Modern: R2 accelerates, L2 brakes with the air brakes worked automatically for the corner (details to be workshopped). Custom: the player's own layout |
| | Customise buttons | a screen: each action, its button, press to change; changing one switches Control style to Custom, starting from the current style |
| | Vibration | On, Off |
| | Button prompts | Automatic, Xbox, PlayStation, Nintendo |
| | Swap confirm and back | Off, On |
| | Touch controls (Android) | Automatic, Always, Never |
| Audio | Master volume | 0–100 (100) |
| | Music | 0–100 (100) |
| | Effects | 0–100 (100) |
| Saves | Save folder | the current folder; **Change** (folder picker) |
| | Open save folder | (desktop) |
| General | Game language | System, then the languages the disc has (to be listed from the game data) |
| | Skip intro | On, Off |
| | Start in | Launcher, Game |

Developer switches (`HDFURY_NATIVE`, `HDFURY_RESOLVE`, the probes and so on)
stay environment variables and the ImGui overlay. They are never in these menus.

### 4. Pause overlay

**Start / Menu / Esc** in game. The game is frozen behind a dimmed, blurred
copy of the last frame. **Resume** (focused), **Settings** (the same screens,
in-game: options that need a restart are shown but say so), **Quit to
launcher**, **Quit**. Back resumes. The game's own pause menu is untouched;
ours sits outside it.

### 5. Building shaders

A card over the game while shaders are built ahead of their first use
(`game/shader_job.cpp`, `screens/shaders.rml`): **Building shaders**, *x of
n*, a progress bar. Nothing is built during a race. Two sizes:

- **Full**, in the corner of a race's loading screen, which waits for the
  race's own models (its track, the ships on its grid, what every race
  shares) to be built: x of n pipelines.
- **Quiet**, smaller, in the menus, where the rest is built a model at a
  time while the player does other things: x of n models. A race starting
  stops it; it carries on from there the next time the menus are up.

Settings, Display, **Prepare shaders**: *As needed* (the menus build what
every race shares; a race's track and ships wait for its loading) or
*Everything* (the menus go on to every ship, track and Zone arena). Default:
as needed on Android, everything elsewhere. What is done is kept beside the
pipeline cache (`shaders-done.txt`), for the GPU, driver and catalogue it was
built with.

## Saves

The save folder is a setting on every platform (default: Windows
`Saved Games\hdfury-recomp`, Linux `~/.local/share/hdfury-recomp/saves`,
see the README). On Android the player can choose a folder in shared storage
with the system folder picker (Storage Access Framework); the game keeps
working copies in its own storage, reads in newer versions at start and writes
each save out as it is made (docs/PLAN.md). Changing the folder offers to copy
the current saves across; it never deletes.

## Components

The screens are built from a small kit, so they look and behave alike:

- **Screen**: title, optional tab bar, content, bottom bar of button hints.
- **Tab bar**: LB / RB glyphs at its ends.
- **Menu item**: a large labelled action (launcher, pause).
- **Setting row**: label, value with left / right arrows. Variants: choice,
  toggle, slider (steps of 5), action (opens something), info (read only).
- **Description panel**: the focused row's explanation.
- **Progress**: step name, bar, figures (bytes, speed, time left).
- **Message**: a title, a plain explanation, one to three actions.
- **Confirm**: the timed "Keep this display mode?".

## Look

Dark, calm and legible: a blue-black ground, light text, one warm accent for
focus and progress. Atkinson Hyperlegible Next for all running text (designed
for legibility at small sizes) and Chakra Petch, sparingly, for titles and
tab labels, a light nod to the game's futurist typography without imitating
it. Both are under the SIL Open Font License and ship with the game. Motion
is short (120–180 ms) and only confirms what happened: focus slides, screens
fade and shift a little. Honours "reduce motion".

The game's name appears as text. No Sony or Studio Liverpool logos or art.

## How it is built

- **SDL3** for the window, input, gamepad types and glyph labels, and the file
  and folder dialogs. The runtime's input and audio move from SDL2 (Linux) and
  Win32 to SDL3 as part of this.
- **RmlUi** draws the menus: documents in RML (HTML-like) and RCSS (CSS-like),
  so the mock-up's markup and styles carry over nearly one to one. A Vulkan
  render interface draws it as the last pass into our swapchain.
- The menus run in the same executable: the launcher and first run before the
  game boots, the pause overlay over it.
- The setup library (`setup/`) does the work behind the first-run screens.
  It runs on a worker thread and reports through `Progress`.
- Dear ImGui stays for developer overlays only, behind a key that players
  won't hit by accident.

## Open questions

- Pausing: the cleanest freeze is to stop presenting and hold the game's
  threads at the next vblank. To be checked against audio and the game's own
  timers.
- The Thor's second screen: unused at first; later perhaps the map or timings.
- Remapping: map SDL gamepad buttons to the PS3 pad, so the game's own
  prompts keep making sense. The game always shows PlayStation glyphs in its
  own menus.
- The Modern control style: how the automatic air brake reads the corner
  (track direction ahead, steering input, or both), how strong it is, and
  what L2 does on a straight. To be workshopped.

## Status (2026-12-13)

Built (`ui/`, patches 0052 and 0053, `patches/SDL/0001`):

- SDL3 for the window, controllers and (off Windows) audio, in the menus and
  the runtime alike; the main thread owns the window and its events, the game
  runs on its own thread.
- RmlUi drawn by our own Vulkan renderer (`ui/src/render_vk.cpp`), with fonts
  and documents built into the executable.
- The launcher (Play, Quit) and the menu over the game (Select: Resume, Quit
  game), with the game paused, muted and its pads held while it is open.
- Controller first: D-pad and stick with repeat, the connected pad's own
  labels in the hints. InputPlumber handhelds (the Odin) work with or without
  Steam.
- Developer aids: `HDFURY_MENUS_SCRIPT` and `HDFURY_GAME_SCRIPT` drive the
  menus with real input events, `HDFURY_MENUS_SHOT` and `shot=` save frames
  (a desktop capture cannot see a Vulkan window); `tools/ppm2png.py`.

Settings (2026-12-13): tabs, setting rows (choices, toggles, a slider), the
description panel and the timed display-mode confirm, from the launcher and
from the menu over the game; every row does something (README, "Settings"):
resolution, display mode, edge smoothing, vibration, button prompts, swap
confirm and back, volume, the save folder, skip intro, start in. Left for
later, until something stands behind them: Control style (Original, Modern,
Custom) and button remapping, the frame-rate choice, separate music and
effects volumes, the game language (the game asks for it itself), Touch
controls (Android).

The save folder (2026-12-18; Settings, Saves): the row opens the system's
folder picker. On the desktop the choice applies at the next start, which
copies the saves across from where they were (never moved or deleted; a save
already in the new folder is kept as it is; `HDFURY_SAVES` still wins). On
Android, where SDL has no folder picker, the activity asks for a folder in
shared storage itself and keeps the permission; the game's own copies stay in
its storage and are mirrored there (`game/android_saves.cpp`): newer ones read
in at start, changes written out every few seconds and when the app leaves the
screen, the newer side winning when both changed, nothing deleted.

First run (2026-12-18; `ui/src/first_run.cpp`): the game starts in it when
no data root is complete (README, "Running"), and installs into
`$HDFURY_DATA` or the per-user data directory. Welcome, the disc check (wrong
game, encrypted, not a PS3 disc and unreadable each say so), the updates
(downloaded from Sony, with each package, the speed and the time left; or a
folder of them, which must hold all four), the install (one bar, each step
named; Stop asks first and keeps nothing half-finished), done (where the data
went, its size, the save folder), then Play or the launcher. The setup
library does the work on a worker thread (`setup::check_disc`,
`scan_updates`, `remove_install` are new for it). Beside the system's file
picker, the welcome screen offers disc images of this game found in
Downloads, Documents, the desktop, the home folder and next to the game:
handhelds in a game mode may have no picker at all. Tested on Windows end to
end (`hdfury-menus --first-run <dir>`, scripted): the result matches
`hdfury-setup install` byte for byte. Not yet: a cancel caught mid-transfer
or mid-install (both finish in a second or two here), the Android save
folder on the done screen.

The menu script (`HDFURY_MENUS_SCRIPT`) now runs on the clock (a step every
half second, `wait=<s>`) and carries on from first run into the launcher.

Next: About. The renderer has no gradients or images yet.
