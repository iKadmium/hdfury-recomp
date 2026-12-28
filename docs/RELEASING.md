# Releasing

**New way (being tried, 2026-12):** publish the release on GitHub as a
pre-release; a self-hosted runner on the build machine builds the packages,
attaches them and clears the flag. Setting it up and how it is locked down:
`tools/runner/README.md`. Until it has made a release, the SSH way below
stays.

A release is built on a machine of our own (the build machine), not on
GitHub's runners: `tools/release.sh` connects to it over SSH, has it build
exactly one pushed commit in the dev container, copies the packages back,
checks them against the build machine's SHA256SUMS, and creates the GitHub
release at that commit with the packages attached.

```sh
tools/release.sh v0.1.0                  # origin/main, as a draft release
tools/release.sh v0.1.0 <sha|branch>     # another pushed commit
tools/release.sh v0.1.0 --publish        # publish at once
tools/release.sh v0.1.0 --no-release     # build and fetch only (out/release/v0.1.0)
```

The build machine is named by `HDFURY_RELEASE_HOST` or `out/release-host`
(e.g. `jesse@gaming-rig`). Its clone is `~/hdfury-release`, cloned on first
use; `HDFURY_RELEASE_DIR` names another (absolute paths like
`C:/Work/Code/hdfury-recomp` work). The release commit is checked out there, so
the script refuses a clone with uncommitted changes.

What it makes, for Windows x64, Linux x64 and Linux arm64: the game and
`hdfury-setup`, stripped, with LICENSE, README, BUILD.txt (the commit) and
THIRD-PARTY-NOTICES.txt (`tools/third-party-notices.py`: the licences of the
libraries in that package; the APK has it and LICENSE in its assets):
`hdfury-recomp-<tag>-windows-x64.zip`, and `hdfury-recomp-<tag>-linux-x64.AppImage`
and `-linux-arm64.AppImage` (tools/make-appimage.sh), plus `SHA256SUMS`.

The AppImages need only glibc 2.38 or newer from the host (both programs
link libstdc++ statically); the graphics drivers, Wayland/X11 and PipeWire
are the host's, which on a handheld is what its drivers want. Run one to
play; `<AppImage> setup ...` runs hdfury-setup. The game looks for its data
next to the AppImage file, then in `~/.local/share/hdfury-recomp`.

When the build machine has the Android release key (below), the release also
has `hdfury-recomp-<tag>-android-arm64.apk`: signed with that key, not
debuggable, version name `<tag>`, version code the commit count (it only
grows on `main`, and Android installs an update only over a lower one).
Without the key the release has no APK and says so; asking for
`android-arm64-release` without it is an error.

The game's code is recompiled from its 02.51 executable, which no repository
or package holds: the build fetches the 02.51 update from Sony's update
server and decrypts the executable out of it (`hdfury-setup eboot`, checked
against the one this port is built from). No disc is involved. Players still
supply their disc and the updates through `hdfury-setup install`.

`tools/build-release.sh <name>` is the build half alone; it runs on any
machine set up for development (this repository's README).

## The build machine (Windows)

Once:

1. **Docker Desktop** (WSL 2), started at sign-in. The lifted game is ~1.9 GB of
   C++ in ~45 MB files, each a few GB to compile: give WSL most of the memory
   in `%UserProfile%\.wslconfig`:
   ```ini
   [wsl2]
   memory=48GB
   ```
   (`wsl --shutdown`, then restart Docker Desktop.) Allow about 3 GB per
   parallel compile: with 48 GB for WSL, `HDFURY_RELEASE_JOBS=14` or so; on a
   16 GB machine, 4. Too many and the machine runs out of memory part-way
   (a 32 GB laptop with 24 GB for WSL did, at 12).
2. **Git for Windows** (Git Bash).
3. **OpenSSH Server** (Settings > System > Optional features), its service set
   to Automatic. Any login shell will do (cmd, PowerShell, Nushell, bash):
   `tools/release.sh` finds Git Bash itself and skips WSL's `bash` (on Windows
   a plain `bash` is often WSL's, whose paths Docker Desktop cannot use).
   `HDFURY_RELEASE_BASH` names the command outright if it guesses wrong. It is
   pasted into the command ssh runs there, so quote it for that login shell:
   `HDFURY_RELEASE_BASH='"C:/Program Files/Git/bin/bash.exe"'` (cmd), or
   `HDFURY_RELEASE_BASH="& 'C:/Program Files/Git/bin/bash.exe'"` (PowerShell).
4. **The releasing machine's SSH key** in `authorized_keys`: for an
   administrator account Windows reads
   `C:\ProgramData\ssh\administrators_authorized_keys` instead of
   `~\.ssh\authorized_keys` (and that file must be readable only by
   Administrators and SYSTEM).
5. Check from the releasing machine: `ssh <user>@<rig> 'docker version && git --version'`.
6. **The Android release key**, for the APK: in Git Bash on the build machine,
   `tools/android/make-release-key.sh` (from any clone). It writes
   `~/.hdfury/android-release.jks` (the keystore) and `.env` (its alias and
   random password), where `tools/build-release.sh` looks
   (`HDFURY_ANDROID_SIGNING=<prefix>` for another place). **Back both files up**:
   every APK the project releases must be signed with this one key. Android
   updates an installed app only from an APK signed with the key it was
   installed with, so with the key lost, players have to uninstall (losing
   what the app keeps) to update. The keystore is mounted read-only into the
   container for the signing step; the password reaches apksigner through
   the environment, never a command line.

Docker Desktop has to be running for the build: sign in on the rig (or let it
start with Windows) before `tools/release.sh`.

The first release lifts the executable and compiles everything (on 64 GB, well
under an hour); later ones reuse the lift and ccache and recompile only what
changed.

## On GitHub (once)

Settings > General > Releases: **immutable releases**, so a published
release's assets and tag cannot change. A draft can still have its notes
written before it is published.
