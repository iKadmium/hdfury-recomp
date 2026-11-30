# hdfury-recomp plan

Static recompilation of **WipEout HD Fury** (PS3, Europe, `BCES00664`, patched
to **02.51**) into native executables, built on
[ps3recomp](https://github.com/sp00nznet/ps3recomp).

## Decisions

| Topic | Decision |
|---|---|
| Game version | 02.51 only. Getting there means installing the incremental patch chain 02.10 → 02.30 → 02.50 → 02.51. |
| Toolkit | ps3recomp as a submodule (`external/ps3recomp`), pinned. Local fixes go in `patches/ps3recomp/` and upstream. |
| Graphics | Vulkan only, on every platform. Upstream's D3D12 backend is kept buildable on Windows purely as an A/B comparison when debugging; we don't ship it or maintain it. |
| Platforms, in order | Windows x64 → Linux x64 → Linux ARM64 → Android (stretch). |
| Builds | Everything in the dev container. Windows is cross-compiled (clang-cl + lld-link + xwin CRT/SDK). Only running and GPU debugging happen on the host. |
| Stack | C++20, CMake + Ninja, SDL3. |
| Input and audio | New SDL3 backends for ps3recomp's `cellPad` and `cellAudio`, used on every platform. They replace XInput/WASAPI on Windows and SDL2 elsewhere, giving full SDL3 gamepad support (Steam Controller, DualSense gyro, Switch Pro). Not sdl2-compat. Aim to upstream them. |
| Scope | Enhanced port: resolution, frame rate, widescreen, etc. Nothing beyond the base game until it plays. No online play. |
| Game data | Never committed. Everything derived from the disc (extracted files, decrypted ELFs, lifted C/C++) stays local under `data/` or `build/`. |

## Phases

0. **Toolchain** ✅ Dev container, cross-compile toolchain, ps3recomp runtime
   builds for Windows and Linux, Vulkan smoke test passes (Windows on host GPU,
   Linux on lavapipe).
1. **Game files** ✅ `tools/prepare-game.sh` extracts the disc, installs the patch
   chain and decrypts the 02.51 EBOOT to `data/elf/EBOOT.elf` (7,309 functions,
   355 firmware imports, 18 embedded SPU programs). `DFEngine.sprx`
   (DoubleFusion in-game ads) is not used by 02.51.
2. **Lifting pipeline** ✅ CMake translates `data/elf/EBOOT.elf` at configure
   time (`cmake/LiftGame.cmake`). That's 22,937 functions in 43 files (~25M
   lines, 1.9 GB), cached in `build/lifted` and shared by presets; it is redone
   only when the ELF or the tools change. 17 of the 18 SPU programs are
   registered; the 18th runs in the SPU interpreter. `game/` is adapted from
   `templates/project`, with Vulkan selected first. Windows Debug build: about
   9 minutes, giving a 130 MB `hdfury.exe`. Each translated file needs about
   2.3 GB and 50 s to compile, so their parallelism is capped
   (`HDFURY_LIFT_JOBS`, default 4).
   First run: the game initialises its heaps, SPURS (two instances), 12 system
   modules and cellGcm at 1280×720, issues RSX commands, then spins on
   `SetFlipMode`. Phase 3 picks up from there.
3. **First boot:** fill in the missing HLE modules and syscalls until the game
   reaches its main loop. Every unimplemented call is logged. RPCS3 serves as the
   behaviour reference.
4. **Graphics:** RSX → Vulkan to the title screen, then a race. Turn on guest
   shader programs (`PS3RECOMP_VK_GUEST_PROGRAMS`) and fix whatever breaks.
5. **Audio and input:** SDL3 `cellPad` and `cellAudio` backends, selected by
   compile-time switches alongside upstream's (`PS3RECOMP_PAD_USE_SDL2` pattern).
6. **Enhancements:** first establish whether game logic is tied to frame rate,
   then unlock resolution, frame rate, widescreen/ultrawide and anti-aliasing.
7. **Ports:** Linux x64, then Linux ARM64, then Android.

## Open questions

- **Distribution model.** Either (a) release prebuilt executables that contain
  the translated game code, so users compile nothing but each release carries
  code derived from the game's executable, or (b) release only tools and runtime
  and translate and compile on the user's machine: nothing derived is
  distributed, but every user needs the toolchain and a long build. Either way,
  users supply their disc and the update chain, and need the decrypt and patch
  step that `tools/prepare-game.sh` does today. The build pipeline is the same
  for both; only packaging differs. Needs a decision before the first release.
- **Maturity of the Vulkan backend.** Guest shaders are still opt-in upstream.
  Expect fixes in phase 4, and send them upstream.

## Upstream fixes carried locally

- `0001-rsx-present-thread-windows-clock.patch`: the Vulkan backend wouldn't
  compile on Windows (`rsx_present_thread_now` was undefined there).
- `0002-spu-cmake-allow-partial.patch`: adds `PS3RECOMP_SPU_ALLOW_PARTIAL` to
  `PS3RecompSPU.cmake`, so cleanly translated SPU programs are registered even
  when another one fails.
