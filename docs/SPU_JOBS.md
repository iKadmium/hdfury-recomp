# SPU jobs: inventory

Every SPURS workload in the game runs under one policy module, the Wws job
manager (image 360460871, loaded at LS 0xA00). This is the list of what the
jobs are, measured in a race, as the starting point for doing each one
natively (GPU shaders for graphics/data-parallel work, a host thread pool for
gameplay work, host libraries where they exist) and never through SPURS.

## How it was measured

`HDFURY_JM_TRACE=<file>,<delay s>,<seconds>` (game/jm_trace.cpp) follows every
job-manager thread: DMA GETs and PUTs (ea, size, lsa) and indirect branches,
timestamped. `tools/jm-trace/jobinv.py` splits that into jobs: a job runs from
its 192-byte descriptor GET (into LS 0xC00) to the job manager's exit to the
kernel (LS 0x9C0); its queue is the workload whose data holds the 128-byte
command line GET into LS 0xD00 (16 commands `0x00C00001` + descriptor EA per
line); its module is the code GET into LS 0x4000, matched against the lifted
module manifest.

## Race, 2 s (2026-12-12): what is left

After the native Edge builder, the native RCS interpreter, native MP3 and
the native reflection maps, no EdgeGeom, LiveRcsBlackBox or LibMP3 job runs
in a race, nor the first LightProbes module. What does (laptop, Release,
`HDFURY_JM_TRACE`, a 2 s window in a race):

| Queue (workload) | Module | Jobs/s | Host µs/job | Core % | In bytes/job | Out bytes/job | Notes |
|---|---|---|---|---|---|---|---|
| RayMesh | 6a9bbdb29c7f | 3,321 | 111 | 41.8 | 52 K | 176 | Gameplay: ray casts against collision meshes. |
| Trails | 28740c17410f | 476 | 158 | 11.1 | 12 K | 16 K | Ship trails; output to RSX local memory too. |
| SweepVolume | a9e29d81b8f6 | 476 | 65 | 3.6 | 22 K | 1 K | Gameplay: swept-volume collision. |
| LightProbes | 3e9c2e337ef0 | 68 | 253 | 3.0 | 3.8 K | 20 K | Streams probes into the 32 slots the reflection maps blend (8 KB out from 1.5 KB in). |
| MaintParticles | not lifted (code at 0x6B3000) | 266 | 70 | 2.5 | 18 K | 9.7 K | Runs interpreted. |
| MagstripWake | 531d754cc81f | 348 | 50 | 2.0 | 26 K | 26 K | |
| MaintParticles | b35e9862e6d5 | 93 | 40 | 1.0 | 14 K | 7 K | |
| SingleSpu (own SPURS instance) | 565d16c56e0a | 59 | 132 | 0.8 | 16 K | 128 | |

About 66% of a core of job time, plus the job manager's own.

## Race, 2 s, 6 SPU worker threads (2026-12-08, before the native Edge builder and RCS interpreter)

Host time is per job, including the job manager's own work for it (code and
input DMA, context switch, bookkeeping). Core % = share of one host core.

| Queue (workload) | Module | Jobs/s | Host µs/job | Core % | In bytes/job | Out bytes/job | Notes |
|---|---|---|---|---|---|---|---|
| EdgeGeom (wid 2, 3) | f976d268e0cf (67 KB) | 38,112 | 18.0 | 85.5 | 61 K (67 KB of it code) | 0 (hole written natively) | PlayStation Edge Geometry. Already native inside the job (index list in place, vertex light term); the cost is dispatch. |
| LiveRcsBlackBox (wid 0) | c94c11297c60 (55 KB) | 912 | 352 | 65.1 | 39 K | 13.6 K | Writes to RSX local memory (0xC07Cxxxx) plus small records in main memory. Unknown purpose yet. |
| RayMesh (wid 6) | 6a9bbdb29c7f (7.9 KB) | 2,438 | 112 | 30.4 | 62 K | 176 | Gameplay: likely ray casts against collision meshes; 176-byte result. Hot loop toggles bits in a bitmap (LS 0x5820). |
| LightProbes (wid 9) | b607b8e6ee7c (2.3 KB) | 690 | 300 | 18.6 | 131 K | 32 K | Reads and writes 16 KB blocks in RSX-visible memory (0x434xxxxx). |
| LightProbes (wid 9) | 3e9c2e337ef0 (2.2 KB) | 192 | 240 | 4.6 | 3.8 K | 20 K | Second LightProbes module. |
| LibMP3 JobList (wid 4) | 6659eade9f24 (55 KB) | 34 | 3,117 | 10.8 | 193 K | 151 K | MP3 decoding (music). |
| LibMP3 JobList (wid 4) | 1e5c03960336 (105 KB) | 34 | 1,012 | 3.4 | 182 K | 72 K | Second MP3 stage. |
| Trails (wid 8) | 28740c17410f (19 KB) | 344 | 130 | 4.7 | 12 K | 16 K | Ship trails; output to RSX local memory too. |
| MaintParticles (wid 7) | not lifted (code at 0x6B3000) | 237 | 127 | 3.6 | 25 K | 16.5 K | Runs interpreted: its module is missing from the lift manifest. |
| MaintParticles (wid 7) | b35e9862e6d5 (24 KB) | 193 | 43 | 0.9 | 21 K | 0.7 K | |
| SweepVolume (wid 5) | a9e29d81b8f6 (3.5 KB) | 348 | 48 | 1.8 | 22 K | 1 K | Gameplay: swept-volume collision. |
| SingleSpu (wid 1, own SPURS instance) | 565d16c56e0a (1.2 KB) | 43 | 166 | 0.7 | 16 K | 128 | |
| MagstripWake (wid 10) | — | — | — | — | — | — | No jobs in this window. |

Total ~230% of a core of job time, against the ~2.2 cores the job manager
runs in a race (SPURS_ADMIT_STATS). Edge is the largest by far, and almost
all of it is dispatch rather than work.

## Edge: the PPU side so far

- The job commands (`0x00C00001` + descriptor EA, 16 per 128-byte line, from
  data+0x80 of the queue, e.g. 0xDBDD80) are stored by guest function
  0x003A6880 on PPU threads 5 and 6 (named "10025310"/"100253a0", entry
  0x71C078). It is not a small push but the whole Edge submission builder
  (~1,650 lifted lines): it reads the geometry segment state, builds the
  192-byte descriptors and input lists, and writes the commands; r8 carries
  the Edge module's EA (0x694100). Its only direct caller is 0x003A4A10,
  itself reached through a function pointer (a task run by those threads).
- The queue's control line (data+0x00..0x7F, e.g. 0xDBDD00) is written by a
  small Wws job-queue library around 0x479304-0x47A400 (0x479304, 0x479788,
  0x47983C, called from 0x47A278 and others; main thread, threads 8 and 17):
  header (the job manager's EA 0x6F7380, 0x2D80, ...) and 0xFFFF fills --
  initialisation and reset. No high-rate plain stores to it in a race, so
  the run-time publish is atomic (lwarx/stwcx, not seen by PPU_WWATCH) or
  goes through that library.
- Consumer: the RSX, which parks on the command-buffer hole each job fills.
  Nothing on the PPU seen waiting for Edge results yet.
- Owning a PPU function natively: the lift has no per-function override, and
  `--weak` would make all ~30k functions weak (no inlining). A targeted way:
  compile only the chunk that defines func_X with `-Dfunc_X=func_X_lifted`
  (the function table and callers live in other chunks), and define func_X
  in port code, calling func_X_lifted where it declines.

## Edge: the submission builder (option 1: replace it natively)

The port now owns guest function 0x003A6880 (game/edge_submit.cpp, via
`HDFURY_PPU_OWNED` in game/CMakeLists.txt and tools/ppu_owned.py); it wraps
the lifted builder for now. `HDFURY_EDGE_SUBMIT_CAP=<file>,<delay>,<calls>`
records the builder's inputs and outputs per call (~8k calls/s in a race,
1-15 jobs per call, mostly 1).

How it is reached: the renderer's per-draw-item dispatch 0x003A620C switches
on the item's type byte (+6): 1 -> 0x003A6854, 5 (Edge) -> prelude 0x003A73D4,
which takes segment <index> from the item's array (+0x18), tags it with the
item's byte +7, and tail-calls the builder with r3 = renderer context
(0x76C710 / 0x76D2F0, one per view), r4 = segment | flags.

Segment record (the game's geometry data, 0x43xxxxxx):
+0x10 position offset (3 floats), +0x20 position scale (1/128 x3),
+0x30 job count, +0x34 table of 16-byte per-job headers (stride 0x80),
+0x38 attribute-stream list (count byte; 8-byte entries: B9D31B0A position,
DE7A971B, 7493D450, 427214FC, 868F8229 the light term), +0x48/+0x4C index
data EA / size<<16, +0x50 vertex data, +0x60 its size.

Per job the builder writes a 192-byte descriptor and, 64 bytes before it, the
input DMA list (8 x (size, EA)): index data, vertex data, a shared per-view
0x80 block (0xDDDE80), the job's 16-byte header, a per-call 0x40 block. The
descriptor's +0x40.. is the parameter block native Edge reads (+4 hole EA,
+0x10 scale, +0x20 offset, +0x30 flags, +0x34 stride, +0x38/+0x3C lights,
+0x40 attribute IDs).

The command stream the builder writes itself (PPU side, per draw), then the
hole:

    1EFC  vertex-program constants (0x100.. matrices; 0x1D2 scale, 0x1D3 offset)
    08E4  shader program
    1D60 0B40 183C 0A74 1D7C 0310 0304 0314 0308 0A70 0324 0370   state
    1740/1680  vertex array 0: the segment's vertex data in place (s16 x3, stride 18)
    hole: a jump-to-self, 128-byte granular, that the job overwrites with
          [term attribute array or constant] IDX_ARRAY (the game's index list
          in place) BEGIN(triangles) DRAW_INDEX... END

So the RSX already reads vertices in place and the vertex shader decodes
them; Edge's job only computes the light term and writes those few commands.
A native builder writes them inline, at submission, instead of reserving a
hole and queueing a job: no descriptor, no queue, no SPU, and the RSX never
parks on a hole.

The builder itself (reconstructed from its code) does not write the shader,
constants or state -- its caller does. It binds the segment's attributes to
vertex inputs (vertex formats), then per job writes the vertex offsets and
either reserves the hole and queues the job (Edge on: renderer context +4
bit 12) or draws the job's index list directly (Edge off). The light-term
matrix is the instance's 4x4 (`*(R[0xD8] + 32 R[0xB8] + 0x18)`), stored with
the translation in the last row.

### Native (done): game/edge_submit.cpp, on by default

`HDFURY_EDGE_SUBMIT` (default 1): the port's builder writes the formats and
offsets and, in place of each hole, the light term (computed here: the shared
core in game/edge_inventory.cpp, `hdfury_edge_light`) and the indexed draw of
the game's index list. No descriptor, no queue, no SPU, no hole for the RSX to
wait on. `=0` runs the game's builder; `=verify` runs the game's builder and
checks the native one against it: the stream outside the holes word for word,
and each hole's native contents against what the job later writes there.

Race results (2026-12-08):
- verify: 99.8% of calls write the same stream (the rest are calls where
  the game's stream jumps to a new segment, which the checker does not
  follow); 99.7% of holes the same to the bit (words and term bytes);
  the rest differ in the light term only.
- frames look right (track, ships, lighting).
- workload (SPURS_ADMIT_STATS, A-B-B-A, last-second samples): EdgeGeom
  ~129% -> ~88% of a core; all SPU jobs ~356% -> ~296%.

### Still on the SPU (as of 2026-12-08; since gone)

The SPU-side submissions below stopped with the native RCS interpreter
(LiveRcsBlackBox, next section): a 2026-12-12 race runs no EdgeGeom job.

- The rest of Edge (~11k jobs/s in a race) is queued by the SPU: the
  LiveRcsBlackBox job module (c94c11297c60) PUTs Edge job commands (8 bytes,
  from its LS 0x119D0/0x119D8) into both EdgeGeom rings and 256-byte
  descriptors (from LS 0x11AE0) into the descriptor rings. Together with its
  writes into RSX local memory (0xC07Cxxxx), it looks like an SPU-side
  render-command builder: the next thing to reconstruct, and with it the rest
  of Edge.
- Not Edge submitters, for the record: 0x003A74C8 is per-material setup
  (binding table R+0xF0, shader, constants via 0x591738/0x591A70, direct
  draws via 0x460D38); 0x003A6280 sets up the per-view Edge
  block (viewport, scissor, matrix; R+0x140, the shared 0x80 block in every
  job's DMA list); 0x003AD144 / 0x003AD30C switch the gcm context between
  16 KB stream segments.

Port-owned functions: `HDFURY_PPU_OWNED` in game/CMakeLists.txt,
tools/ppu_owned.py. Only the lifted definition is renamed (func_X_lifted);
every call, in any chunk, reaches the port's func_X.

## LiveRcsBlackBox: an SPU render-command-stream interpreter

What it is (2026-12-08):
- The renderer (guest 0x003A8190, exported through stub 0x005F873C; called
  from the engine's pass code at 0x53281C, 0x534AD8, 0x5368F8, 0x538720,
  0x53A638, 0x53C580, on render threads 5 and 6) hands a **render command
  stream** (RCS) to the SPU. It snapshots the renderer context R (352 bytes;
  word 0 replaced by the stream's EA), the gcm context (16 bytes) and the
  matrix palette (R+0xD8, R+0xDC * 32 bytes), and queues a LiveRcsBlackBox
  job. Before the call the engine swaps a temporary gcm context into R+0x154
  whose buffer is a 32 KB command segment (begin = current, end = begin +
  0x7FFC, callback 0x718DD0); it has already written jumps into the main
  stream to those segments (0x5F8720). The job fills the segment.
- The job (module c94c11297c60, ~1 ms each, ~35/s in a race) interprets the
  stream: a reader (LS 0xC9F0, 128-byte chunks into LS 0x11C80) returns the
  next word; opcode 1 ends the stream; otherwise it calls
  `table[LS 0x11680 + 4 * op]` (47 opcodes, 0x00-0x30, 0x3D, 0x3E). For type
  5 draws it queues Edge jobs itself (the remaining ~11k Edge jobs/s).
- Opcode operand counts, from real streams (`HDFURY_RCS_DUMP`):
  13:2, 16:3, 12:1, 2B:1, 17:3, 15:2, 1B:1, 2D:2, 11:1, 1C:0, 1D:0, 30:1.
  A typical object: `17 5 <ptr> 1`, `17 6 <ptr+0x10> 1` (constant blocks),
  `1B <n>` (matrix index: R+0xB8), `16 48 <ptr> 1`, `2D <a> <b>`,
  `[11 <hash>]`, `1C`, `[1D]`, `30 <segment|flags>` (draw an Edge segment:
  the r4 the PPU builder takes), `2B 1`.
- So the stream is a script of renderer calls. The renderer's exports
  (stubs 0x5F860C-0x5F877C) include the PPU draw dispatch (0x3A620C), the
  per-view setup (0x3A64A4), the state helpers the PPU path calls before
  each draw (0x3A5F58, 0x3A5EE8) and the gcm helpers.

Opcode semantics (from the module's handlers; R is the job's copy of the
renderer context, `dirty` is R+4):

| op | operands | effect |
|---|---|---|
| 13 | a b | R+0xC4 = a (material table), R+0xC8 = b, R+0xEC = 0; dirty 0x1F0000 |
| 11 / 12 | h | R+0xD0 / R+0xD4 = h; dirty 0x10000 if it changed |
| 16 / 17 | a p n | palette (R+0xD8, 32-byte entries) [a]+24 = p, +28 = n; dirty 0xC0000 / 0x40000 |
| 15 | a n | palette [a]+28 = n; dirty 0x100000 |
| 1B | n | if R+0xCC != n: dirty 0x1F0000; R+0xCC = n (material index) |
| 2D | a b | R+0x14C = a, R+0x150 = b (the lights Edge's term reads) |
| 2B | v | dirty bit 0x2000 = (v != 0) |
| 1C | | emit material state if dirty & 0x1D0000: the PPU's 0x3A5F58(R) |
| 1D | | emit if dirty & 0x20000: the PPU's 0x3A5EE8(R) |
| 30 | x | draw Edge segment x (segment \| flags): the Edge builder (R, x) |
| 01 | | end; the main stream CALLs the segment (0x45F5C0 writes the CALL), so it ends with RET |

### Native interpreter (default; HDFURY_RCS_NATIVE=0 off)

game/live_rcs.cpp interprets the stream at submission on a private copy of
R and its palette (scratch guest memory per thread), calling the game's own
PPU functions for 1C/1D and the native Edge builder for 30, writing into the
segment's gcm context and ending with RET. Any other opcode sends the whole
stream to the SPU as before.

Race (2026-12-09): every stream handled natively (no fallbacks, no
failures); frames look right; all SPU job time ~135% -> ~72% of a core
(A-B-B-A), LiveRcsBlackBox gone, EdgeGeom idle.

Not yet verified to the bit. `HDFURY_RCS_CAP` + `HDFURY_RCS_SHADOW=1` record,
per stream, what the job writes (following its jumps) and what the
interpreter writes; the comparator (out of tree) folds Edge draws/holes.
Streams agree for their first 20-50 commands, then differ in:
- vertex-program constant values (0x1EFC): the job reads its matrices when
  it runs, later than submission (values differ per job, the native ones are
  the same for all streams of a frame) -- expected;
- fragment program addresses (0x08E4): copies go to a ring, so addresses
  depend on allocation order -- probably benign, contents not compared yet;
- some texture setups (0x1A00 + 0x20 n): some only the address, a few the
  format or unit -- not explained yet.

Made the default on 2026-12-10, on a play test: on current main, a race
handled ~20,000 streams (2.9 M commands) natively with none sent to the SPU
and none failed, and nothing looked wrong -- no wrong textures noticed, no
flicker. The texture-setup differences above remain unexplained; if a
material ever looks wrong, compare with HDFURY_RCS_NATIVE=0 first, then the
fragment program contents and texture choices (R+0xD0/0xD4, the material
table).

## LibMP3: the music, decoded natively (game/mp3_native.cpp)

The game streams its music through SCEA's LibMP3 1.32 (`ps3/libmp3`), whose
decoding runs as two Wws jobs on the "LibMP3 JobList" workload (wid 4): a
"LibMP3 stereo job" (module 6659eade9f24, 55 KB, at 0x6E8E00) and a "LibMP3
surround job" (1e5c03960336, 105 KB, at 0x6CE700), one of each per MP3 frame
(~14% of a core in a race, 2026-12-10).

How it was found: a write watchpoint on the queue's command slot
(0x138B080 + 0x80) caught only the generic Wws queue library; the job trace
(HDFURY_JM_TRACE) showed one reused 0x100-byte descriptor at 0x138B480 for
both modules; a write watchpoint on that, with the host stack symbolized,
gave the chain game 0x0030D93C -> 0x005C13C8 -> 0x005C32A0 -> 0x005C2768 ->
the Wws descriptor writer 0x00478CA8.

The interface (owned by the port):
- 0x005C1500 feed(stream, data, size <= 8192): MP3 bytes, 8 KB chunks of a
  plain MP3 stream; the 132-byte stream record gets +0x8 = size, +0xC = 0.
  A new track: the record's frame count (+0x10) is back to 0 when its first
  chunk is fed.
- 0x005C13C8 decode_frame(stream, pcm, &count, &pos): one frame: 1152
  samples x 6 channels, big-endian float (count 6912); returns 1 when the
  chunk is used up. The music is 192 kbps, 48 kHz, joint-stereo MPEG-1
  Layer III; the surround job rebuilds 5.1 from MP3 Surround side data
  (0/1 front L/R, 2 centre, 3 LFE, 4/5 surrounds).

Native (default; HDFURY_MP3=0 for the jobs, =shadow to compare): minimp3
decodes the fed bytes; left/right go to channels 0/1, the rest silent; gain
1.96. Shadow mode over menu and race music: correlation 0.97-0.999 with the
jobs' channels 0/1 once aligned (the jobs' output is 576 samples later); the
MP3's stereo layer is 0.50-0.52 of the standard downmix of the jobs' 5.1,
hence the gain. The LibMP3 workload no longer runs.

Seen on the way (both decoders): the game decodes ~41.7 frames a second in
the menus (real time) but ~15-20 a second in a race (HDFURY_MP3_STATS=1): the
mixer short of CPU, see Races below.

**Stereo and surround files (2026-12-28).** The game has two MP3s of every
tune, `*_stereo` and `*_surround`, and plays the one for the audio output it is
told of. It was told of 5.1, so it played the surround ones, and the native
decoder their stereo layer with a gain by ear. That is another mix: the HD
menu's does not line up with the stereo file (best correlation 0.35, within
0.2 s) and is 8 dB quieter before the gain (issue #76, "HD menu music is the
wrong mix"). The game is now told of stereo only (patch 0076, `cellAudioOut_host_stereo_only`; `HDFURY_SURROUND=1`
for before). A stereo stream has 2 channels a frame (count 2304) and needs no
gain: `HDFURY_MP3=shadow` against the game's own jobs, level 1.000,
correlation 1.0000. The menus' mix (`AUDIO_WAV`) against the files: the Fury
menu 1.00, the HD menu 0.94 to 1.00.

**Races** play the tune straight through, in order; the game does not pick
parts of it (its "Music effects" option, on by default, may filter it). What is heard is the
mixer missing deadlines when the CPU is slow: the tune stops for each late
block and goes on from there. On the laptop with its clock at 47%, at about
34 fps: 21 frames a second decoded instead of 41.7. The same race held to
30 fps, with the CPU that frees: 34 to 42. The menu at 30 fps: 41.7, none
late. So it follows the CPU, not the frame rate.

## LightProbes: each ship's reflection map (native, game/light_probes.cpp)

What it is: every frame each ship gets two environment maps (128x64 and
64x32 A8R8G8B8, two sphere-map hemispheres side by side, the second a
blurrier copy) that its materials sample for reflections. Each is a blend of
four of the track's pre-baked light probes (stored in both sizes), by the
ship's bilinear weights between them. The second module (3e9c2e337ef0,
builder 0x0004E22C) is a different job, not yet looked at.

The PPU side (clean-room notes): guest 0x0004DF2C builds one job per map,
called twice per ship by its caller with r3 = a 16-byte block (u16 width,
u16 height, u32 output address, four u16 weights in 8.8 fixed point, from
float bilinear factors) and r4..r7 = the four probe images (the same size).
The job: per pixel, R, G, B (bytes 1..3) = min(255, sum(w_i * probe_i) >> 8),
alpha = 255. Inputs are DMA'd in 16 KB pieces, the output written in one or
two PUTs.

Native: the port owns 0x0004DF2C (HDFURY_PPU_OWNED) and does the blend at
the call, on the calling PPU thread: 23.7 us a map (laptop, scalar), against
the job's ~300 us of SPU time. The game waits for the job's completion, so
it still gets one, of 4 pixels (the first four, which it writes with the
same values): skipping it hung the race at its first frame. Check mode
(HDFURY_LIGHT_PROBES=check) compares the job's output with the blend, from
either of the ship's last two calls (the job runs later): 99% equal; the rest
differ by 1-2 in a byte, the job lagging more than two calls behind on the
small maps. HDFURY_LIGHT_PROBES=0: the game's job.


On the GPU (default with HDFURY_NATIVE=world; HDFURY_PROBES_GPU=0 keeps the
CPU blend): the builder files the latest request per map instead of
blending; the native renderer keeps the probes in a 2D array texture per
map size (a layer each, uploaded when first used and again when the game
rewrites it: the write watch) and each map as a small render target, which
world draws sample in place of the guest texture. Pending maps are blended
(a fullscreen pass each: four layers, the weights as push constants) the
first time a frame's draw samples one: one break in the frame's passes.
Nothing goes through guest memory: the per-frame texture refreshes (~700 a
second) are gone. The game keeps 32 probes of each size and rewrites them as
the ships move (~4 a frame here): they are streamed, not static data. A
trap on the way: the HLSL compiler puts texture registers at binding 16
(the engine's units); a set layout at binding 0 made the driver hang in
vkCreateGraphicsPipelines rather than fail.

Blending where the first draw sampled a map ended the scene's render pass
mid-frame; on the Odin (a tiler: the whole target stored and loaded again)
that cost ~0.9 ms of RSX work a frame. Blended at the frame's first world
draw instead (a pass begins there anyway; 94% of batches), it costs nothing
measurable. Odin A-B-B-A (native / the SPU job / the job / native, same
clocks, the last 30 s of a race): process CPU 2.39 / 2.81 / 2.80 / 2.58
cores busy, about 0.3 cores (11%) less; RSX work p50 5.13 / 5.29 / 5.13 /
5.24 ms, the same; 59.5 fps (vsync) throughout, no GPU errors.

No job at all (the job queue, clean-room notes). The queue's command line
(128 bytes, e.g. 0x00794C80) takes 16 commands of 8 bytes: run a job
(0x00600001 / 0x00800001 + the descriptor's address; the submit 0x0047A1A4
via 0x00479F18) or sync (0x00000002 + a sync object; via 0x00479FC4). The
game's barrier (0x00479C50, every queue's; r3 the queue object) waits until
the job manager's workers have consumed the queue up to its latest sync: a
row of u16 read positions, one per worker, against the queue's write
position. A submit also wakes the workers (0x004794C0: cellSpursReadyCount
Store with the queue's SPURS and workload id, +4 and +8 of the queue
object); a sync does not. With no job submitted, nothing woke the workers,
they never reached the sync, and the barrier spun for ever (the hang; found
by sampling the stuck run, PS3_SAMPLE). So the port now owns the barrier as
well: for the LightProbes queue (the builder's: a global at TOC-0x6CF4, +
0x10), when maps were filed since its last barrier and no job went in, it
makes the game's own wake-up call first; the workers wake, pass the sync,
and the barrier returns. Race: 9,041 maps, 0 jobs, 565 wake-ups (one a
batch), pictures right. HDFURY_LIGHT_PROBES_KICK=0: one token job a batch
instead; HDFURY_LIGHT_PROBES=nojob (diagnostics): the hang.

The same applies to any queue whose jobs the port does itself (see "what
is left" above; Edge needs none of it: its jobs are already not submitted).

Next for reflections: the
probe streaming (likely the second module) natively too; better looks, e.g.
the probes as prefiltered cube maps rather than a 64x32 blur.

## Headroom: what bounds an uncapped frame (Odin, 2026-12-12)

Uncapped (HDFURY_VBLANK_HZ=240, PS3RECOMP_GCM_FLIP_PACING=beat,
GCM_FLIP_VSYNC_STALL=0; headless, same clocks): 95-106 fps. The game's main
thread is the limit (it never waits on the RSX: "game waiting" 0.02-0.08
ms); the RSX thread works 4.5-5.6 ms a frame. Profile of the main thread
(HDFURY_LSAMPLE): ~40% inclusive in the Wws job-queue barrier
(0x0047A090 -> 0x00479C50), spinning until SPU jobs finish. By workload
(HDFURY_BARRIER_STATS, ms of waiting per second over all threads, three
10 s windows): RayMesh 97-455, SweepVolume ~62, MaintParticles 0-189,
everything else < 0.1. So the gameplay jobs the main thread waits on
(RayMesh above all) are on the critical path: each ms a frame they cost is
~10 fps at this rate. The rest of the main thread is the lifted game code
itself, with the runtime's memory-access helpers (vm_*_mm) prominent.

The laptop, uncapped the same way (headless, CPU clock 181-190%): 106-111
fps, also bound by the main thread, but waiting on jobs is only ~7-15% of
it there (SweepVolume 50-63 ms/s, MaintParticles 0-97, RayMesh 2-29): with
more and faster cores for the SPU workers, the jobs finish sooner. So native
gameplay jobs pay off most on the Odin and weaker devices; past ~110-120 fps
on either, the limit is the recompiled game code itself.

## RayMesh: what goes in and out (2026-12-19, in progress)

Laptop, a Talon's Junction race. `HDFURY_SUBMIT_STATS=<s>` and
`HDFURY_SUBMIT_DUMP=<wid>` (game/job_submit.cpp, which owns the job queue's
submit, guest 0x0047A1A4) gave the following.

**The submit** (clean-room notes): r3 a handle it fills in (the queue position
at +0, the queue at +4), r4 the queue object (workload id at +8, as the
barrier reads it), r5 the job's descriptor, r6 the worker count it passes to
the wake-up (0x004794C0). It hands the descriptor to 0x00479F18 with the
queue's command area (+0x20).

**Who submits.** Every RayMesh job comes from one builder, 0x001EEA74 (it
returns to 0x001EEF5C). That builder is called from seven sites in 0x00216EBC
(0x0021710C, 0x002171EC, 0x002172CC, 0x002173AC, 0x00217444, 0x0021748C,
0x002174C4), and 0x00216EBC is called from 0x0024EE50. Each site runs ~467
times a second, 3,270 jobs/s in all: at 60 fps, about 8 a frame per site. That
looks like seven rays per craft per frame, for eight craft (to confirm). The
other queues' builders, for later: SweepVolume (wid 5) 0x002060B4 from
0x001A6234; MaintParticles (wid 7) 0x0037A414 and 0x0035ED5C; LightProbes
(wid 9) 0x0004E404; SingleSpu (wid 1) 0x00081C1C.

**The descriptor** (224 bytes; descriptors are 0xE0 apart). It is a list of
16-byte entries: an LS address, a word (its high byte varies: 0x10, 0x18,
0x19, 0x29, 0x2B ...), a size in its high half (in 4-byte words) with a low
half that varies, and a main-memory address. Then a parameter block at LS
0x600 (0x00000FFF, 0x00000A00, 0, 0x00000212, ...).

| LS | Words (bytes) | Address | Per job | Probably |
|---|---|---|---|---|
| 0x200 | 0x7B0 (7,872) | 0x006B1100 | same | the job's code (module 6a9bbdb29c7f, 7.9 KB) |
| 0x220 | 0x1C (112) | 0x11C07000 + 0x70 a job | **differs** | the query |
| 0x240 | 0x1000 (16 K) | 0x1203F600 | same | starts with a table of 28 pointers (0x138xxxxx, 0x142xxxxx): the mesh's pieces? |
| 0x260, 0x2A0-0x2E0 | 0 | 0 | | unused (or LS scratch) |
| 0x280 | 0x2C (176) | 0x1202DA80 + 0xB0 a job | **differs** | the 176-byte result |
| 0x300 | 0x800 (8 K) | 0x11C2F980 | same | |
| 0x320, 0x340, 0x360 | 0x434 (4,304) each | 0x11C31C00, 0x11C3EF80, 0x11C4C300 | same | |

**A segment against the collision mesh, nearest hit.** A query and its
result, dumped together once the queue's barrier passed (HDFURY_SUBMIT_DUMP
also pairs them: job_submit.cpp notes them at the submit, the barrier in
light_probes.cpp prints them). Big-endian, floats unless said:

| Query offset | What | Example |
|---|---|---|
| +0 | segment start (x, y, z, 1) | (-432.88, -24.17, 135.52, 1) |
| +16 | segment end (x, y, z, 1) | (-433.70, -28.21, 135.54, 1): ~4.1 long, mostly down |
| +32 | 0x01CC0000, 10 (u32s) | the same for every site |
| +40 | three (address, 0x80) pairs | 0x11C59400, 0x11C59600, 0x11C59800 |
| +64 | four (address, size) pairs: the descriptor's 0x300-0x360 blocks | 0x11C2F980 / 0x1000, 0x11C31C00 / 0x434, ... |
| +96 | a per-site word, then an address | 0x00800000, 0x00800E70 ...; 0x11C3199C |

| Result offset | What | Example |
|---|---|---|
| +4 | 0x01NN0000: NN counts 1, 2 ... by site | 0x01010000 |
| +8 | 0x01000000 | |
| +16, +32 | the segment, copied | |
| +48 | distance from the start to the hit | 3.020 (start to hit point: 3.02) |
| +64 | the hit point | (-433.48, -27.13, 135.53) |
| +80 | the surface normal (unit), then a tiny w | (0.195, 0.981, -0.0008) |
| +112 | u32: the triangle or surface (to find out) | 0xAD |
| +120 | u32: 1 (hit?) | |

So each craft casts seven short rays down at the track every frame: hover
or ground following. Still to learn: the mesh's format (the 16 KB block's
28-pointer table, the 8 KB and 4.3 KB blocks), which pieces the job fetches
itself (it issues its own DMA in seven places; HDFURY_JM_TRACE shows them),
the hit rules (nearest, back faces, ties), the result's other fields, and
what the game reads back.

**What a job fetches** (HDFURY_JM_TRACE, 1 s of a race: GETs between the
module's code GET, 0x006B1100 into LS 0x4000, and its 176-byte result PUT).
First the descriptor's blocks: the query (112 B into LS 0x6000), the 16 KB
table (0x6400), its own result slot (176 B into 0xAC00, read before it is
written), the 8 KB block (0xC000) and the three 4.3 KB blocks (0xE000,
0xF400, 0x10800). Then a walk of ~15 nodes, each one:

- 208 bytes at 0x13Fxxxxx into LS 0xB000 (the node),
- three 256-byte pieces at 0x11Exxxxx, 0x680 apart, into 0xE000, 0xF400 and
  0x10800 (the slots the 4.3 KB blocks were loaded into),
- 896-1,152 bytes at 0x172xxxxx into 0xA400 (likely the triangles).

Consecutive rays start at the same node (0x13F14100) and then part, so it
walks a spatial structure from one root. ~30 KB of node fetches and ~37 KB
of fixed blocks a ray; the first job took 182 us. All of it is already in
guest memory, so a native cast reads it in place. First look at the data (HDFURY_SUBMIT_MEMDUMP, at a
later moment than the trace, so not the same job's bytes): the 0x172xxxxx
pieces are triangles -- u16 vertex indices, a few small counts (3, 1; 0x0C,
0x2E), then xyz float vertices (y -48 to -50: track surface). The 256-byte
pieces hold 32-bit records like 0x800AFE2F / 0x4010FE34 (a flag 0x80 or
0x40, an index, 0xFE, an index). The node read as zeros there: the mesh is
streamed, so a node's buffer holds other data at other times. The bytes
have to be taken from the job's own GETs (jm_trace's observer sees the
payload).

**The job's own bytes** (HDFURY_JM_TRACE_BYTES=006B1100,<jobs>: jm_trace.cpp
keeps every GET and PUT of the first <jobs> RayMesh jobs in <file>.bin;
analysed offline, never committed). A node, 208 bytes:

| Offset | Contents |
|---|---|
| +0x00 | a count (5), then (1, address) x 3 |
| +0x20 | a flag word, then (address, 0x40) x 3: the three 256-byte pieces fetched next |
| +0x40 | a unit vector, w 1 |
| +0x50 | two floats, then bytes that are not floats |
| +0x60 | another unit vector (often a 0.7071 component), then bytes |
| +0x70 | two floats, then bytes |
| +0x80, +0x90 | the node's axis-aligned box, min and max (x, y, z, 1) |
| +0xA0 | (address, count) x 3 into the triangle piece, e.g. (..E78C, 117), (..E968, 39), (..EA0C, 32) |
| +0xB8 | small integers (0xFA8A, 0x1D19, 0x748), then bytes |

The triangle pieces start with u16 index runs (20, 22, 21, 21, 22, 23 ...:
strip-like), the 256-byte pieces with 32-bit records (0x80 or 0x40, an
index, a 16-bit value). A job visits ~15 nodes (track sections) and their
boxes contain the ray. The first captured job's answer, to check a native
cast against: distance 2.825, normal (-0.060, 0.990, 0.124), id 0x83, flag
1. Native: see below.

**Native (game/raymesh.cpp, the default; HDFURY_RAYMESH=0 for the job,
=check to compare).** What the job does, worked out from 600 captured jobs
and its code (clean-room):

- A node's three runs: vertex floats (count = 3 x vertices), a float per
  vertex, u16 index triples (count = triangles).
- The answer is the nearest crossing of the segment (t in [0, 1]) with any
  triangle of the nodes whose boxes it crosses (the job uses a slab test
  with a 1e-4 epsilon and a coarser node choice, never a narrower one):
  514 of 514 hits in the capture, distance to 1e-6, point 8e-5, normal
  1e-7; every miss.
- A hit writes +8 0x01000000, the segment at +16, the distance (t x length)
  at +48, the point at +64, the unit normal (e1 x e2) at +80 with a
  near-zero w, the node's table index at +112 (0x83 = 131: the hit node's
  slot), at +116 the mean of the floats at (per-vertex run + 12 x vertex
  index) -- a stride of 12 over a 4-byte array, so indices past a third
  read other data, flushed to zero: 0, 1/3, 2/3 or 1 x 0x3EAAAAAA (514 of
  514) -- and 1 at +120.
- A miss leaves 100000 at +48 and zeros (the slot's +4, craft and ray, kept).

The port does a RayMesh submit itself (job_submit.cpp hands it to
raymesh.cpp) and submits no job: the casts run on two host threads
(HDFURY_RAYMESH_THREADS), the node list and boxes read once a frame, and
the queue's barrier waits for them, then wakes the workers so they pass its
sync (light_probes.cpp, as for LightProbes). Check mode, a race: 168,000
casts, all equal but one case -- 6 frames of one ray whose hit at t ~0.9955
the job records (point, normal, id, flag 1) but leaves +8 at 0 and the
distance at 100000; native says a plain miss. Laptop, uncapped: RayMesh's
SPU work goes from 50-67% of a core to 0.2% (the queue's sync wake-ups);
the casts take ~24 us each, ~0.12 cores; the race plays as before. The
lifted module is game/jobmods/jobmod_6a9bbdb29c7f_e0030 in the build tree.

Odin (2026-12-20, Linux, plugged in), A-B-B-A in one sitting, uncapped as
in "Headroom" below (HDFURY_VBLANK_HZ=240, PS3RECOMP_GCM_FLIP_PACING=beat,
GCM_FLIP_VSYNC_STALL=0, headless), 40 s of race each; clocks 2,227 / 2,246
MHz in every run:

| Run | RayMesh | Presents/s | Barrier wait on RayMesh, ms/s | Cores busy |
|---|---|---|---|---|
| A | native | 133.2 | 50, 20, 22 | 3.37 |
| B | job | 99.5 | 125, 375, 340 | 3.37 |
| B | job | 99.8 | 90, 354, 478 | 3.35 |
| A | native | 128.0 | 40, 35, 28 | 3.35 |

About +30% uncapped, the same CPU doing more frames.

Legion Tab Gen 3 (Snapdragon 8 Gen 3, Android, plugged in), the same
settings, A-B-B-A after a warm-up race (a fresh install builds the race's
shaders on its loading screen first), 30 s of race each. Here presents
are capped by the display, and the race does not hold 60 either way:

| Run | RayMesh | Presents/s | Barrier wait on RayMesh, ms/s |
|---|---|---|---|
| A | native | 55.2 | 35, 36, 41 |
| B | job | 44.9 | 295, 63, 110 |
| B | job | 47.3 | 197, 208, 66 |
| A | native | 56.4 | 39, 38, 41 |

About +21%. SweepVolume (90-130 ms/s) is now its largest wait. Casts there: 8.8 us
each. The barrier's other waits are now SweepVolume (60-100 ms/s) and
MaintParticles (0-194).

## MaintParticles' missing module (2026-12-30)

The job at 0x6B3000 (5.9 KB, "not lifted" in the tables above) ran in the SPU
interpreter: ~15% of the SPU workers' CPU time in a race on the Legion Tab.
Its header gives load base 0 where the others give 0x4000, and lift_jobmods
took only 0x4000; the job manager loads it at 0x4000 all the same. Patch 0078
lifts it (jobmod_8ed13858103c, 257 functions, nothing unsupported). The
game's main thread waits for this queue twice a frame; in frames of 25 ms or
more that wait went from 4-6 ms to 1-2 ms. Average fps did not change
measurably: those frames were mostly the quake's depth (docs/PLAN.md).

SweepVolume, the largest of these waits on average (~75 ms/s), costs the same
1.3-1.5 ms in slow frames as in fast ones, so it is headroom, not the dips.
`HDFURY_TIMELINE` now records each barrier (B/b, with the workload id), and
works on Android.

## SweepVolume and MaintParticles on more than one worker (2026-12-31)

`HDFURY_JM_TRACE` beside `HDFURY_TIMELINE` (one clock now, off Windows) shows
what a barrier waits for. Both queues' jobs ran strictly one after another:
none of 19,468 particle jobs overlapped another of its module. Their submits
ask for one worker (r6 = 1), though both queues may have six. SweepVolume is
eight jobs a batch, one a craft; MaintParticles up to 30, and a wait over 2 ms
was 3.7 ms of one worker's jobs in a row out of 4.7.

The jobs of a batch are independent: in 1,493 particle batches and 825 of
SweepVolume no job read or wrote what another of its batch wrote (by their
DMA; the trace does not see atomics). job_submit.cpp asks for four workers
for both (`HDFURY_JOB_WORKERS`, 1: as the game has it).

Legion Tab, 1440p, Anulpha Pass, six races each, two of
them with every pickup a Quake:

| Workers | SweepVolume wait, ms/frame | MaintParticles | fps | Frames over 25 ms a minute |
|---|---|---|---|---|
| 1 | 1.52-1.91 | 0.91 | 59.4 | 81 |
| 4 | 1.10-1.32 | 0.53 | 59.9 | 63 |

The main thread spins in the barrier, so its shorter waits are also some 45 ms
less of its CPU time a second. The frame rate is mostly the drawing thread's,
and did not move by more than races differ.

### The slow seconds after an explosion

Some races had 1-2 s at 30-40 fps, more of them with four workers. Filmed and
profiled (screenrecord beside simpleperf, its --trace-offcpu for the sleeps),
they are weapon effects: a hit or a blast close by, and the main thread, not
the renderer, is late. Per frame in one of them, against the rest of its race:
running 17.4 ms against 13.2 (the game's own particle code, 2-3 ms of it), and
asleep 4.2 ms against 0.8 on one lock of ours, 30 times a frame.

Each submit stores the queue's ready count (cellSpursReadyCountStore). That
took the scheduler's lock and woke every worker, and they all wanted the same
lock as the next submit came. Now (patch 0085) the store is atomic on its
line, with no lock, and wakes the coordinator only if the count changed; and a
dispatch wakes the one worker it is for (PS3RECOMP_SPURS_WORKER_WAKE=1). The
store itself must stay even when the count is there already: a job manager
that runs dry clears it with a store-conditional, and the write is what makes
that fail and look again.

Legion Tab, 1440p, Anulpha Pass, 62 s of race, three races each, old and new
in turn, all with four workers:

| | fps | p99 frame, ms | Frames over 25 ms | Worst 2 s, fps |
|---|---|---|---|---|
| Every pickup a Quake, old | 56.9 | 28.3 | 90 | 47, 30, 31 |
| new | 61.9 | 23.5 | 15 | 48, 39, 48 |
| Ordinary, old | 59.4 | 27.0 | 80 | 42, 38, 46 |
| new | 63.6 | 23.7 | 15 | 49, 50, 48 |

(Measured with --trace-offcpu running the old way looks worse than it is, 45-50
fps: the trace costs something at every sleep.) What is left of those seconds
is the game's particle code on its main thread (0x0036807C and 0x0037A7D4,
0x0035D07C, 0x00387B5C below it).
