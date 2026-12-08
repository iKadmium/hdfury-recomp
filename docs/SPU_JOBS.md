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

## Race, 2 s, 6 SPU worker threads (2026-12-08)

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

## Next

1. PPU side, per queue: where jobs are built and pushed (Edge: guest
   function 0x003A6880 on PPU threads 5 and 6, a generic push taking the
   module EA in r8; reached through a function pointer from 0x003A4A10), what
   each descriptor holds, and what consumes the results (Edge: the RSX, via
   the command-buffer hole; gameplay jobs: presumably PPU code waiting on a
   counter or flag).
2. Then native implementations, Edge first (submission-side, no SPURS).
