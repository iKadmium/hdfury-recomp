# tools/

Run them from the repository root, in Git Bash on Windows. Getting the game
data and building it are covered in the top-level README, under "Getting started".

## Everyday

| Script | What it does |
|---|---|
| `dev.sh` | Runs a command in the dev container (`tools/dev.sh cmake ...`), or opens a shell there. |
| `run-windows.sh [preset]` | Copies the Windows build out of the build volume and runs it on the host against `data/`. |
| `run-arm64.sh` | Copies the ARM64 build to a Linux device over SSH, drives a race there (`arm64/drive.sh`) and fetches the results. |
| `drive-to-race.sh` | Boots the Windows build and presses through the menus into a race (needs a save in `data/hdd0`). |
| `apply-patches.sh` | Applies `patches/ps3recomp/` to the submodule; configure runs it for you. |

## Releases (docs/RELEASING.md)

| Script | What it does |
|---|---|
| `release.sh` | Builds a release on the build machine over SSH and publishes it on GitHub. |
| `build-release.sh` | Builds the release packages locally (`release.sh` runs it remotely). |
| `make-appimage.sh` | Packages a Linux build as an AppImage. |
| `third-party-notices.py` | Writes a package's THIRD-PARTY-NOTICES.txt. Add new libraries here, in the README's Credits and in the Credits page. |

## Build helpers (called by CMake)

| Script | What it does |
|---|---|
| `extract_spu_blob.py` | Cuts the raw SPU policy module out of the EBOOT so it can be lifted. |
| `ppu_owned.py` | Lets port code replace lifted PPU functions. |

## Diagnostics

| Script | Reads |
|---|---|
| `timeline.py` | A frame timeline (`HDFURY_TIMELINE`). |
| `arm64/lsample.py` | A Linux profile (`HDFURY_LSAMPLE`). |
| `sample-sym.py` | The Windows sampler's RVAs (`PS3_SAMPLE_RVAS`). |
| `jm-trace/jobinv.py` | A job-manager trace (`HDFURY_JM_TRACE`; docs/SPU_JOBS.md). |
| `ppm2png.py` | Menu screenshots (`HDFURY_MENUS_SHOT`). |
| `edge-re/` | Captures of the Edge geometry jobs (`HDFURY_EDGE_INVENTORY`, `HDFURY_EDGE_LSDUMP`); see its README. |
