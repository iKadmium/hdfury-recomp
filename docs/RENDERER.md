# The native renderer

The goal (see the project memory "product goals"): the game logic stays the
original (recompiled) code, and rendering moves to a purpose-built native
renderer fed from the game's own submissions -- meshes, materials and passes
known at the source -- instead of translating the RSX command stream. The
emulated path stays as the fallback and the reference: native pieces replace
it one at a time and are compared against it in the same frame.

## How the game renders (what is known)

Source paths kept in the executable's assert strings name the renderer:
`System/Render/RenderManager.cpp`, `SortRoot.cpp`, `BlockList.h`,
`LiveHookObj.h`, `ParticleRenderer.h`, `Model.cpp`, `Pen.cpp`, `Font.cpp`,
`Billboard.cpp`, `LensFlare.cpp`, `EngineTrail/TrailEffectManager.cpp`, and a
family of scene importers that build the world from data: `World_Importer`,
`Mesh_Importer.ps3`, `Transform_`, `AnimTransform_`, `Lod_`, `Section_`,
`TrackData_`, `Skycube_`, `CloudCube_`, `CloudGroup_`, `Shadow_`, `Texture_`,
`ParticleSystem_`, `Lensflare_`, `Airbrake_`, `EngineFire_`, `EngineFlare_`,
`Ship*_` (muzzle, cannon flash, collision effects, wingtip vortices, absorb
node), `SpeedupPad_`, `WeaponPad_`, `Quake_`, lights (`AmbientLight_`,
`DirectionalLight_`), cameras, sounds. So the world is a typed node graph
loaded at level start; a native renderer can take its meshes, textures and
materials once, at load.

Per frame the renderer sorts what is visible (SortRoot / BlockList) into
**render command streams** (RCS: scripts of renderer calls -- material
select, matrix-palette entries, lights, emit material state, draw an Edge
segment; docs/SPU_JOBS.md) and draws Edge geometry, plus a few direct draw
paths.

## Frame map (HDFURY_FRAMEMAP=1, game/frame_map.cpp)

A race on the laptop (2026-12-11), per frame at ~60 fps:

| source | per frame | |
|---|---|---|
| Edge geometry through RCS streams | ~240 | site 0x532820 (pass fn 0x532470): ~8 streams, 140-300 draws; 0x534ADC and 0x53A63C: ~4-7 streams, 30-45 draws each; 0x53C584: 1 stream, 20-30 draws; 0x538724, 0x5368FC: state only |
| Edge geometry, builder called from the PPU | ~135 | |
| indexed draws, not Edge (0x461238) | ~106 | from 0x3A66A0 (42), 0x4514B0 (64) |
| draw arrays (0x4613D0) | ~47 | from 0x336724 (20), 0x3D49C (14), 0x353818/0x353884/0x3595DC (4 each) |
| begin/end draws (0x461124, 0x46119C) | 4 | from 0x39C7xx-0x39D3xx |
| total game draw calls | ~530 | -> ~740 RSX draws (Edge segments split into pieces) |
| set fragment program (0x460D38) | ~485 | from 0x3A7B64 (per-material setup 0x3A74C8) and 0x451618 |

Those five functions (0x460D38, 0x461124, 0x46119C, 0x461238, 0x4613D0) are
the only places in the executable that write RSX draw methods (BEGIN_END,
DRAW_ARRAYS, DRAW_INDEX_ARRAY) besides the Edge path, found by their method
constants. Edge is ~70% of the draw calls (the world and the ships).

Materials: (material table R+0xC4, index R+0xCC) at RCS Edge draws counts
~370-425 over a race and keeps growing, so it identifies material instances,
not shaders. 1,264+ distinct Edge segments per race. The SPIR-V cache holds
555 programs (vertex and fragment, with render-state variants, over every run
so far): an upper bound on shaders.

### The passes

The frame map also prints one frame's target runs in order, each draw
attributed to the RCS site whose command segment it came from (patch 0039:
the walker records the guest address of each BEGIN_END, the draw engine
reports each draw's surface; live_rcs registers each stream's segment
range). A race frame (laptop, 2026-12-11; formats are SET_SURFACE_FORMAT
colour codes: 3 R5G6B5, 8 A8R8G8B8, 9 B8):

| # | targets | draws | from | probably |
|---|---|---|---|---|
| 1 | 3 x 512x256, fmt 3 | 5, 21, 23 | PPU | reflection / environment maps |
| 2 | depth only: 64, 128, 256, 512, 512 square | 12, 12, 8, 25, 38 | PPU | shadow maps |
| 3 | 640x360, fmt 3 | 6 | PPU | a low-resolution pre-pass |
| 4 | main scene 1280x720, 2x MSAA (2560x720 samples), fmt 8 | 358 | RCS 0x532820 | the world |
| 5 | main scene | 5 runs of 7-15, 1-2 depth-only draws between | RCS 0x53A63C | per ship? |
| 6 | main scene | 35 | RCS 0x53C584 | |
| 7 | 5 small targets 64-256, fmt 9 (8-bit) | 7-15 each | RCS 0x534ADC | ship masks / silhouettes |
| 8 | main scene | 154 (129 PPU, 25 RCS) | | particles, trails, transparents |
| 9 | 1280x720 -> 640x360 -> 320x180 -> 160x90, ping-pong | 1-2 each | | post: bloom, auto-exposure average |
| 10 | display buffer 1280x720 | 47 | PPU | composite and HUD |

The PPU-side draws, attributed the same way (the draw writers and the Edge
builder called outside RCS register the commands they wrote under their
caller):

| caller | via | draws into |
|---|---|---|
| 0x3A626C | Edge builder (PPU draw dispatch 0x3A620C) | the shadow maps; 195 of ~220 draws of the late main-scene pass (transparents, effects) |
| 0x4514B0 | indexed draw (0x45147C) | the 640x360 pre-pass, the depth-only draws between the per-ship runs, the post chain's first steps, 44 of 45 draws on the display buffer (HUD) |
| 0x3A66A0 | indexed draw (0x3A651C) | 18 draws of the late main-scene pass |
| 0x3D49C | draw arrays | the 320x180 -> 160x90 ping-pong (exposure average) |
| 0x39D2BC, 0x39C728 | begin/end | the 2x MSAA resolve to 1280x720; one HUD draw |

### Shaders

The game loads vertex programs through 0x45ED7C (r5 instructions at r6)
and sets fragment programs through 0x460D38 (r4 = offset | location + 1;
copies in a ring, constants patched in, so told apart by structure). Over
the front end and one race (Talon's Junction, laptop): **106 vertex
programs, 161 fragment programs, 260 (vertex, fragment) pairs**, levelling
off as the race goes on. The 555 SPIR-V cache entries were render-state
variants on top of these. So the native renderer translates a few hundred
programs once (at install, with the existing decompilers), not per draw;
1,700 Edge segments per race are the meshes.

### Zone mode

A Zone run (Vineta K, laptop, 60 fps): the same skeleton with Zone's own
passes. One 512x512 shadow map (one ship), a 512x512 colour target (2
draws), the 640x360 pre-pass grows to 38 draws (32 from RCS site 0x5368FC,
which draws nothing in a race), the world from 0x532820, the ship from
0x53A63C, ~80 late draws, the same post chain, and one more full-screen
pass on 1280x720 from 0x3DFFC before the HUD: Zone's colour treatment,
probably.

## Design (proposed)

The game logic stays authoritative; the native renderer consumes what the
game submits, at the source, and owns the GPU work for the passes it has
taken over. The emulated path keeps every other pass and is the reference.

- **Meshes.** An Edge segment is decoded once, the first time it is drawn
  (and dropped when its level is unloaded), into resident vertex and index
  buffers in host formats. No per-frame Edge work, no output rings, one
  draw per segment (consecutive segments with one material may merge). The
  per-vertex lighting term the game's Edge callback computes from the
  lights (R+0x14C/0x150) moves into the vertex shader.
- **Shaders.** A catalogue keyed by (vertex microcode, fragment-program
  structure) -- a few hundred pairs -- translated by the existing
  decompilers into native pipelines and kept in a persistent cache, built at
  install so a first encounter never stutters. A fragment program's inline
  constants become per-draw uniform data instead of patched microcode.
- **Materials and textures.** Captured where the game sets them up (the
  material setup 0x3A74C8 / 0x3A5F58 and the texture records the importers
  load), so textures are decoded once at load, not re-checked per draw.
- **Passes.** Each pass of the map becomes a native render pass with its
  own targets (dynamic rendering, one pass per target run, not per draw).
  While both paths coexist, targets are shared: the draw engine's Vulkan
  images, found by the guest surface offset the game set.
- **Handover.** At submission the native side records each draw's
  *identity* -- the Edge segment and job (its mesh), the material emit --
  and writes a marker in place of the draw itself; the game's state commands
  still go through the walker. The walker, reaching the marker, hands the
  draw to the native renderer with its own state at that point, which is
  exact by construction, and the native renderer draws the resident mesh
  with a cached pipeline into the shared target. Measured (native_capture,
  2026-12-11): state decoded at submission per context cannot be exact --
  shader memory and constants are global and the render threads' streams
  interleave when the main stream stitches them together (only ~9% of draws
  matched the walker exactly, the rest differing where another context
  wrote in between) -- while pairing records with walker draws by the
  address of their BEGIN_END(0) is reliable. Identity at submission, state
  at the walker.
- **Comparison.** `HDFURY_NATIVE=<passes>` picks the passes rendered
  natively; a compare mode renders a pass both ways into separate targets
  and reports the difference per pass (read back), so each migration is
  checked against the original frame.
- **Order.** Shadow maps first (depth only, Edge from one PPU site: meshes,
  vertex programs, the handover and comparison, no material colour); then
  the world pass (RCS 0x532820: materials and textures); the per-ship and
  late passes; the post chain; the HUD. The emulated path retires last.
- **What it buys.** Per-draw translation, hashing and copying go away for
  native passes; render resolution, anti-aliasing, anisotropic filtering
  and frame rate become settings of our own renderer; shaders compile at
  install, meshes and textures at load.

## First native pass: the shadow maps (2026-12-11)

`HDFURY_NATIVE=shadow` (game/native_render.cpp, backend hook patch 0041):
the Edge builder files each job's identity (its positions' and indices'
addresses) and writes a marker (NO_OPERATION, 'N' << 24 | record) before the
job's draw; the walker's method observer arms the record; the backend, about
to record that draw, calls the native renderer with its command buffer, the
depth target, the vertex constants and the engine's viewport/scissor/depth
bias. In a depth-only pass (no colour target) the native renderer draws the
job's resident mesh (positions and indices converted once; ~490 meshes, 6 MB
in a race) with its own depth-only pipeline: the shadow vertex program
folded into one matrix per draw (dequantisation x world x light projection)
plus the engine's clip-space adjustment, as push constants. The engine's own
recording of the draw is skipped.

`HDFURY_NATIVE=compare` draws natively into a mirror of the target and
compares the two depth images after the pass: on the laptop (AMD) and the
Odin 3 (Turnip), passes match except for a handful of edge texels (at most
35 of 921,600; the folded matrix rounds differently).

Then (patch 0042) the engine offers each draw to the port before it fetches
geometry or looks up a pipeline, and a native draw keeps only the engine's
bookkeeping: Odin A-B-B-A off/on/on/off 56.8 / 58.0 / 58.1 / 55.8 fps, RSX
work p50 12.29 / 11.16 / 11.43 / 12.32 ms, late frames 86 / 35 / 39 / 110
(later sessions measured smaller gaps; run-to-run spread is ~0.5 ms). And
a target run's native draws share one render pass (~23 draws a pass),
closed by the backend before it records anything else (VK_NATIVE_CLOSE in
every recording function): little change on the RSX thread, less GPU
work.

## The world pass: the native material system (started 2026-12-11)

Census (`HDFURY_NATIVE=census`): the main scene is ~410 draws a frame in
194 material classes (67 vertex programs, 96 fragment programs), a long
tail (top class 10%, top 16 about 54%), nearly all Edge draws, nearly all
enabling six texture units. So a general material path, not hand-written
shaders: the user chose to build the native material system (translation,
textures, the Edge light term in the shader) before world draws go native.

Translation (`HDFURY_NATIVE=materials`, patch 0042
`rsx_draw_engine_translate`): the engine's translator -- decompilers plus
the state-dependent rewrites -- is reused as a library, once per material,
with nothing created on the engine side. A race: 1,167 material identities,
every one translated and compiled to SPIR-V. Identity: the material at
submission (R+0xC4/0xCC), the pass's targets, the segment's vertex layout
and mode bit; under it the class still changed in 6.7% of re-checks
(vertex-program variants, render state; never fragment programs or texture
formats). Plan: identity at submission, a cheap per-draw check of the
render-state registers and the active vertex program (an upload counter),
variants per identity.

### Pipelines, textures, meshes, draws (`HDFURY_NATIVE=world`)

- Pipelines: one per material variant (identity, then the active vertex
  program and render state), in the translator's binding layout (set 0:
  dynamic constant buffers 0/1, textures at 16+N as an array or per unit
  when the program declares cubes, samplers at 48+N); 1,500-odd per race,
  none failing. Fixed-function state from the backend
  (`rsx_vk_native_pipeline_state`).
- Textures (~250 a race, ~110 MB): decoded by the engine's own upload
  (detiled; cubes and volumes) into images of our own, keyed by identity,
  write-watched and checked once a frame while in use (hashed to confirm),
  re-decoded in place when the game rewrites one (~100/s: there are
  dynamic textures). Without that check ~1.5% of draws used stale data.
  Render targets read as textures (~31% of draws touch one) are the
  engine's resolution, per draw, all of a draw's units together
  (`rsx_draw_engine_texture_units`).
- Meshes: each job's vertices fetched once (the engine's vertex library, the
  translated programs' float4 layout) into 64 MB arenas; ~3,000-3,800
  meshes, ~130 MB.
- Light term: in the vertex shader. Each job's Edge records (int16
  position, packed normal) are decoded once into a resident buffer (second
  vertex binding, two inputs appended to the translated program, whose
  `v[T]=input.aT` reads `edge_term` instead); per draw, a light block
  (binding 2: the instance matrix captured at submission, the lights
  reaching the mesh's box). Edge's formula and the CPU's shared-exponent
  byte encoding, so the material's program sees the same values. In world
  mode the PPU no longer computes the term (`HDFURY_NATIVE_GPU_TERM=0`
  keeps it); worldcmp keeps the CPU's as the reference: 327 samples, 22 M
  touched pixels, 0.043% differ, at most 2/255 (GPU sqrt/pow at an
  encoding step). A-B-B-A against the CPU term, laptop: RSX work 9.07 ->
  8.57 ms, late frames 191 -> 171, game-thread slack 4.24 -> 4.69 ms
  (small next to the run-to-run drift of that sitting). Draws without the
  inputs fall back to the walker's attribute (none in a race).
- Constants: the engine's blocks (`rsx_draw_engine_constants`), VPConst
  rebuilt only after transform-constant uploads (method observer).
- Draws go into the engine's targets, merged into render passes per target
  set (~25 draws a pass). The game's pixel counter is on through the world
  pass (about one span and two reports a frame): a native pass carries one
  occlusion query, and ends on any counter method.

Checks (`HDFURY_NATIVE=worldcmp`, `HDFURY_WC_MS` sampling interval): a
sampled draw goes natively into mirrors of its targets while the engine
draws the real ones. 342 samples, 20.5 M touched pixels: 0.036% differ,
none by more than 1/255.

Cost, laptop A-B-B-A (RSX-thread work per on-time frame): engine 13.7 /
12.4 ms, native world 11.6 / 11.5 ms. The walker's per-second split is in
the `world ms/s` report line (textures, constants and recording lead; since
2026-12-30 only with `HDFURY_DRAW_TIMING=1`, as the timing itself cost 7% of
the thread on the Legion Tab).

Odin (Balanced, headless, A-B-B-A, clocks equal at 2227/2246 MHz), engine
/ native world / native world / engine: 56.0 / 59.6 / 59.3 / 57.6 fps; RSX
work p50 12.1 / 9.9 / 9.4 / 12.2 ms, p99 23.9 / 15.0 / 15.0 / 17.8 ms; late
frames in 30 s 116 / 6 / 15 / 66. First-use costs (`first use ms` report
lines) per race: translation ~120 ms, SPIR-V ~17 ms, pipelines ~45 ms (the
driver's shader cache warm), meshes ~170 ms, Edge records ~15 ms, textures
~100 ms. The worst single one is the mesh arena (three 64 MB chunks) at the
race's first world draw, ~55 ms: to move to track load.

World mode also draws the shadow maps natively (`HDFURY_NATIVE_SHADOW=0`:
the engine's), and the walker calls the method observer only for the four
methods that need it (patch 0043; uploads set a flag). Odin, 720p, A-B-B-A
without / with both: RSX work p50 9.9 / 8.5 / 8.5 / 9.7 ms, GPU ~338 / 247 /
251 / 306 Mcycles a second.

## 1080p (the default; `HDFURY_RESOLUTION=720` for 720p)

A plain launch is now 1080p, full width, drawn natively with edges smoothed.
`HDFURY_NATIVE=0` is the engine (on the laptop at 1080p: 39 fps against 52).

The game follows the display mode the console reports. At 1080p it renders
the scene without antialiasing, 1080 high and 1300 to 1920 wide, stretches it
to 1920 and draws the HUD at full size. Fixed to get there:

- The engine keeps a target at its largest size, so a narrower scene was
  read back with the unused part: black at the right, and exposure thrown
  off. It now samples a copy of the part drawn (patch 0044).
- The exposure average is 240x135, over the 20,000-pixel limit for targets
  written back to memory: exposure went to its maximum. Now 40,000.

The width: the game has a dynamic resolution of its own, 32 steps from 1920
to 1300: a step narrower when a flip does not finish within 0.38 ms of the
vblank (ours land ~0.7 ms after) or the GPU took over 16.1 ms, a step wider
under 15.6. It is off: the scene is always 1920 wide (scene_width.cpp).

Edges (scene_aa.inc, patch 0045): the game does not antialias at 1080p. When
a draw into the display buffer reads the scene, it gets a copy with the edges
smoothed (a luma edge search, one full-screen pass), so every scene draw is
covered and the HUD, drawn after, is not touched. `HDFURY_AA=0` turns it off.
Real multisampling waits until the draws share render passes: the engine
still uses one for each of its draws, and each would load and store every
sample on a tile-based GPU.

Odin, Balanced, clocks equal, fps / RSX work p50 / late frames in 30 s / GPU:

| | engine | native |
|---|---|---|
| 1080p, 1300 wide | 55.5, 57.5 / 12.3, 11.8 ms / 122, 64 / ~475 Mcyc/s | 58.4, 59.2 / 8.5, 8.9 ms / 19, 10 / ~250 |
| 1080p, 1920 wide | 55.6, 54.6 / 11.9, 12.1 ms / 122, 151 / ~500 | 58.4, 59.4 / 8.9, 8.5 ms / 16, 8 / ~277 |

The GPU's maximum is 1,100 MHz. The first native run in a mode has long
frames from pipeline creation (337 ms over the race, 41 ms worst, against
57 ms and 1.5 ms once the driver's cache is warm).

## Every other draw (2026-12-12)

The HUD, particles, trails, effects and post-processing: ~150 draws a frame
(`HDFURY_NATIVE_REST=1` lists what is left to the engine early), in ~23 runs
on the same targets. The engine still decodes their geometry, which changes
every frame, resolves their textures and builds their constants; it then
offers the draw again (`g_rsx_engine_late`, patch 0046), and `late_draw`
records it, with a pipeline of ours, into the render pass the world draws
share. None are refused. `HDFURY_NATIVE_LATE=0` gives them back.

The pixel counter no longer ends a pass (27 times a frame): queries are reset
before a pass begins and taken inside it. `HDFURY_NATIVE_CLOSES=1` counts
what does end them.

Compare mode: 268 of these draws (126 drew anything, 1.8 M pixels), all equal
to the engine's. It now says when the GPU has not run a copy it is comparing.

Odin, Balanced, 1080p, A-B-B-A off / on / on / off: 58.8 / 58.8 / 59.2 / 59.3
fps; RSX work p50 8.8 / 8.6 / 8.8 / 8.7 ms (no change); GPU ~331 / 275 / 270 /
316 Mcycles a second (16% less). Where the RSX thread's time goes now, in ms
a second: command parsing 210, world and shadow draws 157, the engine's part
of these draws 70, recording them 32, the rest 30.

## The command stream (2026-12-12)

With every draw native, the RSX thread's largest cost is reading the PS3
command stream: ~3.5 ms a frame on the Odin. `HDFURY_MCOUNT=1` counts it.
A race at 1080p, per frame:

| kind | words | already held that value |
|---|---|---|
| vertex constants | 36,000 | 81% |
| vertex program upload | 32,000 | 44% |
| vertex arrays | 20,000 | |
| render state | 18,000 | 77% (with the arrays and textures) |
| textures | 14,000 | |
| draws | 11,000 | |
| total | 134,000 | |

Most of it is written, per draw, by a few of the game's functions: the
native RCS interpreter (live_rcs.cpp) is a small state machine that calls
back into the game for each draw: material state (0x3A5F58, setup 0x3A74C8),
the parameter binder (0x5914E8, through the constant writers 0x460F88 and
0x460E34), the vertex program loader (0x45ED7C) and the Edge builder. They
emit a material's whole state every time, and the walker reads it all back
(~26 ns a word).

The plan, in order:

1. Measure by producer: words and redundancy per producing function, and how
   much of the redundancy is within one command segment (an RCS stream's
   segment is built apart from the others and run later, so only what a
   segment itself wrote before can be known to hold when it runs).
2. Write less (owned producers, a step towards 3): skip what the same
   segment already wrote: a program already loaded at that slot, constants
   and registers with the same value, an unchanged material state. A check
   mode puts every skipped write in the stream as a marked NOP, and the
   walker confirms the register already held it when it got there.
   Expected: most of the 134,000 words, on both the walker and the game
   thread that writes them.
3. Native submission (the goal): the native renderer takes a draw's state
   from the game's data (the material record: programs, textures,
   parameters, render state; clean RE from the lifted code) instead of from
   registers the walker rebuilt, and RCS draws go to it as records with no
   commands. The walker keeps whatever is left.
4. A frame as a list of draw records can be drawn on a thread of its own and
   at a rate of its own: the way to 120 Hz with interpolation.

Not planned: speeding up the walker's per-word path. It would help, but it is
the part steps 2 and 3 remove.

### Where an RCS draw's state comes from (notes from the lifted code)

Step 3 needs a draw's state from the game's data rather than from the
registers the walker rebuilt. Read from the disassembly (clean RE: these are
notes on what the code reads, not a translation of it). Rc is the render
context the RCS interpreter keeps (live_rcs.cpp), flags its dirty word at
Rc+4.

- **Material**: op 0x13 sets the material table (Rc+0xC4) and op 0x1B its
  index (Rc+0xCC); the material is `table[index]`. Ops 0x11/0x12 set a pass
  key pair (Rc+0xD0, Rc+0xD4).
- **Technique** (0x3A73F8): the material's technique list (material+0xC: a
  count, then 64-byte techniques) searched for the one whose key pair matches
  the pass; its index is kept in Rc+0xE0 (and Rc+0xE4 caches the last hit).
- **Material state** (op 0x1C, 0x3A5F58 then 0x3A74C8), for technique T:
  - T+0x20 an effect id; when it differs from the last one (Rc+0xEC), the
    effect record E = T+0x10 is loaded: its vertex program record at
    E + u16(E+0x16) (program and default constants), and its vertex inputs
    (count u16(E+0xA), pairs (attribute id, slot) at E + u16(E+0x10)) into
    Rc+0xF0..0x12C; inputs no longer used are disabled.
  - The parameter binder (0x5914E8), over T's binding list (T+0x28, count
    T+8): each binding is two u16. The first picks the table, the per-draw
    matrix palette (top bits 11, Rc+0xD8) or the material's parameters
    (material+0x34), and an index into it; entries are 32 bytes, a data
    pointer at +0x18 and a count (or a texture object) at +0x1C. The second
    is either a texture unit (top bit set: the texture object is loaded on
    it) or a vertex constant register (the entry's count of vec4s, by
    writers specialised for 1 and 4).
  - The fragment program: T+0x14's record, as it is (0x591A70 patches its
    constants in place), or, when Rc+4 bit 0x800, a copy in a ring with the
    material's constants patched in (0x3B1BB8, 0x591738); set by 0x460D38.
- **Render state** (op 0x1D, 0x3A5EE8 then 0x3A7D30): a record with a flag
  word at +0x10 (depth test and write, blend on, alpha test, and more) and
  fields: blend factors u16 at +0x14/+0x16, alpha function +0x18 and
  reference +0x1C (a float, times 255).
- **Palette**: ops 0x16/0x17/0x15 set entry a's data pointer and count
  (palette + 32a + 24/28): the per-draw matrices.
- **Draw**: op 0x30, the Edge builder (0x3A6880, already native).

- **What they set**, register by register (native_resolve.cpp has the
  rules): the vertex program record also carries its input and output masks
  (0x1FF0/0x1FF4), 0x1EF8 and its own constants (loaded only when the effect
  changes); the fragment program header its shader control word (0x1D60) and
  two masks that make the texture-coordinate controls (0x0B40..); the render
  state record, with the render context's flags, sets depth test and write,
  blend, alpha test, factors, function and reference, colour masks
  (0x324/0x370) and 0x1D7C, with a masked case where the context turns a
  material's blending and alpha test off.

Checked two ways (HDFURY_RESOLVE): **verify**, every register, constant and
program word the resolver says a draw sets against the walker at that draw;
**mirror**, the walker's whole state at a stream's start (a marker) plus the
resolved state, against the walker's whole state at every draw. In a 60 s
race, 1.23 M draws: in every stream whose draws all have records, no
difference at any draw. The differences left (917 draws) all follow one of the
321 draws the Edge builder gives no record (0.03%): those streams would keep
their commands. So the stream's commands carry nothing a draw reads that the
game's data does not say.

**Using it** (HDFURY_RESOLVE=native): the game's code for 0x1C and
0x1D still runs, for its own bookkeeping, but writes into a scratch buffer;
a marker at each 0x30, before the Edge builder's words, gives the walker the
resolved state (only values that differ from what it holds). The picture is
the game's; no GPU errors. Two things are still taken from the game's output
until they are native: the fragment program's address (a fresh copy a draw,
the material's constants patched in) and the vertex inputs it disables. The
marker has to come before the Edge builder's array setup: injected at the
record's marker (after it), the disables overwrote the builder's slots and
the track lost its detail layers.

Not a win in this form. Per RCS draw (laptop): the game's calls cost 3.6 us
(material) + 0.5 us (render state) on the PPU; resolving costs 0.9 us and
reading the redirected output 0.8 us, both on top while the game's calls
still run; the walker takes 55 words (8 registers, 2 constants, 0.43
programs) instead of 174, but injecting costs 1.7 us, about what parsing the
difference did. A-B-B-A (clocks 167/155/147/147%): 55.1 / 50.3 / 50.0 /
51.9 fps. The gain is in replacing the game's calls: their side effects on
the render context (technique, effect, inputs, flags), the vertex input
disables and the fragment program's constants, native; and native draws
reading the resolved state directly instead of through the walker.

**The calls, native** (HDFURY_RESOLVE=native; HDFURY_RESOLVE_CALLS=game
keeps the game's, =check runs both and compares). What 0x1C does besides
writing commands, from the lifted code:
- the dirty mask: 15 when the pass key changed (Rc+4 0x10000; the technique
  is then reselected), else 3 for 0x40000 and 0xC for 0x180000; the flags
  cleared with 0xFFE2FFFF after;
- technique selection (0x3A73F8): the technique whose key words (+0, +4) sum
  as the pass's two do, the last hit (Rc+0xE4) tried first; its index into
  Rc+0xE0;
- a new effect (T+0x20 not Rc+0xEC): Rc+0xF0.. cleared, each (attribute,
  slot) pair of the effect stored at Rc+0xF0 + 4 slot, every other slot of 16
  disabled (0x1740 + 4 slot = 2), Rc+0xEC the effect, Rc+0x130 the count;
- the fragment program (mask 4, Rc+4 0x800): its code (size at header +0,
  64-aligned) copied into a bump ring (descriptor at Rc+0xE8, first word the
  next free address) and patched: each fragment constant binding has a
  12-byte descriptor (F + u16(F+0x12)) whose +0xA locates a patch id per
  vec4 (0xFFFF none); an id's slot list (header + u32(header + 24 + 4 id):
  a count, then instruction indices) takes the vec4, each word's halves
  swapped; 0x8E4 the copy's offset from local memory | 1;
- texture bindings whose entry has +4 bit 0: the entry's sampler word (+0xC)
  folded into the texture object: wrap S/T/R its 3-bit fields + 1, max
  anisotropy bits 9..11 (and an on flag, address bit 5), gamma bits 13..16
  (kept 0 for format 0x1A with the default remap and no signed channels).

0x1D only clears its dirty bit (0x20000) once the state is written.

Checked (=check, 410 k calls of a race): render context, every fragment
program copy (byte for byte), texture object words, input disables: no
difference. Per draw on the PPU: 0.6 us + 0.02 us native against the
game's 3.6 + 0.5, plus 0.85 us resolving: about 2.6 us less. Laptop A-B-B-A
(clocks 178/175/167/157%: 57.7 / 57.0 / 55.6 / 52.8 fps): no change in frame
rate beyond the clock's, and none in the walker's time -- injecting (1.5 us,
55 words a draw) costs what parsing the game's 174 did. That part goes when
native draws read the resolved state themselves instead of the walker's.

On the Odin it is a win already. A-B-B-A, headless, clocks the same
(2227/2246 MHz) in all four: 59.3 / 59.3 / 59.4 / 58.5 fps (vsync-held),
RSX work per frame p50 8.75 / 7.92 / 7.79 / 8.89 ms: about 1 ms a frame
less, and fewer late frames (11 / 11 / 7 / 15). Parsing the game's words
costs the ARM walker more than injecting does.

Where injecting's 1.6 us a draw goes (laptop): vertex program 0.36 us,
constants 0.52, registers 0.69. Most of it is comparing, not writing: per
draw it compares 45 program words, 9 constants and 61 registers with the
walker's to write 8 registers, 2 constants and 0.43 programs.

Native is now the default (with the native renderer; HDFURY_RESOLVE=0
keeps the game's commands).

**Towards the end state** (the walker no longer sees an RCS draw's state):
A. a native RCS state (native_resolve.cpp, hdfury_rcs_state): the walker's
   register file, transform program and constants taken at the stream's
   start marker, each draw's resolved state written straight in. Checked
   (HDFURY_RESOLVE_STATE=check) against the walker at every draw: 609 k
   draws in a race, all equal (outside the draw's own geometry registers);
   the streams with record-less draws too, since the resolver's marker does
   not depend on a record. Cost: 0.33 us a stream (28 k streams, 15 draws
   each) and 0.14 us a draw.
B. native draws read their render state (and stencil reference, depth
   bounds, blend colour), texture units, vertex program identity and both
   constant blocks from it instead of the walker (native_render.cpp st();
   patch 0047 gives the engine's constant and sampler helpers a state to
   read). The geometry stays the walker's (the Edge builder's words set it).
   Rebuilds follow the state's own change counters rather than the walker's
   method flags. HDFURY_NATIVE_STATE=check computes each from both: 597 k
   draws, no difference in any; pictures right, no GPU errors; =0 reads the
   walker's. Injection still on, so no saving yet.
C. lazy (HDFURY_RESOLVE_LAZY, on; =0 gives every draw its state as
   before): a draw's resolved state goes only into the native state; the
   walker is given what the stream changed (the differing values) at the
   stream's last draw (an 'L' marker in place of 'R'), and on demand before
   it reads it itself: a native draw declining (it then returns -1 and the
   engine decodes the draw again, patch 0048), a draw not offered to the
   hook, a pipeline's first translation, render-target texture units. The
   engine's "written" marks follow the render state drawn (patch 0048).
   Per stream ~2.9 hand-overs, each ~14 registers, 3.7 constants, 15
   program instructions. Checked at every draw where the walker was just
   given the state: equal; pictures right, no GPU errors.
   Walker cost per draw: laptop 1.6 + 0.17 us -> 0.11 + 0.83 (writing the
   resolved state in now pays for reading the PPU thread's records first);
   Odin 1.45 + 0.32 -> 0.25 + 0.67: about 0.85 us a draw less, ~0.2 ms a
   frame. Odin A-B-B-A (lazy / per draw / per draw / lazy, same clocks):
   RSX work p50 8.17 / 7.63 / 8.10 / 8.10 ms: within the runs' spread.
D. jobs as records with no commands (HDFURY_NATIVE_RECORDS, on with
   HDFURY_NATIVE=world; =0 every job's commands; =fallback every job through
   them, a diagnostic). The Edge builder writes, per job, a 'D' marker, a
   JUMP over the job's commands, then the commands as before (array
   offsets, 'N' marker, the draw). At the marker the native renderer draws
   the job in the walker's current state (patch 0049:
   rsx_draw_engine_offer_native, the engine's hook path with no geometry);
   if it declines, it clears the JUMP and the walker draws the commands.
   The record carries the job's vertex arrays (the mesh is fetched from
   them, not from the walker's registers: without that every mesh built
   with records came out as garbage). Only for jobs whose light term the
   renderer computes (or that have none). The JUMP word cost nothing:
   publishing get at it is what the hardware does too.
   Laptop: all 839 k jobs of a race from the record, pictures right; with
   =fallback all through their commands, pictures right. Odin A-B-B-A
   (records / commands / commands / records, same clocks): RSX work p50
   7.91 / 8.50 / 8.04 / 7.04 ms, p90 9.95 / 10.69 / 10.60 / 9.94: about
   0.8 ms (10%) a frame less; 1.6-1.7 M jobs from the record, none declined.

So the native renderer can take an RCS draw's whole state from these
records: programs and inputs from E, constants and textures from the
bindings, the fragment program from T, render state from the state record.
Next: a resolver that does, checked draw by draw against the registers the
walker rebuilds for the same draw, before any draw relies on it.

## Next

- Name each pass for certain (look at the targets' contents; the pass
  functions' callers in the engine).
- What the non-Edge sources are (particles, trails, HUD/fonts, sky): their
  functions against the subsystems above.
- The material system: what a material record holds (shaders, textures,
  state) and how many distinct shaders the game has.
- The handover: the RCS interpreter records a native draw list and writes one
  marker into the segment; the walker hands the marker to the native
  renderer, which draws into the same Vulkan targets at that point of the
  frame.

## Known issues (to chase)

**Comparing with RPCS3** needs its "Write Color Buffers" on
(`Video: Write Color Buffers: true`): without it the world is far too bright,
the glass track blown out to white. The same race (Talon's Junction), mean
brightness of the lower half of the screen: 150 with it off, 85 with it on,
about 90 here. Clips of the console show the glass dark too.

Fixed 2026-12-28, both in the native renderer's meshes (issue #76, "shadows are
glitchy"; the first also reported on the Odin on 2026-12-13):

- **Ship shadows in the wrong colour, without the track's pattern.** A ship's
  shadow is the track drawn again without the sun, where the shadow map says.
  That technique has its texture coordinates one attribute slot down from the
  lit one, and a mesh was found by address and the slots used only, so it drew
  the lit pass's mesh. A mesh's key now has what each slot holds
  (`slot_contents`).
- **A pad a ship passed over went black, but in the ship's shadow.** An effect
  turns off the vertex inputs it does not use, and the Edge builder then sets
  the formats of the mesh's own. With the state given to the walker late
  (HDFURY_RESOLVE_LAZY) the first came after the second, and a mesh first
  fetched then had (0, 0, 0, 1) for its lightmap coordinates, for the whole
  session. The turning off is now given at the draw's marker (`formats_now`).

`HDFURY_NATIVE=worldcmp` found neither: it keeps the walker up to date and
compares one draw at a time.

## The game's files: materials, models, textures (2026-12-18)

Worked out for the shader catalogue (docs/PLAN.md): every shader the game
can use, found in its files rather than recorded by playing. Readers in
`tools/gamefiles/`. All big-endian; "offset" is from the file's start.

**Archives.** USRDIR/data00..06.psarc (PSARC as PSDevWiki describes it):
~11.7k files. 1,632 `.rcsmaterial`, 643 `.rcsmodel`, 742 `.vex`, 7,333
`.gtf`; no separate shader files.

**`.rcsmaterial`: a material's technique list, as the game uses it in
memory, with offsets for pointers** (the layout native_resolve.cpp reads at
`material+0xC`). Checked on all 1,590 the disc holds; none fails.
- +0 technique count, +4 the techniques (64 bytes each).
- A technique T: +0/+4 the pass key words (the pass selects the technique
  whose two words sum as its own do), +8 vertex bindings, +0xC fragment
  bindings, +0x10 the effect E, +0x14 the fragment program F, +0x20 the
  effect id (8 bytes), +0x28 the bindings (two u16 each, as the binder
  reads them), +0x2C each binding's name key (u32, vertex ones first; the
  key as for passes: CRC-32 without the final inversion).
- **Open bindings.** A binding whose entry is 0xFFFF in the file is filled
  in when the material is loaded, by its name: the instance's parameter of
  that name (+0 of each 32-byte parameter), else the palette entry of that
  name, else it stays open (nothing bound). The palette's names are a
  string table in the game; entry *i* is the (0x16 + *i*)th name, after
  the pass name words. The texture ones: paraboloidReflectionTex 0x08,
  paraboloidIblTex 0x09, directionalLight0ShadowTex 0x11,
  directionalLight0LightmapTex 0x12, textureSpotNTex / textureSpotNShadowTex
  0x18/0x19, 0x1E/0x1F, 0x24/0x25 (N = 0, 1, 2), shadowMapTex 0x29,
  screenSpaceRefractionTex / ReflectionTex 0x32/0x33, zoneTexInner, Outer,
  InnerNearest, OuterNearest, Vis 0x3C-0x40, zoneAnisoPalette / Outer
  0x41/0x42, ambientShadowTex 0x4B. Checked against a race (Talon's
  Junction): every in-memory binding the file has open is what this gives.
- What those entries hold, as races bind them: shadowMapTex,
  directionalLight0ShadowTex the Z24S8 layout (format 0xB2; sampled with a
  depth compare), textureSpotNShadowTex a depth one too (0xB0);
  textureSpotNTex a colour, gamma-decoded; directionalLight0LightmapTex a
  one-channel target (format 0xA1, remap 0xA9FF, no gamma); the paraboloid maps one of three A8R8G8B8 layouts (0x85 and 0x86
  on the track, 0xA5 on ships). A pass's SpotN is the number of spot lights
  (Spot0: none): Spot1 binds textureSpot0Tex/ShadowTex, Spot2 those of
  spots 0 and 1.
- The effect E starts `SHO` + a version byte: u16 +0xA its vertex inputs,
  their (attribute, slot) pairs at E + u16(+0x10), the vertex program
  record V at E + u16(+0x16): instruction count and start slot (u16 +0,
  +2), input and output masks (+4, +8), the code at V + u16(+0x12).
- F: its header H = F + u16(+0x16): size (+0), the texture-coordinate masks
  (u16 +4, +6), the shader control word (+8), the code at H + u32(+0x10).
- The whole disc: 74,876 techniques, 3,570 distinct vertex programs and
  7,854 distinct fragment programs (byte for byte: the game patches each
  material's constants into its fragment programs, so structurally far
  fewer), 17,942 pairs, 418 pass keys. The common pass keys are in nearly
  every material: one technique per pass a material can be drawn in.

**`.rcsmodel`: a model, its material instances the runtime material
objects** (what render_state() and the binder read). Checked on all 623.
- A relocation table (its offset at +4): the offsets the loader turns into
  pointers.
- +0x2C the material instance count, +0x30 their list.
- A material instance M: +4 the path of its `.rcsmaterial` (the loader puts
  that file's technique list at M+0xC), +0x10 the flag word (blend, alpha
  test, depth test and write, colour writes), +0x14/+0x16 the blend factors,
  +0x18 the alpha function, +0x1C its reference (a float), +0x30/+0x34 its
  parameters: 32 bytes each, a name hash (+0) matching one in the
  material's file, +4 flags (bit 0: the sampler word applies), +0xC the
  sampler word, +0x18 a texture's `.gtf` path or the constants, +0x1C their
  count (or, loaded, the texture object).
- The whole disc: 15,682 instances, using 1,565 of the materials and 4,632
  textures; only 54 distinct render states.

**`.gtf`: textures.** The documented GTF header: version, size, texture
count, then per texture its attributes and the GPU's texture descriptor
(format, mipmaps, dimension, cube, remap, width, height, depth, pitch).
7,149 on the disc: DXT1/3/5 nearly all, a few A8R8G8B8 (some linear) and
B8; all 2D, 23 cubes.

**Still to map for the catalogue:** which passes draw each model's
materials, and each pass's targets (format, samples, depth): the pass keys
are set by the render command streams (ops 0x11/0x12) and the game's pass
code.

**Texture objects** (the 11 words a texture binding puts on its unit; worked
out with `HDFURY_TEXOBJ_DUMP=<file>`, each object a material binds with its
`.gtf` path, compared against the GTF headers). For a texture loaded from a
`.gtf`, every word follows from its header and the binding's sampler word
(175 of 175 a race binds):
- format: 1 (location) | cube << 2 | 8 | dimension << 4 | format << 8 |
  mipmaps << 16;
- address: 0x60000000 | the sampler fold (native_resolve.cpp's
  texture_fold: wrap S/T/R, anisotropy, gamma);
- control0 0x80078000; control1 the header's remap; filter 0x02063E80;
  image rect width << 16 | height; border colour 0; control3 depth << 20 |
  pitch; 0x0B00's word 0x2DC4; 0x1D00's 0.

Textures the game makes at runtime instead (formats fixed by its code, to be
tabled for the catalogue):
- one material parameter with no file (name hash 0x37B5DB58, in 7,553
  material instances);
- the 96 `billboard*.gtf` boards, replaced by a 512x256 linear texture
  (format 0xA4, pitch 0x400) of the game's;
- textures bound per draw through the palette (binding top bits 11): the
  game's render targets (reflection and environment maps and the like).

**Pass keys** (the technique key words; `tools/gamefiles/passnames.py`).
Each word is CRC-32 of a name, without the final inversion. The game keeps
the parts in one table (around 0x617438). The first word is the family,
the kind of geometry: `Static`, `StaticUncompressed`, `StaticQuake`,
`RigidBody` (the ships); the render context's Rc+0xD4. The second is the
pass, Rc+0xD0: the standalone `ZAlphaOnly`, `AmbientShadow`,
`SunOcclusionLightmap`, `SunOcclusionVertex`, or a lighting configuration
`[ShadowToAlpha|HalfBright][ZoneMode|ZoneTrans][Ambient|IBL|IleLightmap|
IleVertex][Sun][ShadowMap][Spot0-3][SVC0|SVC1]`. All 143 pass words on the
disc are named.

The passes' targets (`HDFURY_PASS_TARGETS=<file>`, a race at 1080p, joined
with the names): the lit (`HalfBright...`) and `ShadowToAlpha...` passes
draw into one A8R8G8B8 target (colour format 8) with a Z24S8 depth (format
2), no antialiasing grid; the `SunOcclusion...` passes into one 8-bit target
(format 9) with the same depth. Render context flags (Rc+4, less its dirty
bits): 0x3870 for the sun occlusion passes, 0x38F8 for the rest
(`HDFURY_PASS_DUMP=<file>`). `ZAlphaOnly` and `AmbientShadow` were not drawn
natively in that race.

**What a race draws of the catalogue (2026-12-27, laptop).** Cold caches,
everything prepared, then a race; what the game built itself against what
had been prepared. `PS3RECOMP_PIPELINE_TRACE=<file>` (patch 0068) logs each
pipeline the renderer builds and the screens; `HDFURY_SHADER_JOB_DUMP=<dir>`
keeps the job's lists; `HDFURY_CATALOGUE_LOG=<file>` gives each catalogued
pipeline's models, family and pass.
- The ZoneMode and ZoneTrans passes are 14,447 of the 26,687 pipelines and
  no ordinary race drew one. They are built last in the menus, or while a
  Zone event loads (it reads the Zone ship's model or an arena's). Zone
  events are lit simply: only Ambient, no spot light, no shadow map was
  drawn (Vineta K, Syncopia), a quarter of a track's Zone pipelines, so a
  loading event waits for those only.
- The Zone palette textures, as those events bind them: zoneTexInner, Outer
  and their Nearest DXT5 without gamma, zoneTexVis A8R8G8B8 with it;
  screenSpaceRefractionTex R5G6B5 without. The catalogue had guessed gamma
  for them all, so none of its Zone shaders were the ones drawn.
- Each pipeline is in seven models' lists on average: the job builds it once.
- The form with the light term in a CPU buffer was never drawn. The one with
  a single vertex buffer was, by materials that have the term, in a race
  after several others (the world pass then left millions of draws to the
  engine: textures, no variant). The catalogue has the second in place of
  the first.
- Drawn by no model, or in the pass "Ambient" by itself, and so missed at
  first, about 50 pipelines a race: the trails (family StaticUncompressed)
  and the reflection maps (RigidBody, into R5G6B5, no gamma), both of the
  materials' files; and the draws of the executable's own effects.

**What decides a draw's pass (2026-12-28).** A material has a technique for
every pass; its mesh decides which few it is drawn in. Checked on every
world draw of a race whose technique is known (1,041), none against:
- how it is lit, by its vertex format: an attribute 0x26A7B665 (lightmap
  coordinates) is IleLightmap, 0x1AAF7631 (baked light) IleVertex, neither
  Ambient. Sun occlusion likewise (SunOcclusionLightmap / Vertex);
- SVC1 is the pass with the light term, SVC0 without: SVC1 draws are always
  the form with the term in the shader (but for the fallback of a long
  session);
- the family is the model's: a track Static, and StaticQuake under a quake;
  its moving parts, ships and everything else RigidBody;
- IBL and the ShadowMap passes are the ships';
- a Zone event draws Ambient whatever the mesh has.

In `.rcsmodel`: +0x1C mesh count, +0x20 their list; a mesh's +0x10 (u16)
submesh count, +0x18 their list; a submesh's +0 material, +0x30/+0x34 its
parts, +0x38 its vertex format (u8 count, then an attribute id every 8 bytes
from +4).

So the catalogue has 7,900 pipelines, not 26,900 (`tier_of`,
shader_catalogue.cpp): 2,500 for every ordinary race, 2,100 for Zone, and a
rare tier (a track's shadow map, its spot lights on what has no baked light,
the fallback form). They hold
all that the laptop's play so far drew of the old catalogue. From cold, on the
laptop: straight into a race, about 45 s of loading before, 10-15 s now,
9 pipelines of 270 missed either way; "Everything" 17 min before, 4 now.

Still missed: a few draws of mirrored meshes (front faces culled).

**The spot lights (2026-12-30).** They were all in the rare tier at first, as
the tracks looked at then drew none. Anulpha Pass does: from cold, 6.6 s of
SPIR-V and 3 s of the driver's time in the race, one second of it at 2 fps
(Legion Tab). Of its 640 rare pipelines the race drew 47, every one a static
mesh with baked light (IleLightmap, IleVertex) under Spot1 or Spot2, with no
shadow map and not the fallback form; those are in the race's tier now, about
90 a track like this one. The record of what is built (shaders-done.txt) also
says which translator and which picture shape it was built with: programs that
read the pixel position have the shape's scales built in when the picture is
not at the game's own size, so another resolution needed some built again,
and was not getting them.

**The rest of them (2026-12-30).** What a cold race still built over 2 ms, each
with its cause (Legion Tab, 18 on Anulpha Pass):
- ships in a track's spot lights (RigidBody, IBL or Ambient, with the shadow
  map): in the race's tier;
- StaticQuake meshes under Spot1+: likewise, as the Static ones are;
- some files are in two of the disc's archives and differ (hd_muzzleflash's
  material: a race draws data00's): both copies are described;
- a texture file has one object, and each binding writes its sampler words
  there. A file bound twice with different ones (Vineta K's water, a glass) is
  sampled both times as the last binding says;
- textures the game swaps while running (a track's billboardN): described as
  the file has them and as the game sets them;
- the medals reflect a picture from a file, not a race's reflection map: a
  fourth layout of it, for them;
- billboards are reflected by their Static technique too;
- in a Zone event the pads keep their ordinary Ambient pass: in the Zone tier;
- the reflection maps' blend is described with the port's own pipelines.
After it, in 95 s from cold at 1440p, Vineta K and Anulpha Pass build nothing
over 5 ms. Left: one draw of a Zone event's first frame that the engine makes
itself (its layout is not the native renderer's, so it is in no list), 12 ms.

**Shared pipelines, and the demos (2026-12-31).** A material asked for a
pipeline of its own in each pass, and over 80% of the 1,400 to 2,200 a cold
race made while running were copies of one it had: they are shared now, by
what they are made of (`shared_pipeline`, native_render.cpp), until the next
track. Anulpha Pass, Legion Tab: 6,678 builds and 607 ms to some 350 and
100 ms. The title's demos count as races: held for their shaders like one, and
let go at the first button (the game leaves a demo only once it has loaded).
They showed that a track's spot lights fall on plainly lit meshes too
(Ubermall's signs): in the race's tier now, 4 to 66 pipelines a track.

Resetting a command buffer is 1 ms of every frame in Qualcomm's driver, by
buffer or by pool; off Windows a thread of its own does it (patch 0083). The
drawing thread is that much shorter; no change in fps could be told from the
races' own spread (57.2 and 59.1 with, 61.8 and 52.3 without).

**A long session (2026-12-28).** After several races the world pass left
millions of draws to the engine. The backend has 2,048 objects (targets,
textures, views); when none was left no texture could be made, and one that
failed once was never tried again. Three things, each on its own:
- the game's changes of width: each made a new colour copy of the depth
  target, and the old one was refused its release (patch 0072): 8 MB at
  1080p, some 200 in the first minutes;
- the native renderer kept every track's meshes, textures and material
  pipelines. It lets go of them when the game begins to read another track
  (`new_track`, native_render.cpp);
- a failed texture is now tried again, and when the table is full those not
  used lately go first.
27 minutes of demo races, ten track changes: no draw declined, targets flat
at 60, 750 to 6,300 meshes held (13,000 after nine minutes before).

Two faults found with it. A material's pipeline was found by address, vertex
program and state: two techniques can share all three, so the technique is
in the key now. And the shader job and the game translated programs at once
through the decompilers' static buffers, with only the job taking the lock:
now and then a draw got a shader mixed from two, for the session (patch 0070).

`HDFURY_STALE_CHECK=1` checks resident meshes, pipelines and vertex programs
against the game's memory while it runs; the native renderer's 5 s report has
the backend's objects by kind (patch 0071).

**The executable's effects.** EBOOT.elf's data holds 139 `SHO` records
(0x5FF280, 0x74C880-0x75CB80), laid out as the materials' E and F: the word
at +4 is 0 for a vertex program, 1 for a fragment program. The HUD, front
end, particles, sky and post chain draw with them; the code pairs them and
sets their state, so the pairs are tabled: `HDFURY_LATE_LOG=<file>` logs each
with its registers, and `tools/gamefiles/builtin_table.py` makes
`game/shader_builtin.inc` (addresses and registers only) of the logs. To add
draws of a mode not logged yet, log it and give the tool the table and the log.

With these a race from cold misses 8 pipelines of 267 (0.16 s of the
driver's time; 50 and 1.2 s before): materials drawn without culling, the
reflection maps' blend. A Zone event from cold: 6 of 222 on Vineta K, 5 of
84 on Syncopia.

## The Fury menu's ship (2026-12-28)

The Fury theme draws a ship as a cloud of about 55,000 particles
(`data/fe/fury/*.points2`): one unindexed quad draw of about 220,000 vertices,
then trail passes that feed back on themselves. The music's level per band
moves and lights it, and the heavy pixelation now and then is the theme's own
effect (the emulator shows it too). Ours was sparse, dim and often black, for
two reasons, both in the draw engine:

- **Most of the particles were dropped.** The game sends the draw as runs of
  256 vertices, and the engine kept 256 runs and discarded the rest without a
  word: everything past 65,536 vertices. Runs that continue each other are now
  one (patch 0073), and dropping any is logged.
- **The particles' sprite was read wrongly.** It is a linear texture with mip
  levels, and the lower levels are stored at the top level's pitch; we read
  them packed. Particles are a few pixels across, so they nearly always use
  those levels (patch 0075).

Mean brightness over 60 captures, a second apart: 9.3 with patch 0073 alone,
28.2 and 24.6 with both; RPCS3 with "Write Color Buffers" on, 34.9 and 35.7.
It looks the same but may still be somewhat dimmer. The ship's path is random,
so compare many captures, not pairs.

Decoding 220,000 vertices a frame cost 8 to 15 ms on the laptop, so a very
large draw whose arrays nobody has written since (the write watch says) is kept
decoded, and the native renderer keeps it in a buffer of its own (patch 0074,
`held_geometry`): about 1 ms. The native renderer now starts at boot; it used
to wait for the first model, and these menus submit none.

`HDFURY_PEEK_F32=[*]<addr>[:<count>[:<stride>]][,...]` prints guest floats
every second (`*` follows a pointer).

## Resolution and aspect ratio (2026-12-19, in progress)

Goal: 16:9, 16:10 and 21:9 at 720, 1080, 1440 and 2160 lines, built so
dynamic resolution scaling can follow. Branch `render/resolution`.

**How it works.** The game keeps rendering for its display mode (1920x1080,
or 1280x720 for 720 lines or fewer). Its display-shaped targets are
drawn at another size on the host: the scene, the post chain and the display
buffer (patch 0066, `rsx_render_scale.{h,c}`). A target is scaled when it is
16:9 (or 32:9, the 720p 2x sample grid) and at least a quarter of the
display's height. Shadow maps (square), reflection maps (2:1) and the small
targets the CPU reads back (exposure 240x135, the 32x32 depth test) keep
their size. The horizontal and vertical scales can differ: that is how
16:10 and 21:9 are drawn.

Everything that talks to the engine stays in the game's pixels; the backend
converts where it touches a host image. `vk_eng_obj` keeps `w`/`h` as the
host size plus `sx`/`sy` (0 means 1):

- target creation (host-sized images; a scaled target starts cleared, the
  game's seed bytes are not uploaded);
- viewport and scissor per draw (the engine's `vk_eng_draw_impl`, the native
  renderer's `record_draw` and shadow-map draws, via
  `rsx_vk_native_ctx::scale_x/y`);
- views, feedback snapshots and crops carry the source's scale; crop
  rectangles and depth conversions are converted;
- read-backs (colour and depth: the host rectangle copied out, the nearest
  host pixel per game pixel) and writes (the game's rows spread over the
  host rectangle);
- WPOS: `fp_alpha.w` = 1/sx for a draw into a scaled target (set by the
  engine per draw, `eng_note_wpos_scale`); the y/x scale ratio is built into
  the program text by the translator. With no scale the program text is
  byte-identical, so caches still match.
- `game/scene_aa.inc` (edge smoothing) had 1920x1080 hard-coded: it now uses
  its target's size and the source's dimensions.

**Shape.** The race camera's aspect ratio is the float at `0x732878` (16/9,
right after 4/3 at `0x732874`; build 02.51). Found by bisecting the nine
16/9 constants in the executable with `HDFURY_POKE_F32`: only this one
changes the picture. Setting it to the output's aspect keeps the vertical
field of view and widens (21:9) or narrows (16:10) the horizontal one.

**HUD.** A draw into one of the game's display buffers that samples no scaled
target is the HUD (the scene's composite samples the scene). The engine
marks it in `sink_bind_textures` (`rsx_render_scale_set_hud`). Matching only
the last presented surface missed it, because the game draws the next frame
into the other buffer. HUD draws use the smaller of the two scales on both
axes, centred (`rsx_render_scale_map`): a 16:9 band at the sides on 21:9,
above and below on 16:10. The scene fills the target.

**Checked on the laptop** (screenshots in a race): 2560x1440 and 3840x2160
at 16:9; 2560x1080 with aspect 64/27; 1920x1200 with aspect 1.6. Scene,
HUD, shadows, reflections and exposure all correct. The laptop manages
about 29 FPS at 1440p and about 32 FPS at 2160p.

**Settings** (Display tab, at the next start): Resolution (720p, 1080p,
1440p, 2160p, Display) is the line count; Aspect ratio (16:9, 16:10, 21:9,
Display) sets the width. 21:9 is 64:27 (2560x1080, 5120x2160); Display is
the primary screen's desktop size, read once at start. They reach the game
as `HDFURY_RESOLUTION` (720, 1080, 1440, 2160, any line count, `display`,
or `<w>x<h>` outright) and `HDFURY_ASPECT` (`16:9`, `16:10`, `21:9`, any
`<a>:<b>` or number, `display`); the environment wins over the file.
`render_shape()` in `game/main.cpp` turns them into the game's display mode
(720p for 720 lines or fewer, else 1080p), the render size
(`rsx_render_scale_set`) and the camera aspect, written at `0x732878` after
the load only if 16/9 is there (another build is left alone). The log says
`[boot] render: <w>x<h> (aspect <a>), the game at <mode>`.

Checked on the laptop, in a race, from settings.ini: 720 lines at 21:9
(1706x720, the game's 720p mode with a horizontal scale: new) and 1080
lines at Display (this screen is 3440x1440: 2580x1080 at 43:18). In the
720/21:9 shot the weapon name under LAP read "achine Gun", cut at its left:
maybe its slide-in, maybe a clip rectangle the HUD mapping misses. Worth a
look side by side with 16:9.

**Developer switches:**

- `HDFURY_POKE_F32=<addr>=<float>[,...]`: floats written after the ELF
  loads (after the camera aspect, so it can override it).
- `HDFURY_SCALE_LOG=1`: each new draw size, target and scale, from the
  engine and native paths.
- `HDFURY_GAME_SCRIPT="until=InGame,wait=30,shot=<file>.ppm"` takes a
  screenshot in a race. The overlay must be drawing something for the shot
  to be saved, so add `HDFURY_SHOW_FPS=1`. Shots are the window's size,
  scaled down from the render size. `tools/drive-to-race.sh` gets there
  (with `PS3RECOMP_VK_WINDOW=1`, and 60 s after InGame for the shot).

**Next.**

1. **Culling:** a longer 21:9 run watching for objects popping in at the
   sides. The game's culling may use its own aspect or field of view; none
   was seen in single shots.
2. **Settings:** done (above).
3. **Window fit:** done. The presented frame (`s_vk.color`, the
   read-back and the present thread's images) is the render size, not the
   game's display size (patch 0067): 1440p and 2160p were squeezed through
   1920x1080 on the way to the window, and the shape was lost. The window
   blit's existing fit then letterboxes or pillarboxes it. The desktop
   window is not resizable and opens in the picture's shape (the render
   size, shrunk to 85% of the screen's usable area); fullscreen shows bars
   where the shapes differ. Checked: 1706x720 in a 21:9 window at 60 FPS,
   and 16:9 fullscreen on a 3440x1440 screen, pillarboxed. F11 in a race
   (the game script's `f11` step) goes to 3440x1440 and back to 1706x720,
   the picture right both ways. Each switch stalls about 2 s (presents
   0.7 a second, 99% of the time inside present) and then recovers, the
   same with no scaling: not this change, but not checked against an
   older build either. Worth a look.
4. **16:10, optional:** "Vert+" (keep the horizontal field of view, show
   more above and below) needs the game's vertical field of view, not found
   yet.
5. **Width drift:** done. The game's own horizontal dynamic resolution is
   off (scene_width.cpp), so nothing but ours changes the scene's size.
6. **Dynamic resolution scaling, later:** allocate targets at the maximum
   scale, draw at the current one (viewport and scissor as now). Passes that
   sample an earlier target then scale their coordinates by current/maximum
   and clamp at the drawn edge, which goes in the same shader patching as
   WPOS. A GPU-time controller and an upscaler (bilinear, then a sharper
   one) present the drawn rectangle. Wanted (2026-12-28): Qualcomm's upscaler
   on Android, the usual choice of them on the PC targets.

Also seen: the laptop's frame rate varies between runs of the same build
(58-60 FPS in one race, 30-44 in the next). Moonlight, closed mid-session,
was not the whole cause. It hasn't been measured properly yet: it needs an
A-B-B-A set with clocks logged.
