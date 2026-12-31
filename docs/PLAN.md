# hdfury-recomp plan

Static recompilation of **WipEout HD Fury** (PS3, Europe, `BCES00664`, patched
to **02.51**) into native executables, built on
[ps3recomp](https://github.com/sp00nznet/ps3recomp).

## Decisions

| Topic | Decision |
|---|---|
| Game version | 02.51 only. Getting there means installing the incremental patch chain 02.10 → 02.30 → 02.50 → 02.51. |
| Toolkit | ps3recomp as a submodule (`external/ps3recomp`), pinned. Local fixes are carried as patches in `patches/ps3recomp/`; they are not sent upstream. |
| Graphics | Vulkan only, on every platform. Upstream's D3D12 backend is kept buildable on Windows purely as an A/B comparison when debugging; we don't ship it or maintain it. |
| Platforms, in order | Windows x64 → Linux x64 → Linux ARM64 → Android (stretch). |
| Builds | Everything in the dev container. Windows is cross-compiled (clang-cl + lld-link + xwin CRT/SDK). Only running and GPU debugging happen on the host. |
| Stack | C++20, CMake + Ninja, SDL3. |
| Input and audio | New SDL3 backends for ps3recomp's `cellPad` and `cellAudio`, used on every platform. They replace XInput/WASAPI on Windows and SDL2 elsewhere, giving full SDL3 gamepad support (Steam Controller, DualSense gyro, Switch Pro). Not sdl2-compat. Aim to upstream them. |
| Scope | Enhanced port: resolution, frame rate, widescreen, etc. Nothing beyond the base game until it plays. No online play. |
| Distribution | Prebuilt executables (decided 2026-11-30); users compile no code. Users still supply their disc and the update chain, so releases need a user-facing version of the decrypt and patch step that `tools/prepare-game.sh` did (now `hdfury-setup`). The repo itself stays free of derived code: binaries are built and released separately. |
| Game data | Never committed. Everything derived from the disc (extracted files, decrypted ELFs, lifted C/C++) stays local under `data/` or `build/`. |
| Experience over accuracy | Decided 2026-12-02: pure accuracy is an emulator's job; this port aims for the best experience on the target hardware. When accuracy and performance conflict, re-implement the effect natively for modern and mobile GPUs rather than emulate it bit for bit. The faithful path stays as a switchable fallback where that is cheap, but it does not block a better native approach. Candidates: the 32x32 depth target read back every frame (likely a sun/flare visibility test, an occlusion query natively), Edge geometry on the SPUs (vertex/compute shaders), the audio mixer's interpreted DSP plugins (a native mixer). |

## Phases

0. **Toolchain** ✅ Dev container, cross-compile toolchain, ps3recomp runtime
   builds for Windows and Linux, Vulkan smoke test passes (Windows on host GPU,
   Linux on lavapipe).
1. **Game files** ✅ (Since replaced by `hdfury-setup`; PLAYING.md.) `tools/prepare-game.sh` extracted the disc, installed the patch
   chain and decrypted the 02.51 EBOOT to `data/elf/EBOOT.elf` (7,309 functions,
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
3. **First boot (in progress):** fill in the missing HLE modules and syscalls
   until the game reaches its main loop. Every unimplemented call is logged.
   RPCS3 serves as the behaviour reference.
   - ✅ VFS: `hdfury <EBOOT.elf> <disc root> <hdd0 root>`, i.e.
     `data/extracted/disc` and `data/hdd0`. The title ID now comes from
     PARAM.SFO (`BCES00664`, category DG).
   - ✅ The game's one-time HDD install (`BCES00664DATA`, ~2 GB) completes, and
     it mounts `data00`–`06`.
   - ✅ All 18 SPU programs registered. The audio mixer keeps strings and float
     tables in .text, which needed `--allow-data-words` (patch 0002).
   - ✅ The Wws_Job SPURS policy module (a raw blob at `0x6F7380`, 11,648 B) is
     extracted, translated and registered (`tools/extract_spu_blob.py`,
     `HDFURY_SPU_BLOBS`). All five Wws_Job workloads now resolve it.
   - ✅ The audio mixer loops: its run-time DSP plugins run in the SPU
     interpreter (`SPU_INTERP_UNLIFTED=1`, now the game's default), and the
     wait on flag `0x01390700` is gone. ⚠️ A mixer cycle takes about 125–200 ms,
     far too slow for real-time audio; translating the plugins is a phase 5 job.
   - ✅ FIOS no longer deadlocks. The game feeds an SPU task through a
     CellSpursLFQueue, and ps3recomp had only the queue's initializer.
     `game/spurs_lfqueue.cpp` owns both ends through a host ring buffer:
     `_cellSpursLFQueuePushBody` (NID `0x8A85674D`) on the PPU, and hooks on the
     task's two-step pop (begin at LS `0x94B0`, end at `0x9398`), inserted into
     the generated SPU source at configure time (`HDFURY_SPU_HOOKS`).
   - ✅ The game reaches its front end. It loads all PSARCs, then runs
     "Language Selection" → "PreFMVConnect" → "Studio Logo" → "EpilepsyWarning",
     checks saves (none) and installs trophies. The Vulkan frame dump is still
     black (guest shaders are off; that's phase 4).
   - ✅ The 02.51 patch is mounted. `cellGameBootCheck` reports
     `CELL_GAME_ATTRIBUTE_PATCH` and `cellGamePatchCheck` succeeds when
     `<hdd0>/game/BCES00664/PARAM.SFO` has category `GD` (patch 0003), so the
     game finds and loads `data07`/`data08`.
   - ✅ The `stringtable.xml` open failures are harmless: none of the 9
     PSARCs (~11.7k files) contains one; the engine probes for optional
     overrides.
   - ✅ **First rendered screen:** with guest shader programs on (now the
     default), the frame dump shows the Health Warning dialog, correctly drawn
     and waiting for ⓧ. The main thread runs its frame loop at ~20 fps,
     waiting on RSX fences each frame. `HDFURY_WATCHDOG=<s>` reports where every
     guest thread is parked.
   - ✅ **Reaches the main menu with a real controller** (2026-11-30): an 8BitDo
     Ultimate 2 in XInput mode gets past the health warning, then FirstPlay →
     Save Warning → EULA → Update Announcement → Main Menu. The window opens by
     default (`PS3RECOMP_VK_WINDOW`), and startup to the warning is slow.
     Controllers that aren't XInput (e.g. the same pad in its Steam mode) wait
     for the SDL3 input backend (phase 5).
   - ✅ **A race loads and renders** (the track in 3D, ships on the grid). The
     freeze after the loading bar: Edge geometry SPU jobs fill command-buffer
     holes reserved as self-JUMPs, and the walker gave up after 50 ms
     (`GCM_PARK_GRACE_MS`) and skipped them. The game now waits up to 10 s, like
     the RSX would. `tools/drive-to-race.sh` drives the menus with
     `PAD_FILE` (closed-loop pad input) to reproduce this without a person.
   - ✅ The 12 SPURS job modules linked into the EBOOT (Edge geometry, the MP3
     decoder, …) are lifted at configure time (`lift_jobmods --engine-elf`).
     They load, match and verify correctly (by source EA at LS 0x4000), but
     most of their time used to run in the interpreter anyway: the job manager
     takes SPU interrupts (DMA-list stall-and-notify), and resuming at `srr0` or
     returning to a caller lands mid-function, where there was no lifted entry.
     Lifting with `--return-entries` (job modules via patch 0004, and the policy
     module via `PS3RECOMP_SPU_RETURN_ENTRIES`) cut interpreted SPU work in a
     race from ~14M to ~2M steps/s, but only for the first ~45 s of a race.
   - ⏳ **Race performance (next, on its own branch).** About 45 s into a race
     (probably where the intro ends and the countdown should start), presents
     fall from ~118/s to 0–2/s and the countdown never begins. Measured with
     `HDFURY_FPS=1`, `PS3_SAMPLE=<ms>`, `SPU_INTERP_STATS=<s>` and
     `tools/drive-to-race.sh`:
     the window/GPU are not the cause (0–5% of time in present), and the RSX
     walker never parks.
     - Ruled out: module eviction. Residency counters show every module that
       loads is resident and verified, with no evictions or rejections.
     - Found and fixed: job module 203 (`f976d268e0cf`, 66 KB) calls most of
       its functions through computed pointers, so its lifted span stopped at
       `0x82C8` and everything after ran interpreted. Those functions start
       with a load-address probe (`ila rX,+8; brsl rY,+8`), which
       `lift_jobmods --pc-probe-entries` (patch 0004) seeds; the span now
       reaches `0x13344`.
     - Found and fixed: interrupts taken at a mid-block pc (the interpreter
       yields anywhere) resumed in the interpreter forever. They are now held
       for up to 64 drain hops until pc is a lifted entry (patch 0005).
     - Together these halve interpreted SPU work in the slow phase (22M → 10M
       steps/s), but the collapse is unchanged.
     - In the slow phase the main thread is 100% in game code, busy-polling
       `cellSpursGetWorkloadInfo` (`func_00479C50`) until the frame's SPU jobs
       finish.
     - Found and fixed: most job modules had code past their lifted span
       (e.g. 208 stopped at `0x4270` of `0x5EC0`, 209 had 20 KB unlifted), and
       those functions are reached only through pointers. They are laid out
       back to back, so `lift_jobmods --linear-entries` (patch 0004) seeds the
       first instruction after each `bi $r0`, stopping at the module's data
       tail. No job code runs interpreted any more: interpreted SPU work in a
       race is ~2M steps/s, all of it the mixer's DSP plugins.
     - ⚠️ **The collapse is still there**, unchanged in shape: ~48 presents/s
       for ~55 s of the intro flyover, then 1–3/s; the countdown never starts.
       So SPU interpretation is not the cause. Ruled out: RSX parks, module
       eviction, SPU→PPU mailbox calls (none occur).
     - Ruled out: audio pacing. With the mixer's runtime-loaded DSP plugins
       skipped (a temporary experiment), the mixer runs ~95 cycles/s instead
       of ~1, the slow phase improves from 1–2 to 5–6 fps, but the countdown
       still never starts. So the slow mixer costs a few fps, not the hang.
     - Ruled out: Debug build. `windows-x64-release` (runtime optimised; a full
       build takes ~24 min) runs the intro at ~55/s and collapses at the same
       point to 3–4/s.
     - Ruled out: the FIOS LFQueue. `HDFURY_LFQ_STATS=<s>`: ~240 requests
       per 5 s while loading, ~10 µs queued→popped, ~3 ms per request; no
       file I/O at all once the race is running.
     - **Cause found: SPU compute.** The PPU main thread spins in
       `func_00479C50` until every SPU's progress counter on an 8-job list
       reaches the target. Once the flyover ends, only one SPU is ever on that
       list and the counter crawls. `SPU_PROF=<s>` (local patch 0006, a
       host-RIP sampler of the SPU threads, symbolized offline) shows the SPU
       threads 100% busy, with no time in OS waits. Most of it goes to job
       module 203 (`jobmod_f976d268e0cf`, entry 0x4030; vector float maths,
       probably Edge-style geometry) and the helpers it calls (`spu_shufb`,
       the exact-float helpers `spu__sse_mag`/`spu__sf_split`/`frest_ref`/
       `csflt_ref`, `spu_fcgt`), plus ~4% `__security_check_cookie`, and
       ~10% interpreter (the mixer's DSP plugins).
     - Module 203 runs **no jobs at all during the flyover** and ~2,000 per
       second (~1,000 per frame) as soon as the race view starts; each costs
       ~2.5 ms of host time. So the collapse is the game switching on a heavy
       SPU workload that the lifted SPU code is far too slow for, not a hang.
       (An earlier pc-based sampler called the SPUs "under-fed": it counted
       long lifted loops, whose pc never changes, as stalled. That was wrong.)
     - Measured: module 201's 128×64 tile loop costs ~2,500 host cycles per
       iteration (~110 SPU instructions, so ~23 cycles each; a real SPU does
       ~1). Cutting it short did not change fps (it is a small share).
     - Speed-ups so far, slow phase in the Release build:

       | Change | Slow phase |
       |---|---|
       | Release, as before | 3–4 fps |
       | + lifted SPU code built with `/GS-` | 6–8 fps |
       | + `HDFURY_SPU_FAST_FLOAT` (patch 0007) | 28–30, then 40–55 fps |

       The hot module-203 function compiles to ~23 x86 instructions per SPU
       instruction; a bit-exact `spu_fma` alone is ~150, the fast one ~11 (also
       ~10 on AArch64 NEON). Tried and backed out: a pass keeping SPU registers
       in C locals. The compiler keeps the `u128` union locals in memory, so it
       made the hot function bigger (4,182 → 5,276 instructions).
     - ✅ **Fixed: the freeze ~60–100 s into the race.** After the game adds
       `Wws_Job/MagstripWake` and plays "welcome", the RSX walker parked on an
       Edge command-buffer hole that no job filled, and the game froze (with
       the 10 s grace: 10 s at 0 fps, a burst of frames, again). The exact-float
       build froze at the same point. Traced with `GCM_HOLE_TRACE` and
       `SPURS_WKL_DUMP` (local patch 0008):
       - module 203 fills every hole (~50–70k fills/s); the stuck hole was one
         of its own and sometimes had never been filled;
       - the PPU spun in `func_004521C4` waiting for the GCM control block's
         `ref` (0x20002008) to reach 0x3351, a `SET_REFERENCE` behind the hole;
       - every workload had ready=0, no signal or flag, and was admitted ~73
         times per 2 s, finding no work: the job was invisible to the Wws
         job managers.
       ps3recomp's default SPURS admission also probes idle workloads and
       decrements a workload's ready count on every admission; the real kernel
       does neither. `SPURS_IDLE_PROBE=0` (real-kernel admission) cures it:
       5 minutes of race with no stall. `game/main.cpp` now sets it by
       default. The game races flawlessly on RPCS3-based emulators (ARMSX3,
       full speed on an AYN Odin 3 / SD8 Gen 4), which pointed at our side.
     - ✅ **The race plays.** It waits for CROSS once the track has loaded
       (the "countdown never starts" was mostly that, hidden behind the
       1–3 fps slow phase). `drive-to-race.sh` now taps CROSS and then holds
       it (accelerate). Frame dumps show the live race HUD: lap 1 → 2 of 3,
       6th of 8, ~337 km/h, the lap timer running. (The ~25–45 fps measured
       here was on a build that skipped SPU work; see the correction below.)
     - Seen in one 5-minute run without race input: after ~3 minutes the frame
       rate fell from ~50–60 to ~15. Not investigated yet.
     - ⚠️ **Correction (2026-12-01): the race speed above was not real.**
       Patch 0005's interrupt deferral dropped the pending SPU transfer and
       left the drain early, so host calls returned before their callees and
       Edge geometry work was skipped. That made the race look fast and made
       the track vanish (the "white-out"). With the deferral fixed (patch
       0005 now runs the transfer and looks again at the next hop) the race
       runs at **~2.5 fps** in Release, whatever the float mode.
     - ✅ **White-out fixed.** Under the corrected deferral it remained, and
       bisection (lift options, then fast-float helper groups via
       `HDFURY_SPU_FAST_FLOAT_MASK`) pinned it on the fast fma group: it
       rounded to nearest and ignored SPU number rules (denormal inputs read
       as zero, exponent 255 is a number up to 2^129). The fma group is now
       bit-exact (tested on a million lanes per value class), and fast float
       is off by default because it no longer buys speed on a correct build.
     - Tools added for this: `SPU_DIFF` (lifted vs interpreter differential
       check), `--pc-probe-only`/`--pc-probe-range` lift filters,
       `HDFURY_JOBMOD_LIFT_ARGS`, `SPU_IRQ_DEFER`. Lesson: always confirm a
       speed-up on a build whose output is verified correct; 3 repeat runs
       showed little variance, so one run per configuration is enough.
     - ✅ Audit of earlier work, on the corrected build (race fps measured from
       the race start; the intro's length varies run to run):
       - `--linear-entries` and `--pc-probe-entries` stay: race 7.3 fps with
         both, 1.7 without linear entries, 0.5 with `--return-entries` only;
         the track renders in all.
       - SPURS admission: the real-kernel rule (default) and the old one both
         run (7.3 vs 7.6 fps). The default stays, as the hardware does it.
     - **Bottleneck now: the RSX side, not the SPUs.** `HDFURY_THREAD_CPU=<s>`
       (per-thread CPU, in `game/main.cpp`): ppu main ~100%, the mixer's
       `spu job` ~100% (its DSP plugins in the interpreter), an RSX thread
       70–90%, the five SPURS workers ~55–65% each. `PS3_SAMPLE_MAIN`: 82% of
       the main thread is `func_004521C4`, the wait for the GCM `ref` to
       advance -- the game waits on the GPU. `HDFURY_THREAD_RIP=1` on the RSX
       thread: vertex remap build/hash ~29%, vertex fetch/decode ~18%,
       `eng_texture_content_hash` ~14%, big-endian f16/f32 compaction ~12%,
       topology indices/dispatch/FIFO ~16%. Next: cache converted vertex data
       and texture hashes across draws/frames in the Vulkan backend (phase 4).
     - Done: patch 0009 (contiguous-range vertex remap, 4-lane texture hash)
       took those out of the RSX thread's profile, but the frame rate did not
       move: the thread was mostly in win32u/ntdll/amdvlk64, i.e. waiting on
       the GPU. ps3recomp batches Vulkan draws only with `VK_DRAW_BATCH=1`;
       without it every draw, clear and texture upload was a submit plus a
       wait. Now on by default (`game/main.cpp`): race 7.3 → 8–15 fps,
       intro ~55 → ~100.
     - Remaining GPU round trips (each a full `vkWaitForFences`), measured
       per 2 s in the race: ~100 engine syncs (`submit_and_wait` from
       `rsx_draw_engine_guest_read`: render targets read back to guest memory
       when sampled with a reinterpreted format, NV3089 blits from a render
       target, depth sampled as a texture), ~20 each at batch start, present
       and draw-time ring pressure. Next: do those conversions on the GPU
       (blit/compute) instead of reading back; then make flushes wait only
       when a ring is about to be reused.
     - Breakdown of the engine readbacks (per 2 s in the race): ~74 colour
       render targets (~8.5 Kpx each) sampled as texture format 0x92
       (DEPTH16), ~70 depth surfaces (~2.7 Kpx each) sampled as textures, no
       NV3089 blits. Both are DEPTH16 sampling. The Vulkan backend has a
       colour `surface_view` but no depth equivalent and no compute
       pipelines, so a GPU path needs: a depth-aspect view of a depth surface
       sampled with RSX depth-texture semantics (and shadow compare), and a
       reinterpretation of an RGBA8 target as 16-bit depth (GPU copy via a
       buffer, or a decode in the shader).
     - Done (patch 0010): the depth case. The engine already had a GPU path
       for it (`eng_zdepth_as_color`), but only Metal implemented the
       backend's `depth_as_color`. The Vulkan one copies the Z16 target's
       depth (D32_SFLOAT on this device) into an R32_SFLOAT colour image on
       the GPU, in command order inside the draw batch, refilled per depth
       target; `surface_view` samples it. Not bit-exact (the contract's
       round(depth*0xFFFF)/0xFFFF vs the depth itself, within 1/131070).
       `PS3RECOMP_VK_DEPTH_AS_COLOR=0` turns it off. Race 11.2 → **18.9 fps**
       (11–40), intro ~115, rendering correct.
     - Left: the colour case, a 32x32 RGBA8 target at 0x02110000 sampled as
       linear DEPTH16 (texture 0xB2, pitch 512): two 16-bit texels per pixel
       from its byte pairs. Needs a shader pass (none exists yet).
     - Done (patch 0011): batches in flight. The RSX thread spent 30–44% of
       wall time blocked in `vkWaitForFences`, nearly all routine batch
       flushes (~80/s). Three slots (own command buffer, fence, rings,
       descriptor pool); a flush submits and moves on, waiting only for the
       next slot's previous submission; readbacks, the engine's sync, the
       present and resource destruction drain all slots.
       `PS3RECOMP_VK_EB_SLOTS=1` restores the old behaviour. Blocked time
       in submit-and-wait ~700 → ~9 ms per 2 s. **Correction (2026-12-02):
       no fps gain.** The 18.9 → 20.8 first reported compared runs from two
       sessions. Back to back, 1 slot vs 3 slots: 14.1 / 12.5, then (order
       reversed) 12.5 / 11.6. The second run of each pair is slower: the
       laptop slows over a session (thermal, most likely; intro 116 → ~104
       presents/s), so only back-to-back pairs in both orders count. Kept
       as neutral: the freed RSX-thread time isn't the limit, so the race is
       paced elsewhere (most likely SPU Edge hole fills → RSX → the PPU's
       GPU-wait loop).
     - The colour-as-DEPTH16 readback is now rare in the race (one
       `guest_read` of 0x02110000 in a whole run with
       `RSX_ENGINE_COHERENCE_LOG=1`), so it is not a lever any more.
     - Race profile (2026-12-02, exact build): the five SPURS worker threads
       and the mixer's `spu job` thread are each saturated, as is ppu main;
       the RSX thread is at ~69%. The race is SPU-bound. `SPU_PROF` over the
       race: Edge geometry (`jobmod_f976d268e0cf`) ~50% of SPU samples (top:
       0xD08C 14%, 0x7B00 7%, 0xD574 5%, 0x7D08 4%); the SPU interpreter
       (`spu_step`, `spu_decode1`, `spu_interp_run_until`, mostly the mixer's
       DSP plugins) ~20%; lifted-code lookups (`spu_lifted_lookup*`,
       `spu_lookup_memoized`) ~9%; float conversion and fix-ups (`spu_csflt`,
       `spu__x4_*_fix`) ~10%. `HDFURY_SPU_FAST_FLOAT=ON` measured A-B-B-A:
       no difference (exact 12.7 / 10.1, fast 12.6 / 12.2).
     - So the levers, by size: Edge geometry natively on the GPU (the
       experience-over-accuracy route; also removes the hole-fill path), a
       native audio mixer (frees a whole core), and cheaper SPU dispatch.
     - Edge, reverse-engineered (2026-12-02): module `f976d268e0cf` is
       PlayStation Edge Geometry (its error strings name vertex/index
       flavors, skinning, blend shapes, culling, the output ring and the
       command-buffer hole). Culling is the function at LS 0xCCC8 (its loops
       0xD08C/0xD574/0xD478: transform, divide by w, clip codes, fixed-point
       screen coordinates); the call at 0x683C passes the culling flavor in
       r4 (`shlqbyi $r4, $r97, 0` at 0x6834). The game uses flavors 2 and 3
       (~5:1); flavor 0 skips culling. Forcing 0 renders correctly and leaves
       the SPU workers mostly idle, but alone gains nothing: the extra
       triangles moved the work to the RSX thread, which spent ~2/3 of its
       busy time expanding vertices to float4 on the CPU
       (`rsx_vertex_fetch_many`, `rsx_compact_be_f16`, ...).
     - Done (patch 0012): raw vertex streams. A draw whose references are a
       compact range sends the guest's own vertex records to the GPU: each
       interleaved array is copied once, byte-swapped per 2/4-byte unit
       (SSE2 / NEON masks per 16-byte chunk), and bound with the native
       Vulkan format (half, snorm16, unorm8, sscaled, uscaled, float), so the
       vertex fetch decodes it. CMP32 (Edge's X11Y11Z10 normals, in 14-byte
       records) gets a binding of its own, expanded to snorm16x4 through two
       lookup tables. Anything else (frequency dividers, inline/immediate
       vertices) keeps the CPU path, as does any draw the backend refuses.
       >99% of race draws go raw; the RSX thread drops from ~58% to ~38%
       busy. `PS3RECOMP_ENG_RAW_VERTS=0` turns it off,
       `PS3RECOMP_ENG_RAW_STATS=1` counts it. Race A-B-B-A (Edge culling on):
       raw 13.2 / 11.0 vs CPU 11.4 / 11.3.
     - Done (patch 0013 + `HDFURY_EDGE_GPU_CULL`, default ON): Edge culling
       flavor 0 at lift time (`lift_jobmods.py --patch-insn`, which checks
       the old word and lifts the patched copy; dispatch still verifies the
       original bytes). With the raw path, A-B-B-A: culling off 13.3 / 12.3
       vs on 11.6 / 10.7, ~+15%. The laptop was hot (all ~11-13 fps).
     - `tools/apply-patches.sh` now finds how many patches are applied by
       reverse-applying them newest first on a scratch copy: 0013 edits lines
       0004 uses as context, so checking patches one by one broke.
     - Mixer check (2026-12-02): a temporary switch skipping every call
       into the mixer's interpreted DSP plugins (~450k per run) showed no
       gain (A-B-B-A 19.8 / 12.6 skipped vs 17.6 / 16.3 normal, drift
       dominating), and the mixer thread stayed ~85% busy without them: its
       own lifted code spins. Audio isn't costing frames on this laptop; a
       native mixer (and ending the spin) is for the ARM targets.
     - Done (patch 0014 + `PS3RECOMP_VK_DIRECT_PRESENT=1` by default): no
       drains. The RSX thread waited for every batch in flight ~80 times a
       second, ~25% of its time (per 5 s: colour snapshot 149 calls / 622
       ms, guest reads 248 / 424 ms, present 150 / 191 ms). Now:
       - The colour feedback snapshot is a copy in the open batch, not a
         submit and wait.
       - Deferred destruction: an image, view, buffer, framebuffer or
         pipeline released while a batch may use it waits in a graveyard,
         tagged with the next submission's generation, and is destroyed when
         a fence shows that generation done. It also fixes framebuffers and
         pipelines that were destroyed under submitted batches (patch 0011
         only flushed the open one).
       - The present only flushes: queue order and its first (all-commands)
         barrier order it after the batches. Direct present (upstream's
         opt-in) stops the CPU waiting for the frame at all.
       - SET_SURFACE_COLOR_TARGET NONE writes no colour (mask 0, no colour
         clear, not marked written). The shadow-map passes (0x020B0000
         128x128 and the 64x64 / 32x32 chain after it) are depth-only, with
         a colour surface at the depth's address; the engine counted it as
         written after the depth, so sampling the shadow maps as DEPTH16 read
         the unwritten colour back on the CPU (~56/s). They now sample the
         depth through `depth_as_color` on the GPU.
       Drains left: `eng_zdepth_to_guest` ~5/s (~2% of the RSX thread).
       Race A-B-B-A against the previous build: 21.9 / 19.4 vs 13.5 / 12.5
       (~+59%).
     - Race profile after the drains (2026-12-04, ~35 fps cool): ppu main and
       the mixer saturated, SPURS workers ~72%, RSX thread ~57%. The main
       thread is mostly waiting: 52-55% in `func_004521C4` (its wait for the
       RSX reference), 12-15% in `func_00479C50` (a spin on eight 16-bit
       SPU-job progress counters, no sleep); about a third of a core is game
       work. The race is latency-bound through the PPU -> SPU (Edge) -> RSX
       walker -> GPU chain, not short of CPU.
     - Done (patch 0015): wake the FIFO walker when an SPU transfer fills the
       hole it is parked on. The port's walker loop waits up to 4 ms between
       passes unless kicked, and an SPU hole fill never kicked it, so a hole
       Edge filled late cost up to a timeout (~270 parks/s). `GCM_HOLE_WAKE=0`
       turns it off. A-B-B-A: on 24.9 / 21.9 vs off 21.9 / 21.5 (~+8%).
     - Park timing (temporary instrumentation): ~800 parks/s (~22 a frame),
       60-70% resolved within 0.2 ms, a tail of 0.5-4.5 ms; ~20% of the
       walker's time parked, plus ~40 full 4 ms idle timeouts a second.
       `PS3RECOMP_GCM_PPU_PUT_KICK=1` + `..._SPU_PUT_KICK=1` (both opt-in
       upstream) cut the timeouts to a few, but the walker then just parked
       longer (~36% of its time) and fps didn't move: the walker waits on
       Edge. Kernel admission isn't the delay either: polling instead of the
       SPURS kernel's 1 ms wait, A-B-B-A 23.2 / 18.9 vs 21.6 / 21.6. And the
       SPU threads are idle ~58% of the time (outside the executable in
       `SPU_PROF`). So Edge's holes arrive late without the SPUs being busy:
       the latency is in the job chain itself (when the PPU pushes jobs, how
       long each takes), not in capacity or wake-ups.
     - Frame timeline (temporary `GCM_TIMELINE` event ring: put stores, SPU
       fills, parks, fences, ref polls; one second of race, ~34 fps): one
       fence per frame. When the walker reaches it, the main thread moves put
       to the next frame (a small block that jumps to that frame's command
       list) within 0.05 ms, then polls the ref for the whole frame. The
       walker then follows the frame as five SPURS workers fill its ~1,500
       Edge holes over ~80% of it (~70 us of SPU time a job). **The frame
       time is Edge's throughput on five SPU threads.** The "idle" SPU
       samples were other SPU threads; the workers are 72-100% busy. The
       game's SPURS instance has 5 SPUs and Edge keeps per-SPU resources, so
       more workers isn't an option.
     - Walker CPU after the raw vertex path: ~40% index handling (remap,
       topology rewrite, per-index refs). Done (patch 0016): raw index
       buffers. An indexed triangle list from one run uploads the guest's own
       16/32-bit indices (byte-swapped in bulk) and draws with
       `vertexOffset = -lo`; one pass finds the range. Falls back for other
       topologies, restart values present, several runs, wide ranges or a
       backend refusal. `PS3RECOMP_ENG_RAW_INDICES=0` turns it off.
       A-B-B-A ~+2% (within noise): the walker just parks longer on Edge.
     - Done: fast float on by default (`HDFURY_SPU_FAST_FLOAT`, patch 0007,
       bit-exact). Edge's hot loop 0x7B00 compiled to 2,682 x86 instructions
       for 76 SPU ones exact, 1,883 fast. A-B-B-A 26.7 / 23.4 vs 21.2 / 21.2
       (~+18%). Also patch 0017 + `HDFURY_SPU_LS_READ_DIAG` (default off):
       compiles the local-store read diagnostics out of lifted SPU code
       (their gate was a may-write call on every LS read; ~5% fewer
       instructions in that loop).
     - Next: lifted SPU code quality is now the lever (37x instruction
       expansion in Edge's loop even before the float work): keeping SPU
       registers in host registers within a function, the remaining
       write-diagnostic calls, dispatch lookups. Or native Edge.
     - Native Edge: decided 2026-12-05. Clean reverse engineering from the
       game's own module, never copying code; the lifted module is the oracle
       (differential tests, job by job), and any job the native code doesn't
       recognise keeps running lifted. If stuck, stop and ask before
       consulting anything else.
     - Edge job inventory (`HDFURY_EDGE_INVENTORY=<file>,<delay s>,<max>`,
       game/edge_inventory.cpp; observer hooks in the job module at LS
       0x6500, the job's main function, and 0x6830, its call to culling).
       10,000 race jobs (~23,000 a second, ~560 a frame):
       - The job wrapper gets r3 = 0xDBD780 (shared state, main memory),
         r4 = the command-buffer hole's EA (0x40xxxxxx), r5/r6 small
         offsets or sizes, r7-r9 floats near 1/128, r10 = 0. It DMAs its
         real inputs itself.
       - Edge's context (LS 0x3F680 at the culling call) starts with a
         16-byte configuration: `83 hh 10 10 10 10 10 00 | nv:16 ni:16 |
         FFFFFFFF`. hh x 16 is the hole size (112-272 bytes, the hole-fill
         sizes seen in the timeline); nv/ni the vertex and index counts
         (8-1,360 vertices, ~2.2 indices a vertex). **Every job has the same
         format bytes** (all 0x10, skinning-matrix format 0): one vertex and
         index format family, no skinning.
       - Then input-stream pointers (+0x10-0x1C, +0x50-0x5C), a 3x4 transform
         at +0xA0 (identity for 63%: static geometry), a 4x4 view-projection
         at +0xE0, the viewport at +0xD4 (1280x720, and 512/256/128 for the
         shadow-map passes), the screen transform at +0x120, pass flags at
         +0x140, and a stream layout at +0x15C/+0x160 (`1/01000000` or
         `3/01020900`: likely one vs three vertex streams). Culling flavor
         2 for the main view, 3 for the shadow passes.
       - So the native version needs one input format, one index scheme,
         one output format, two stream layouts and the pass variants.
         Next: the input vertex format and index compression, from the code
         that reads the streams.
     - Edge input format, part 1 (local-store snapshots at four points of
       the job, `HDFURY_EDGE_LSDUMP`; scripts in tools/edge-re/):
       - Phases: the job manager hands over buffers (0x65CC-0x664C,
         indirect calls through the job's argument block), `0x96F0` builds
         Edge's context, `0x124D0(context, r82, ...)` decodes the vertices
         (and `0x12600` follows), then culling. The raw stream is in local
         store before the main function starts.
       - The job's parameter block (`r84`, LS 0x3F600): shared state EA,
         hole EA, position scale (3 floats, +0x10), position offset (3
         floats, +0x20), a count (1 or 3, +0x30), record stride (+0x34: 14,
         18 or 22 bytes).
       - Vertex stream (`r82`): interleaved big-endian records of that
         stride; position = three int16 at offset 0, decoded as
         int16 x scale + offset per axis (single precision). **15,752 of
         15,752 vertices in 24 jobs match Edge's decoded table exactly.**
         The rest of a 14-byte record looks like a packed normal (32 bits)
         and two half floats; 18 and 22 add attributes.
       - Normals: in static jobs the normal table matches the 32-bit word at
         record offset +6, X11Y11Z10 (x in the low bits) with the PS3
         rule (2c+1)/(2^n-1), exactly (tools/edge-re/match_attributes.py).
         The other tables at the culling call hold derived data (world-space
         positions, normals with a plane-distance-like w), not decoded
         inputs; attributes culling doesn't need (likely the half-float
         pair at +10) probably pass through to the output untouched.
       - So what must be reproduced exactly is Edge's **output**: the vertex
         records it writes to the ring, the index list, and the hole's
         commands. Next: capture those per job (the job's DMA puts) and
         compare them with the input records; then index decompression.
     - Edge output (every PUT a captured job makes, via a runtime PUT
       observer, patch 0018; tools/edge-re/output_shapes.py). For all 24
       jobs:
       - **Edge outputs no vertices.** The RSX reads positions, normals and
         the rest straight from the game's own vertex buffer in main memory
         (the 14/18/22-byte records; what the raw vertex path already sees).
       - It outputs a **16-bit index list** to the ring: exactly the job's
         index count x 2, rounded up to 16 bytes (culling off: every
         triangle).
       - Most jobs also output **one 4-byte value per vertex**, bound as
         vertex attribute 3, 4 or 5 (format 0x444: 4 x unsigned byte, stride
         4). It is computed, not copied: `ffffff00` for most vertices, and
         smoothly varying values (`84210d84`, `c9321484`, ...) for tens to
         hundreds of vertices in some jobs. Likely per-vertex dynamic light
         (ship glow, weapons on nearby track). Four of 24 jobs have none.
       - The hole: that attribute's format and offset (`0x174C`-`0x1754`,
         `0x168C`-`0x1694`, when present), `0x1714 = 0`, the index array
         (`0x181C`, `0x1820`), begin triangles (`0x1808 = 5`), indexed draws
         (`0x1824` x n), end.
       - Left to work out: what the per-vertex term computes, the input
         index compression, the ring allocation (where outputs go), and the
         draw splitting in the hole.
     - Direction (user, 2026-12-05): not pretending to be a PS3. Do what the
       game needs, mostly faithfully, in the way that suits the target
       hardware; the SPU side should eventually go away, so no effort on a
       faster SPU copy of something being replaced. Most of Edge is PS3
       plumbing we don't need (job manager, DMA, local store, ring, holes,
       SPU culling, storage formats). The game-visible parts: the job
       completes for the job manager, the draw lands at its place in the
       stream with the right indices and per-vertex term.
     - Repeat rate (`HDFURY_EDGE_REPEAT=<delay s>,<seconds>`, a key per job
       from its configuration, parameters and vertex records): ~50% of
       jobs repeat an earlier input; ~37% of vertices are in jobs with new
       inputs, static geometry included. Among jobs whose configuration and
       parameters repeat exactly, 55% have different vertex data, but only
       ~10% of their records differ, at every byte offset (positions too).
       The data is complete when hashed (the input region doesn't change
       between 0x67E8 and culling). So some vertex buffers are rewritten a
       few records at a time every frame, by something else (PPU or another
       job): baked lighting, animated track parts or LOD blending are
       candidates. Index conflicts (same key, different index list) also
       occur: the index input belongs in any memo key.
       Next: find what writes those vertex buffers (the job's GET addresses,
       and who writes them), before choosing between memoising and a
       straight native implementation.
     - **The index list isn't compressed.** In every captured job the exact
       list Edge outputs is at LS 0x14800 when the job starts (plain
       big-endian u16), and with culling off Edge sends that same buffer
       to the ring (tools/edge-re/index_source.py). Nothing to decompress
       or memoise.
     - A job's inputs (GET observer in patch 0018; job_inputs.py): the Edge
       module's own code (~67 KB, fetched again for every job), the index
       list and the vertex records, both from the RSX-visible part of main
       memory (0x4xxxxxxx: the GPU can read them in place), plus the
       parameter block and job state.
     - So with culling off, Edge's whole job is: copy an index list the GPU
       could read where it is, compute the per-vertex term, write a few
       commands into the hole. **The native replacement:** at the job's
       start, write the hole's commands with the index array pointing at
       the game's own index list (no copy, no ring), compute the per-vertex
       term natively (later on the GPU), and complete the job for the job
       manager. What's left to reverse-engineer: the per-vertex term, the
       hole's exact layout (draw splitting, `0x1714`), and how a job signals
       completion.
     - The hole's layout (tools/edge-re: captured holes): when there's a term,
       its array format and offset (`0x1740 + 4*slot = 0x444`, `0x1680 +
       4*slot`); `0x1714 = 0`; the index array (`0x181C` offset, `0x1820 =
       0x11`: main memory, u16); begin triangles (`0x1808 = 5`); draw
       arguments under non-incrementing `0x1824`, each `(count-1)<<24 |
       first`, 256 indices apiece; end (`0x1808 = 0`); NOPs to the hole's
       size. The term is present when the parameter block's +0x38 is set;
       its slot follows the record stride (14 -> 3, 18 -> 4, 22 -> 5). A job
       ends through the main function's epilogue (0x68E0: link register at
       sp+0x4C0, a 1,200-byte frame, r80-r97 and r126); the job manager
       does the rest.
     - **Experiment: `HDFURY_EDGE_NATIVE=1` (game/edge_inventory.cpp, off by
       default).** At 0x67E8 the port writes the hole itself (index array
       at the game's own index list, found by the GET into LS 0x14800; the
       per-vertex term as a constant "unlit" 1,1,1,0 through the
       attribute's constant value, array disabled), does the epilogue and
       ends the job: no SPU code past Edge's context setup, no ring, no
       DMA. 1.86M of 1.86M race jobs went native (5 fell back), rendering
       intact apart from the missing dynamic vertex light; SPU hole fills
       fell from ~3M a run to ~12. Race A-B-B-A: **47.4 / 32.5 vs 31.1 /
       26.9 fps (~+38%)**. To ship it: the real per-vertex term.
     - The per-vertex term, from captures (`HDFURY_EDGE_LSDUMP` now takes
       `,<every>` to sample jobs across time, and records the GETs after
       the job starts in `.gets2`; tools/edge-re/light_*.py):
       - It is lighting from a **light list** the job fetches after its
         start: the EA in the parameter block's +0x38 (0x00A6C880 /
         0x00A6D880, double-buffered per frame), 32 bytes per light,
         3-4 lights: position (x, y, z, 1), colour (r, g, b; e.g.
         40/10/4, 30/6/0.1, 296/74/29.6, 700/50/0), and a float `w`.
         The same light can appear twice with `w` and `1/w`.
       - Deterministic: identical vertices get identical values.
       - **Colour, exact** (2,010 of 2,010 lit vertices): bytes 0-2 =
         R x C / max(C) for the lighting light, R in 128..255.
       - **Lit mask, ~96%**: a vertex is lit when it faces a light
         (N.L > 0, N the vertex normal rotated to world space, which is
         Edge's table at context +0x14) and is within a radius; r =
         max(w, 1/w) gets ~4% wrong, so `w` means something else.
       - **A ~ 134.4 + 3.95 N.L - 10.45 d/r** (mean error ~1.7);
         unlit = ff ff ff 00.
       - **R (the intensity) is unexplained**: no correlation with distance,
         N.L, a specular term, or the record's bytes.
       - Read from the code instead (0x6DA0 block of the main function,
         0x7118-0x7DD8; tools/edge-re/light_model.py):
         - The record's fourth position float is a falloff exponent p, the
           last float the radius R. Parameter block +0x30 is a flag word:
           bit 1 = light in world space (positions and normals through the
           context matrix at +0xA0, columns; normals renormalised).
         - Lights whose sphere misses the vertex bounding box are dropped;
           the kept ones are compacted in place with R rewritten as 1/R
           (which is what the "reciprocal pairs" in earlier captures were).
         - acc += C x max(N.L, 0) x max(1 - d/R, 0)^p. For p != 1 Edge's
           light direction is normalised per lane (component k divided by
           the length of components k..k+2 of (L - P, p - 1)): kept.
         - Encoded as a shared exponent: the largest channel's float
           exponent e; rgb = channel x 2^(134 - e); a = e + 2; no light =
           ff ff ff 00. R "noise" was the mantissa.
         - From job-start data only: 5,413 of 5,538 lit vertices to the bit,
           110 within one step, 15 off (SPU reciprocal estimates, pow).
       - Native lighting: HDFURY_EDGE_NATIVE computes it on the CPU into a
         16 MB guest ring mapped for the RSX (local patch 0019: host-side
         guest allocation and IO mapping); jobs with nothing lit keep the
         constant. HDFURY_EDGE_VERIFY=1 runs Edge lifted and compares what
         native would have written: triangles identical, lit masks identical.
       - The green stand glass: opaque with native Edge, see-through over the
         crowd on the lifted path. RPCS3 (after its shaders compile) shows
         it opaque: the lifted path was losing the glass; native is right.
       - **Native Edge is the default** (HDFURY_EDGE_NATIVE=0 for lifted).
     - Race profile after native Edge (2026-12-05, ~50 fps): ppu main 98%
       (~37% waiting for the RSX reference, ~17% spinning on SPU job
       counters), the mixer's spu job thread 98%, the RSX thread ~73% and
       on the critical path, SPURS workers 50-64% (74% of SPU samples
       idle). The RSX thread: per-draw index rewriting ~33%, vertex
       byte-swap copies ~18%, texture hashing ~14%.
     - Done (patch 0020): contiguous index runs of a draw merge as they
       arrive (they are one stream), so Edge-style 256-index pieces take the
       raw-index path: 1.69M of 2.23M raw draws in a race, and the index
       rewriting left the RSX profile. PS3RECOMP_ENG_MERGE_RUNS=0 turns it
       off. A-B-B-A: off 53.2 / 53.1, on 56.4 (+6%; the other "on" run's
       race window started early and is left out).
     - Next on the RSX thread: vk_raw_copy (now ~22%), FIFO parsing (~16%),
       texture hashing (~13%), fragment-program reads and hashes (~14%).
     - Other craft and trails slow the race (2026-12-09, branch perf/trails):
       per frame, slow frames (over 20 ms) carry ~1,150 draws against ~700,
       and the walker spends ~17.9 ms on them against ~9.8 ms: ~18 us per
       extra draw. The extra draws are nearly all opaque Edge geometry
       (triangles, s32k positions, blend off): ship and scenery meshes in
       256-index pieces. The blended trail draws themselves add only a few.
       The game flips with two display buffers, so with the vsync stall a
       frame over 16.7 ms shows for two vblanks. A one-deep flip queue
       instead (hold before a flip only while the previous one is in this
       vblank) gained no fps, back to back with the strict stall, and its
       frame timing matched far worse (698 vs 1,120 of ~1,340 frames): not
       adopted. Per-draw cost is the lever.
       - RSX thread sampled (patch 0031 names modules outside the exe and
         their exe caller; tools/sample-sym.py): ~36% idle in frame_clock,
         ~8% in getenv from vk_zp_setup, which ran it before every draw
         (patch 0030 fixes that), vk_raw_copy ~5%, the FIFO walk ~4-6%,
         fragment-program reads and hashes ~6% (every draw has its own FP
         copy: constants are patched into the microcode), texture hashing
         ~3%, the AMD driver from vk_eng_draw_impl ~3%.
     - The quake (track lift) slowdown (2026-12-10, branch perf/quake-depth;
       HDFURY_FORCE_WEAPON=quake reproduces it). Per frame with the game's
       quakes-in-progress counter: the RSX thread's time went from ~13 ms
       to ~24 ms in quake frames with fewer draws (~810 vs ~1,010), so a
       fixed cost; sampled, it was waiting for the GPU (vk_eb_wait_inflight
       3% -> 17%), but GPU timestamps (RSX_GPU_PROF) showed the GPU only
       22-38% busy either way. The cause was a full GPU drain about once a
       frame: a draw samples the 2560x720 Z24S8 depth target as a linear
       A8R8G8B8 texture, and the Vulkan backend's depth_as_color only
       converted DEPTH16, so the engine stored the depth through guest
       memory (drain, read back, convert on the CPU, re-upload). Patch 0032
       converts it on the GPU (copy to a buffer, a compute pass packs the
       texels in place, copy to an RGBA8 image) and adds the compute stage
       to the HLSL compiler. Back to back, in forced-quake races, RSX-thread
       time per frame: 15.7/14.7/19.0 ms (0/1/2 quakes in progress) against
       29.7/31.7/45.6 without; a second pair 25.8/26.9/22.1 against
       30.3/34.0/39.0 (the machine slowed between the pairs). The "0 quakes"
       frames there are mid-quake races too (a wave can still be on screen
       with the counter at 0): in a normal race the engine drained for it
       only 0-6 times a second, so it is not a per-frame cost outside quakes.
       - On the Legion Tab (Adreno 750, system driver) none of that ran until
         2026-12-30: the driver failed to build the compute pipeline
         (VK_ERROR_UNKNOWN), so every quake took the old way. Its compiler
         takes `((d >> 8) & 255) | ((d & 255) << 8)` for a byte swap and
         fails to link it, in any shader; the same with `+` builds
         (patch 0079). Forced quakes: ~45 GPU drains/s to none.
       - Glslang's HLSL front end here ignores [[vk::image_format]] (an
         RGBA8 storage image comes out Rgba32f) and maps a plain
         [[vk::push_constant]] struct into a uniform block at binding 0; the
         AMD driver crashed in vkCreateComputePipelines on that. Use
         [[vk::push_constant]] ConstantBuffer<T>, and buffers over images;
         check with glslangValidator -D -V -S comp and spirv-dis.
     - GPU syncs (2026-12-10, branch perf/sync-stats, patch 0033). Every
       GPU-to-guest-memory round trip ends in a full GPU drain, so the
       detector counts drains: RSX_SYNC_STATS=<s> prints drains per second
       by site (engine: depth or colour sampled through guest memory, guest
       reads tagged by caller -- NV3089 blits, the writeback's synchronous
       fallback; backend: each synchronous submit, by function), and a
       "[rsx-sync] slow path" line is printed once per new case whatever
       the switch. Swept boot -> menus -> Talon's Junction race: no slow
       paths at all; every drain was the backend creating a resource
       (texture, colour or depth target) and waiting for every batch in
       flight to run one layout transition -- 6.8/s on average, 2-6/s
       racing, ~52/s as the race starts. Those commands now go into the
       open batch (PS3RECOMP_VK_SYNC_CREATE=1 restores the wait): 0 drains
       a second after boot. Hitches over 50 ms in a race A-B-B-A: 2 / 27 /
       45 / 50 (new / old / old / new) -- inconclusive, the machine drifted.
       Not yet swept: other tracks, Zone, Elimination, Detonator, photo
       mode, replays.
     - Audio glitches at slowdowns (branch audio/glitches): the game's main
       port ring is 8 blocks (2048 samples, 42.7 ms at 48 kHz) and MultiStream
       writes only 2-4 blocks ahead. The WASAPI path kept its whole ~60 ms
       device buffer full, so it read the ring ahead of what had been
       written. Patch 0025 keeps AUDIO_QUEUE_BLOCKS (default 4, 21.3 ms)
       queued; the mixer's lead went to 3-5 blocks (16-27 ms). main.cpp also
       raises the SPU mixer and Audio MS Update threads to highest priority
       (HDFURY_AUDIO_PRIO=0 off). By ear: less glitching, still occasional
       stalls longer than the lead. Expected to improve as SPU work moves
       native; if not, make the output tolerate a late block (wait briefly or
       time-stretch instead of playing silence). The AUDIO_RATE hole counter
       can't tell a late block from real silence.
       Measured (2026-12-10, patch 0034): with AUDIO_RATE, a consumed block
       gets a sentinel in channel 0 of its first and last frame, so a block
       read with it still there was never written ("late"). The WAV of the
       final mix confirmed late blocks are the audible gaps, block for block;
       the WASAPI sink itself never underran. Cause: MultiStream's mixer. Its
       PPU "Audio MS Update Thread" signals the mixer SPU task (taskset
       0x0138ED80) every 10 ms for two blocks (10.7 ms of sound); the task's
       round took 2.5 ms in the menus and ~11 ms in a race (AUDIO_ROUND_LOG=1,
       p50) -- CPU-bound on its host thread (76-92% of a core), not waiting.
       Over budget every round: up to ~130 gaps every 5 s, worse at a lower
       CPU clock. Not SPURS contention (the slots were idle), not the timer
       resolution (1 ms already).
       Profile (PS3_SAMPLE=1 PS3_SAMPLE_DRAIN=1 PS3_SAMPLE_TASK=1
       PS3_SAMPLE_RVAS=<file>, symbolized): the native DSP effects
       (ms_dsp_native.cpp) emulated SPU float rounding bit for bit for the
       shadow check; plain float arithmetic outside shadow mode
       (HDFURY_MSDSP_EXACT=1 restores it) took the round from ~9 to ~7 ms.
       The rest is the recompiled mixer itself: spu_func_000030D8 ~17%, then
       C000, 5298, 53B8, 5178, 8E2C at 5-8% each (voice mixing/resampling,
       not yet identified), plus a little still interpreted. Next: native
       versions of those, as for the DSP plugins -- this matters even more on
       a slower ARM core.
       Identified (branch audio/mixer-native): 30D8 decodes one PS-ADPCM
       (VAG) frame; the loop at BFAC/C000 is a 4-point Catmull-Rom resampler
       of 16-bit PCM; 8E2C/8ED8 are buffer fills; 4DB0-5BB0 (driven by 5800)
       a 1024-point radix-4 FFT, purpose not yet known. The first three are
       native (game/ms_mixer_native.cpp), written from the format and the
       algorithm, reached by SPU entry hooks -- which can now continue at a
       given address instead of returning, so a loop can be replaced and run
       on into its exit block. HDFURY_MSMIX=shadow runs both and compares:
       VAG worst 2.8e-6 relative RMS, resampler 1.5e-7 (bar: 5%). A-B-B-A
       in a race at ~185% clock: round p50 9.2/8.9 ms lifted, 6.6/6.7 native;
       p90 11.6/10.4 -> 8.0. Next: what the FFT is for, then the FFT.
       The FFT (branch audio/mixer-fft) is the mixer's output stage
       (0x5678, called from 0x8498): once a round per output channel (8), it
       turns the channel's half-spectrum into 512 samples -- unpack and
       mirror it (conjugate-symmetric), a 1024-point complex FFT with the
       real/imaginary arrays swapped (an inverse done forwards), then
       overlap-add of the real half, scaled by 1/1024. So the mixer works in
       the frequency domain. Only the FFT (0x5560: forward, natural order,
       in place; established by comparing against reference DFTs) is
       native; the glue stays lifted. Shadow: worst 7.7e-7 relative RMS.
       A re-profile of the mixer thread in a race (all of the above native)
       had it idle 70% of the time; the largest lifted work left (~28% of
       its busy time) was a second entry into the same FFT, 0x5B90 (from
       0x5D88, under 0x5C70): its first stage never reads the imaginary
       array, so it is a real signal's forward transform -- the voice side
       of the frequency-domain mix, ~48 a round (about one per voice), 6x
       the output stage's. Native as well (branch audio/mixer-rfft); after
       it only r1 and r80 are read before being written (out/raw/live.py).
       Shadow: worst 8.1e-7 over 268k transforms. A-B-B-A (lifted/native),
       HDFURY_MSMIX_OFF=rfft for the lifted runs: round p50 4.8 -> 4.0 ms,
       p90 5.8 -> 4.8 at 208/205% clock; the second pair 4.8/6.4 native at
       180% against 6.1/8.1 lifted at 165% (the clock fell, so that pair
       overstates it). Still open: whether WipEout ever applies a
       non-flat per-voice response (filtering or reverb) in that domain.
       Not working on silence (2026-12-28, branch audio/mixer-cheaper). In a
       race 85% of the forward FFTs and 64% of the output ones had nothing but
       zeros in, and so did 68% of the compressor's calls and up to half of
       the equaliser's: each is now recognised, and only its state kept up.
       Also native: a voice added into a channel (four copies of one loop,
       0xF728/10578/11FE0/122D0; nothing to do at gain 0, which with stereo
       output most are), the reverb's aux return, and the plugins' entry
       calls (three stored words, ~3.5 us each interpreted). Fills are one
       memset. Shadow: mix 1.1e-7 over 1.26M calls; aux return and para EQ
       exact; entries 300,000 of 300,000. Old and new switched every 2 s
       within one race, the mixer thread's own cycles (AUDIO_ROUND_LOG, patch
       0077): 37% and 27% fewer in two races. Wall time per round, or two
       separate races, told nothing: the laptop's clock moved by more. The
       profile is flat now; the largest is the reverb, 3% of the thread's
       time.
       Tried and dropped: waiting for a late block while the device queue has
       slack. The mixer is short on throughput, not jittery, so waiting only
       drained the queue and traded gaps for device underruns.
     - The autosave-screen stall (found 2026-12-08): game logic, not
       presentation or threading. After the profile autoload the save
       manager (update 0x00172D6C, state +0xF0, timer +0xFC) shows the Save
       Warning and redirects to the main menu after 5.0 s or on CROSS. With
       CROSS already held on the frame the redirect becomes possible (pressed
       just before "auto load profile success"), the flow goes EULA -> Update
       Announcement -> back to Save Warning and stays there (state 2 -> 1 via
       the entry selector around 0x00172730, which matches on the redirect
       flag +0xF4); every later press is ignored. The save manager and the
       screen switches run on the same game thread. Repro:
       HDFURY_PRESS_AFTER_PROFILE=0 (game/autosave_probe.cpp presses CROSS 0
       ms after the message; out-of-tree out/autosave_probe.sh) stalls 2/2;
       +100 ms and later never did. The race driver (tools/drive-to-race.sh)
       pressed every 2 s and sometimes hit it; it no longer presses from the
       studio logo to the main menu (those screens advance by themselves).
       Open: whether a person can hit it on hardware (same window: CROSS
       down as the load finishes); a guard in the port would need the
       selector understood first.
     - Zero-copy vertices are OFF by default (main.cpp sets
       PS3RECOMP_VK_ZERO_COPY=0; =1 re-enables): read in place, a vertex
       buffer can be rewritten by the game after the RSX thread has written
       the label saying it is done with it but before the host GPU has run
       the draw (a frame or more later). The menus rebuild UI geometry every
       frame and showed it worst (spiky streaks on ship select, especially at
       slowdowns); a few times in races. To bring it back safely: zero-copy
       only buffers the runtime's write-watch shows unwritten across several
       frames (static meshes); copy dynamic ones through a per-frame ring.
     - Done (patch 0021): zero-copy vertices. With VK_EXT_external_memory_host
       (the instance now asks for Vulkan 1.1) each RSX IO mapping is imported
       once as a vertex buffer, and a raw binding inside one is bound in
       place: no copy, no CPU byte swap. Its attributes are fetched as
       unsigned integers and the vertex shader swaps and converts them
       (snorm16, half, sint16, float32, unorm8, uint8, CMP32 with the copy
       path's rounding); each such layout gets its own vertex module, rewritten
       from the pipeline's HLSL (layout slot i = the i-th declared input,
       named after its RSX register). Anything it can't describe, or a
       device without the extension, keeps the copy. PS3RECOMP_VK_ZERO_COPY=0
       turns it off; PS3RECOMP_VK_ZC_TYPES (mask of RSX vertex types) and
       PS3RECOMP_VK_ZC_SNAPSHOT=1 (decode in the shader, copy at record time)
       are diagnostics. In a race ~90% of raw draws read in place;
       vk_raw_copy fell from ~22% to ~4.5% of the RSX thread (the rest is
       index lists).
       - Measured with the laptop throttling (~30 fps all round): A-B-B-A
         copy 32.0 / 26.9, zero-copy 29.1 / 25.7, no gain. In that state the
         main thread and the mixer's interpreter thread are saturated and
         the RSX thread has slack, so the saving doesn't reach the frame
         rate. Re-measure cool; it matters more where CPU is scarce (ARM).
     - Audio (in progress, branch native/audio-dsp): the mixer thread (the
       MultiStream SPU, image 506692475) spends a core interpreting ~14M SPU
       instructions/s of DSP plugins. MultiStream is linked into the EBOOT;
       its plugins (mstream_dsp_*.pic) are small SPU ELFs packed in the EBOOT
       (code segment at vaddr 0x80). The game loads the ones it uses into a
       heap pack; the mixer DMAs a 12 KB window of it into LS 0x37000 and
       calls each plugin's entry (+0x90/+0x98 from its base) and process
       function. Code loaded at run time isn't lifted, so all of it is
       interpreted.
       - The race chain: window A = aux_send 0x37000, aux_return 0x37A00,
         filter 0x37E80, a flanger 0x38400 (first taken for a front end of
         the 10 KB I3DL2 reverb, which is window B; native since 2026-12-30), para_eq 0x38D00, softclip 0x39400;
         window C = multi_compressor. The reverb is the hot part.
       - Every process call is (r3 in, r4 out, r5 params, r6 state, r7 mixer
         context); params begin with their main-memory address (the game
         writes them: cellMSCoreGetDSPParamAddr). Two call sites: per bus
         (lr 0x4130) and master (lr 0x4240). E.g. filter params 24000 Hz,
         Q 0.707, gain 1; para_eq state holds biquad coefficients.
       - Tooling: patch 0022 g_spu_branch_hook (a port hook on SPU indirect
         branches; returning nonzero does the callee's work) and
         PS3RECOMP_SPU_EXTRA_FUNCS; HDFURY_MSDSP_TRACE (ms_dsp_native.cpp),
         HDFURY_AUDIO_GETS (audio_inventory.cpp), HDFURY_THREAD_RIP_NAME.
       - Lifting the plugin windows as overlays hung the intro (stale
         dispatch); off. Instead the chain is native behind the hook
         (game/ms_dsp_native.cpp, HDFURY_MSDSP=native|shadow): each plugin
         is recognised by its 16 header bytes at (pc - process offset); shadow
         mode computes the native result and compares with the plugin's at
         the mixer's next hooked branch. A native call returns r3 = 0 with pc
         at the return address (left at the plugin, the caller re-dispatched
         it with r3 as input and the mixer stalled).
       - Native, all checked in shadow over a race: soft clip; filter and para
         EQ (the same DF1 biquad core; the planar buffer runs as one stream,
         channel 1 from channel 0's tail, only channel 0's end kept);
         multiband compressor variant 1 (512 interleaved complex bins, one
         48-byte record per band: an RMS detector whose software-pipelined
         loop mislabels bins 16k+8..15 as 16k+16..23, and a gain stage with
         attack/release); aux send (input copy + input x level into 4 KB slot
         buffers); I3DL2 reverb (silence fast path, then the full call). The
         multi_compressor_ variant's gain stage, aux return and the I3DL2
         front end stay interpreted (small).
       - The I3DL2 reverb was reverse-engineered with out/raw/spuemu.py, a
         small SPU emulator replaying captured calls
         (HDFURY_MSDSP_CAPTURE=<dir>,<n>,<skip>: local store and instance,
         before and after) exactly, then a clean model (out/raw/rvmodel.py)
         checked bit-exact against 60 audible calls. Structure: input ->
         ring1 pre-delay -> two biquads -> ring2; 8 early taps -> first-order
         allpass -> x, out = x g0; 8-line FDN (one-pole lowpass + gain per
         line) fed 0.05 x, its sum -> 4 comb-allpass sections -> out += y g1.
         Channel 1 is the same mono stream one block on, its state discarded.
         ~96-98% of the 8 instances' calls are silent with empty memory.
       - Native arithmetic is the SPU's (rv::: truncation, exact two-sum for
         fused ops, no denormals, zero results +0): reverb, filter and para
         EQ are bit-exact; the rest within ~1e-6.
       - Result: the mixer's interpreted work fell from ~14M to ~0.9M SPU
         steps/s; the mixer thread from ~97% to ~65% of a core. What remains
         is its own DMA/mixing (mfc_for, memcpy), the native DSP (the exact
         arithmetic costs; a plain-float path would be cheaper) and waits.
       - Tools: HDFURY_MSDSP_PROF (wall time per window/entry), _LOG, _ONLY,
         _DUMP, _LEVELDUMP, _LSDUMP.
       - A-B-B-A in one sitting (mixer thread / total CPU / race fps):
         interpreted 93.0% / 454% / 30.7 and 86.6% / 476% / 26.2; native
         54.8% / 451% / 27.2 and 55.2% / 455% / 26.3. ~35 points off the
         mixer; the total hardly moves (other threads spin into the slack)
         and fps is unchanged while throttled.
       - Seen twice in ~25 runs (with and without native audio): boot stuck
         on the Autosave Information screen with its spinner; a rerun is
         fine. Explained since: CROSS held as the autoload finishes (see "The
         autosave-screen stall" above).
     - Waits and idling (branch perf/main-thread):
       - sys_lwcond_wait was a 1 ms poll with no-op signals; it now blocks on
         a host condition variable that signal/signal_all/signal_to wake
         (local patch 0023; PS3RECOMP_LWCOND_POLL=1 restores the poll). Boot
         to race loaded 111/117 s -> 40/43 s; race unchanged.
       - Cool laptop: the race runs ~47-61 fps with no thread saturated (the
         main thread sleeps in sys_lwcond_wait much of the time); throttled,
         everything is busy at ~30 fps. "Main thread at 100%" was mostly the
         throttled state.
       - Defaults set in main.cpp: PS3_USLEEP_WAIT_US=20 (LoadingScreenThread
         polls with 30 us sleeps ~14k/s all race, Audio MS Update with
         ~800 us ones; the spins cost ~45 points of race CPU) and
         SPU_MFC_LOOKUP_CACHE=1 (every MFC channel access took a process-wide
         SRW lock to find its engine; ~35-45 points). Race fps unchanged.
       - Not adopted: PS3RECOMP_SPURS_WORKER_WAKE=1 (no measurable change).
       - The SPURS workers (~320% by cycles in a race) are now mostly real
         job work: Edge geometry, a bitmap job (jobmod_6a9bbdb29c7f, LS
         0x5820: XOR bits from a value list into a bitmap) and DMA.
       - SPURS admission accounting (SPURS_ADMIT_STATS=<s>, patch 0024): in
         a race the Wws job manager (one policy module for every workload)
         runs ~2.2 cores. EdgeGeom (wid 2+3) 34k runs/s at ~22 us each, ~1.1
         native Edge jobs per run: ~0.77 core of pure dispatch (the native
         job itself is tiny). Then RayMesh 42%, LiveRcsBlackBox 30% (3.9 ms
         runs), LightProbes 27%, MaintParticles 14%, LibMP3 12.5%, Trails and
         SweepVolume ~9%. Plus ~42k worker wakes/s that find nothing.
       - Edge job phases (HDFURY_JM_TRACE, median per job): code 1.3 us,
         inputs 2.0, to entry 2.7, job 4.0, then ~9 us from the job manager's
         exit-to-kernel (LS 0x9C0, after every job) to its next list GET: the
         runtime ended the policy-module run there and the worker slept until
         the coordinator re-admitted. Patch 0024 (with the stats; PS3RECOMP_SPURS_SELF_ADMIT,
         default on): the exiting worker makes the coordinator's admission
         decision for its own slot at once (same rules, shared cursor), as the
         kernel does on the SPU. A-B-B-A: idle worker wakes ~39k/20k/s ->
         ~9k/8k/s, SPURS workers 273/319% -> 252/242%, presents 64.5/48.8 ->
         80.8/78.7 fps. The job manager's context switch (generated stqa/lqa
         routines at LS 0x3FEC0) is native too (jm_native.cpp).
       - Uncapped, the race then reached 80-110 presents/s on a 120 Hz screen
         (flips completed per display refresh, game logic per frame), and one
         sampled frame in 16 was corrupted. main.cpp now sets
         PS3RECOMP_GCM_FLIP_PACING=adaptive (flips no more often than 60 Hz):
         40 of 40 sampled frames clean. Note the [fps] meter counts presents,
         ~10-15% above game flips (GCM_FLIPCOUNT=1 gives the real rate).
       - The job list: 16 commands (0x00C00001 + 192-byte descriptor EA) per
         128-byte line, claimed under GETLLAR/PUTLLC (LS 0x2418-0x2660);
         descriptor at LS 0xC00, inputs' DMA list at 0x207C0
         (HDFURY_JM_LSDUMP).
       - Tools: HDFURY_THREAD_CPU also reports cycles (QueryThreadCycleTime;
         GetThreadTimes is tick-charged); HDFURY_THREAD_RIP unwinds samples
         into system DLLs to their caller in the exe ([thread-caller]) and
         prints module offsets ([thread-modrva]; resolve with
         out/raw/pexp.py against a copy of the DLL).
     - Fixed: white ship shadows, a native-Edge bug (from PR #16). Ship
       shadows are a re-draw of the track under each ship without the sun
       (lightmap + vertex light only), blended in where the ship's depth map
       says it's occluded; in track already in shadow they vanish, as in
       RPCS3. The re-draw's vertex program reads Edge's term from slot 4,
       but native Edge picked the slot from the record stride (22 -> 5), so
       slot 4 kept a stale array whose bytes decoded (rgb x 2^(255a - 128))
       to huge light: white. Edge's term callback (0x41A8) takes the slot
       from the job's attribute table: the index of ID 0x868F8229 in the 16
       words at parameter block +0x40; native now does the same. (The
       "white quads" seen on the lifted path were the track's raised pads,
       real geometry.)
     - Game logic is tied to frames: in one race at ~14-15 fps the HUD's race
       timer went 0:01.5 -> 0:12.4 in 20.4 s of wall time (frame dumps
       10.2 s apart), ~0.53x real time. Either a fixed step per frame or a
       time step capped near 1/30 s. So below full speed the race runs in
       slow motion, and above 60 it may run fast (the intro presents ~115/s):
       pacing to the 60 Hz vblank/flip matters for correctness. Next check:
       a known-length event against wall time at two frame rates.
     - ARM test device: the user's AYN Odin 3 (SD8 Gen 4) on Armada OS
       (SteamOS-based ARM64 Linux, Gamescope / KDE, Mesa Turnip), reachable
       over SSH: cross-build linux-arm64, scp, run, fetch logs.
     - `SPU_PROF` sampling during boot changed which screens the game showed
       (Language Selection; EULA, Update Announcement) in two runs: a timing
       race somewhere, to look at later. `SPU_PROF=<s>,<delay>` starts later.
     - `SPU_LOCKSTEP=1` (one SPU running lifted code at a time) does not work
       here: the game never reaches the main menu, probably because a lifted
       busy-wait never returns to the drain and so never passes the token.
     - Later optimisation: run SPU threads with the host FPU set to round toward
       zero and flush denormals (MXCSR / FPCR), which gives the SPU's rounding
       and denormal rules to plain float instructions for free.
     - Still open: the white-out below the horizon (phase 4); an x86-64-v3
       (AVX2+FMA) build of the SPU code, to measure before deciding whether to
       require it; more host workers than the game's 5 SPUs (risky: the job
       list has per-SPU slots); a Vulkan-compute version of the geometry jobs
       if module 203 turns out to be Sony's Edge library (an enhancement, after
       the general SPU path is fast).
     - ARM64 matters (Snapdragon 8 Gen 4 at native resolution first, a locked
       1080p60 on a Snapdragon 8 Gen 2 as the stretch goal), so every
       optimisation needs a NEON or portable path.
     Note: "presents/s" counts handoffs to the window, not distinct game
     frames; the menus feel like 5–10 fps on the user's machine, so a
     game-frame counter is needed too.
   - ⏳ ps3recomp's trophy code writes `gamedata/` relative to the working
     directory; it should live under the hdd0 root.
   - ⏳ Unresolved NIDs: `0x27FB339D` (new, in the race load), `0x42B23552`
     (`sysPrxForUser`), `0xC81CCF8A` (`cellSearchUtility`), and `0xADC0A4B2`,
     `0x9638F766` (`cellHttp`, online only).
4. **Graphics:** RSX → Vulkan to the title screen, then a race. Turn on guest
   shader programs (`PS3RECOMP_VK_GUEST_PROGRAMS`) and fix whatever breaks.
5. **Audio and input:** SDL3 `cellPad` and `cellAudio` backends, selected by
   compile-time switches alongside upstream's (`PS3RECOMP_PAD_USE_SDL2` pattern).
6. **Enhancements:** resolution, frame rate, widescreen/ultrawide and
   anti-aliasing. Frame rate first, since game logic is tied to frames (the
   race timer ran at ~0.53x real time at ~15 fps):
   1. **Timing model.** Time a known-length event (the countdown, a lap)
      against wall time at two frame rates, and find where the game derives
      its time step (the vblank/flip counter, `sys_time_get_system_time`, a
      timebase read). That separates a variable step capped near 1/30 s from
      a fixed step per frame.
      Measured (2026-12-19, laptop, Talon's Junction): the lap timer against
      wall time over ~21 s, with the vblank clock at other rates
      (HDFURY_VBLANK_HZ; HDFURY_GAME_SCRIPT "until=InGame,wait=..,shot=.."
      for the screenshots). The vblank handler's stamp follows the clock
      (16.67 / 33.3 / 8.4 ms, HDFURY_VBL_PROBE).
      | Vblank | fps | Race time per wall second |
      |---|---|---|
      | 60 Hz | 55-60 | 0.98 |
      | 60 Hz | 30-42 | 0.94 |
      | 30 Hz | 27-29 | 0.90 (the share of frames made) |
      | 120 Hz, flips on every tick | 38-64 | 0.96 |
      So the step is the time since the last frame, counted in vblanks, and
      capped at about 1/30 s: no fixed 1/60 step. With the clock at 120 Hz
      the race keeps real time. Below 30 fps the race slows (the cap: 15 fps,
      0.53x); above the vblank rate it runs fast (uncapped at 60 Hz vblank:
      frames of zero or one vblank, at least one counted). Not shown yet:
      that a frame shorter than 1/60 s counts one 120 Hz vblank and not a
      1/60 s floor (the laptop never rendered faster than 64 fps here; the
      Odin, which reached 80-110 uncapped, can).
   2. **60 Hz pacing.** Pace flips to the PS3's 60 Hz vblank so the game
      neither runs fast (the intro presents ~115/s unpaced) nor, once the
      host keeps up, slow. Correctness before enhancement.
   3. **High refresh.** By the timing model, probably no decoupling: the
      vblank clock at the display's rate (120, 144 Hz) and a flip completed
      each vblank. In (2026-12-19, untested above 60 for correctness):
      Settings, Display, Frame rate limit: 60 or Display (HDFURY_REFRESH=
      display); the vblank clock and the adaptive flip pacing (patch 0065)
      follow the window's display. The laptop's 120 Hz panel: 77-81 fps
      in a race at first. Left: the floor check above; the frames corrupted above
      60 flips/s (seen again at 120 Hz: a garbled HUD in a screenshot);
      physics, collisions and AI checked at small steps.
      Since 2026-12-30 (game/frame_pacing.cpp): the menus always run at 60,
      as they move by the frame and ran too fast above it. Android runs a
      screen at 60 until asked for more, so Display asks for its fastest
      mode. And on an Android screen with 120 Hz the 60 limit runs the clock
      at 120 with a frame shown for two vblanks or more (patch 0080): a frame
      of 18 ms then waits until 25 ms, not 33. Letting the walker run on past
      a flip instead (GCM_FLIP_VSYNC_STALL=0) gives the best fps (59.7), but
      3-5% of the game's frames then see no vblank since the last: the jitter
      the stall is there for. Legion Tab, 1440p, a race: 58 fps with the 60
      limit, 67 with Display at 165 Hz.
      Since 2027-01-01 the clock follows the frame (patch 0086,
      vblank_clock): when the walker comes to a flip and the frame has had
      its least time, the vblank comes then, and the clock goes on from
      there. The game's step is the time its handler stamps, so every frame
      still has a vblank of its own, with its true length; on the grid a
      frame of 12.4 ms was told, and took, 12.1 or 18.2. Legion Tab, 1440p,
      Display, Anulpha Pass, in turn: 62.8 -> 72.6 fps (two races each),
      60.4 -> 69.9 with every pickup a Quake; the drawing thread held 1 ms a
      frame, not 4; a frame's length changes 1.95 ms from the one before, not
      2.6; the lap timer moves 32.0 s in 32 s of film either way.
      With the limit at 60: 57.5 -> 59.0 fps, never above it, and 40 -> 11
      frames over 25 ms a minute. HDFURY_FRAME_HOLD=1 is the grid.
      VRR (tabled) needs little more: a cap a little under the display's top
      rate, so that FIFO presents never queue, and a setting for it; it
      cannot be detected reliably. The original
      decoupling plan, kept in case the floor is 1/60 s: The aim: logic at
      the rate the game was built for, rendering at the display's (120, 144
      Hz, VRR) without changing how the game plays. It's not 2008 any more.
      - With a capped variable step: run uncapped above 60 and keep the cap
        for slow frames. Check that physics, collisions and AI are stable at
        small steps (1/120, 1/144 s) against 60 Hz recordings of the same
        input. Maybe one patched constant.
      - With a fixed step per frame: run logic at a fixed 60 Hz and render
        between steps with interpolated state (camera, ships, effects).
        That needs the game's transforms reverse-engineered first; a project
        of its own.
   4. Then resolution, aspect ratio and anti-aliasing. In progress
      (2026-12-19, branch render/resolution): any render size and 16:9,
      16:10 and 21:9 work through developer switches; settings, culling and
      the window fit are next (docs/RENDERER.md, "Resolution and aspect
      ratio").
7. **Ports:** Linux x64, then Linux ARM64, then Android.
8. **Packaging (polish, last):** an end-user build with an install step.
   The install step includes a shader pre-compile: every pipeline the game
   uses built ahead of time, so a first encounter never stutters. (Zone
   mode's first run froze ~7 s at a zone change: hundreds of pipelines
   the driver had never seen, 20-50 ms each on the renderer thread; with
   the SPIR-V cache (#34) and the driver's own cache warm, a minor hitch at
   most.) It needs a list of pipelines (shaders + render state) recorded
   locally and rebuilt on worker threads; derived from the game, so built
   on the user's machine, never shipped in the repo. Optional alongside:
   compiling an unseen pipeline in the background and skipping its draws
   until it is ready, as a setting.
   Also for the end-user build: development defaults to revisit. The boot
   intro (PSN check, logo movie) is skipped by default while developing
   (HDFURY_SKIP_INTRO, game/boot_skip.cpp, #36): turn that off for release,
   or make it a user setting.
   Decided (2026-12-12): shipping the binaries (lifted code inside) is
   fine, since users still supply the assets and the original game code;
   the input is the user's decrypted ISO (leaning; other PS3 recomps also
   take an extracted folder, or an encrypted Redump image with its .dkey);
   Linux releases as AppImage (x86-64 and ARM64), Windows as a zip.
   - Done: the game finds its data root without arguments (PLAYING.md;
     game/data_paths.cpp): $HDFURY_DATA, data/ next to the
     executable or the AppImage, then the per-user data directory.
   - **The setup tool** (`hdfury-setup`; plan, 2026-12-12). No Docker, no
     RPCS3: Windows, Linux and Android. In: the user's decrypted ISO. Out: a
     data root (PLAYING.md). Decided: it embeds the publicly known
     PS3 keys as data, as the other PS3 ports do (the package key, the NPDRM
     free-licence key, the SELF key table); every format is implemented from
     its published description (PSDevWiki, ECMA-119), nothing copied (RPCS3,
     scetool and fail0verflow's tools are GPL-2.0: incompatible with this
     repo's GPL-3.0-or-later anyway).
     What it has to handle, for this game (checked against data/):
     - the ISO: plain ISO 9660 (the volume descriptor at sector 16; 2.26 GB;
       no file over 4 GB), unencrypted files once the disc layer is off;
     - the updates (02.10, 02.30, 02.50, 02.51, installed in order): ~11 MB
       in all. The 02.51 EBOOT.BIN (7.7 MB, an NPDRM SELF: the code we lift),
       data07.psarc and data08.psarc (1.7 + 1.0 MB, the only content),
       PARAM.SFO, ICON0.PNG, PS3LOGO.DAT, and DFEngine.sprx (in-game ads;
       02.51 does not load it). No EDAT/SDAT. (hdd0/game/BCES00664DATA, 1.9
       GB, is the game's own install of its disc archives on first run.)
     - the disc's own EBOOT.BIN is a SELF too (retail keys), but unused.
     Parts, one portable C++ core (mbedTLS for AES/SHA, miniz for inflate):
     1. ISO 9660 reader (directory walk, file extraction); PARAM.SFO parser
        (title id BCES00664, region, version) to reject a wrong disc.
     2. The update list (Sony's BCES00664-ver.xml: HTTPS with Sony's own
        certificate authority, so that host's certificate pinned, not
        verification turned off) and the packages (plain HTTP downloads),
        each checked against the SHA-1 in the list; or packages the user
        already has.
     3. PKG installer (header, file table, AES-128-CTR body), the four in
        order into hdd0/game/BCES00664.
     4. SELF/NPDRM decrypter for the 02.51 EBOOT (metadata, segment keys,
        AES-CTR, inflate) to elf/EBOOT.elf, checked against the known
        decrypted file's SHA-256.
     5. Front ends: a command line first (Windows, Linux); Android calls
        the core through JNI (the ISO through the system file picker).
     Tested byte for byte against the data root tools/prepare-game.sh made.
     Done (setup/: the hdfury_setup library, the hdfury-setup command
     line): parts 1, 3, 4 and the command line. A full install from the ISO
     and the four packages reproduces prepare-game.sh's data root byte for
     byte (PS3_GAME, PS3_DISC.SFB, hdd0/game/BCES00664, elf/EBOOT.elf), and
     the game boots from it; the EBOOT decrypter is identical on Linux x64
     and ARM64 too. Found on the way: an update item's flag bit 31 means
     overwrite (the later updates' ICON0.PNG leave the first one); the
     disc's Joliet names keep their ";1". The NPDRM values (the klicensee,
     its key, the revision 0x19 SELF key) come from the key list in RPCS3's
     public source, values only (PSDevWiki refuses automated reads); a
     relayed value with two bytes swapped was caught by the zero padding
     the decrypted metadata info must have.
     Part 2 done too: the list over HTTPS that trusts only Sony's own root
     (SCEI DNAS Root 05, setup/certs/; the server's chain is signed with
     SHA-1, allowed for that anchor alone), the packages over plain HTTP
     (b0.ww.np.dl.playstation.net), each checked against the list's size and
     SHA-1 -- which covers all but a package's last 32 bytes, where the same
     digest sits (checked too). 'install --download' keeps them in
     <root>/updates and reuses them; the four come down identical to ours,
     on Windows, Linux x64 and the Odin. The HTTP client is behind an
     interface, so a front end can supply its platform's.
     Left: the Android front end.
     Later: Redump images (encrypted, with the user's per-disc key: no
     shared keys), and reading the disc straight from the ISO at run time
     instead of extracting it (2.2 GB less on a phone).
   - Done: saves and trophies in their own folder (PLAYING.md, "Saves and trophies"; game/
     data_paths.cpp; patch 0051 adds $PS3_SAVEDATA_DIR, the save
     directories straight in it): Windows Saved Games\hdfury-recomp, Linux
     ~/.local/share/hdfury-recomp/saves, $HDFURY_SAVES to override; the old
     working-directory saves copied in once. Tested on Windows and the Odin
     (the autosave found and loaded from the new place).
   - Android saves (decided 2026-12-12, option 1): the player picks a save
     folder with the system folder picker (Storage Access Framework, e.g.
     Documents/WipEout HD/saves) so Syncthing can reach it; the game keeps
     working copies in its own storage and mirrors them -- newer versions
     read in at start, each save written out as it is made. No broad
     storage permission. The same folder choice in Settings on every
     platform.
   - Done (2026-12-18): the save folder chosen in Settings on every platform,
     and on Android mirrored to a folder in shared storage (docs/MENUS.md,
     "Settings"); first run on Android reads the disc image the system picker
     gives (a content:// address).
   - Done: the AppImages (x86-64 and ARM64) and the Windows build as a single
     zip.
   - Still to do: on Android, "I have the files" for the updates (a content://
     folder); release defaults and settings.

## Open questions

- **Maturity of the Vulkan backend.** Guest shaders are still opt-in upstream.
  Expect fixes in phase 4, carried as local patches (see Decisions).

## Upstream fixes carried locally

- `0001-rsx-present-thread-windows-clock.patch`: the Vulkan backend wouldn't
  compile on Windows (`rsx_present_thread_now` was undefined there).
- `0002-spu-allow-partial-and-data-words.patch`: `PS3RecompSPU.cmake` options
  `PS3RECOMP_SPU_ALLOW_PARTIAL` and `PS3RECOMP_SPU_ALLOW_DATA_WORDS`. The new
  `build_spu_workloads --allow-data-words` accepts a program whose only
  untranslatable items are data words in .text (they trap and log if executed),
  plus the bogus branch targets outside the image that such words decode to.
- `0003-cellgame-patch-boot.patch`: boot as a patched disc title when
  `<hdd0>/game/<id>/PARAM.SFO` has category `GD` (`BootCheck` patch attribute,
  `PatchCheck` succeeds), so the update's archives mount.
- `0004-lift-jobmods-return-entries.patch`: `lift_jobmods.py --return-entries`
  passes `--return-entries` to the SPU lifter for every job module, and
  `--pc-probe-entries` seeds functions that start with a load-address probe
  (reached only through computed pointers), and `--linear-entries` seeds the
  instruction after every return up to the data tail; both extend a module's
  code span over functions reached only through pointers.
- `0005-spu-interrupt-at-lifted-entry.patch`: the SPU drain holds a pending
  interrupt for up to 64 hops until pc is a lifted entry, so the iret resumes
  in lifted code instead of the interpreter.
- `0006-spu-prof-sampler.patch`: `SPU_PROF=<s>`, a host-RIP sampler of the SPU
  threads (Windows), reported as RVAs to symbolize offline against hdfury.exe.
- `0007-spu-fast-float.patch`: `SPU_FAST_FLOAT` turns single-precision SPU
  float helpers into the host's IEEE operations (SSE4.1 or NEON; FMA where the
  target has it), with denormal results flushed to zero. The exact helpers
  stay for everything compiled without it (interpreter, runtime).
- `0008-diag-hole-trace-wkl-dump.patch`: diagnostics, all opt-in.
  `GCM_HOLE_TRACE=1` logs SPU DMA PUTs that fill command-buffer holes
  (self-JUMPs) with the writing image and job module, keeps a per-hole fill
  history, and reports it when the walker gives up on a park.
  `SPURS_WKL_DUMP=<s>` prints each enabled SPURS workload's admission inputs
  (state, ready count, signal, flag, contention, idle back-off) and
  admissions.
