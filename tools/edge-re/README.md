# Edge geometry reverse engineering

Offline analysis of the Edge job module (`jobmod_f976d268e0cf`), working
towards a native replacement. Clean-room: everything here is derived from the
game's own module, observed through hooks in the lifted code
(`game/edge_inventory.cpp`). No Edge source is used. The captures these
scripts read are game data, so they stay under the git-ignored `out/`.

## Captures

- `HDFURY_EDGE_INVENTORY=<file>,<delay s>,<max jobs>`: each job's eight
  parameters (at its main function, LS 0x6500) to `<file>`, and Edge's context
  at its call to culling (0x6830) to `<file>.ctx`.
- `HDFURY_EDGE_LSDUMP=<prefix>,<delay s>,<count>`: for `<count>` jobs, every DMA PUT
  the job makes (`<prefix>_<n>.puts`), the last 64 GETs before it started
  (`<prefix>_<n>.gets`: the job manager fetches its buffers first), through the
  runtime's PUT and GET observers (patch
  0018), and the whole
  local store at four points: `<prefix>_<n>.a.ls` (0x6500), `.b.ls` (0x6650,
  after the job manager hands over its buffers), `.pre.ls` (0x67E8, before the
  decode call) with the registers in `.pre.regs`, and `.ls` (0x6830, at culling).

The delays count from the first Edge job (the intro has some); with
`tools/drive-to-race.sh` about 40-50 s lands in the race.

## Scripts

| Script | Reads | Shows |
|---|---|---|
| `job_params.py <file>` | inventory | the eight job parameters |
| `context_survey.py <file>.ctx` | inventory | Edge's context word by word |
| `job_kinds.py <file>.ctx` | inventory | the distinct job configurations |
| `phases.py <prefix> [n]` | snapshots | what changes between the four points |
| `check_positions.py <prefix>` | snapshots | the decoded-position check below |
| `match_attributes.py <prefix>` | snapshots | which record bytes decode to each attribute table |
| `job_output.py <prefix> [n]` | snapshots + puts | one job's outgoing transfers, labelled |
| `output_shapes.py <prefix>` | snapshots + puts | every job's output and decoded hole commands |
| `vertex_term.py <prefix>` | snapshots + puts | whether the 4-byte per-vertex output copies input bytes |
| `index_source.py <prefix>` | snapshots + puts | where the output index list already sits before decoding |
| `job_inputs.py <prefix>` | snapshots + gets | the main-memory addresses of a job's index list and vertex records |
| `hole_layout.py <prefix>` | snapshots + puts | each job's hole words, term slot and the context fields beside them |
| `term_lit.py <prefix>` | snapshots + puts | lit vertices of each job (term found through the hole) |
| `light_source.py <prefix>` | snapshots + puts + gets2 | the light records and the GET that brought them |
| `light_rules.py <prefix>` | as above | checks the lit rule and colour rule over all lit jobs, fits A |
| `light_misses.py <prefix>` | as above | vertices the lit rule gets wrong |
| `light_model.py <prefix> lo pow [jobs]` | snapshots + regs + .lights | the reconstructed lighting from job-start data vs the captured term |

`capture_lib.py` is the shared loader.

## What's known

See docs/PLAN.md ("Native Edge"). In short, for every race job so far:

- The job's parameter block (`r84` at 0x67E8; LS 0x3F600, also 0xC40):
  +0x00 shared state EA, +0x04 the command-buffer hole's EA, +0x10 position
  scale (3 floats), +0x20 position offset (3 floats), +0x30 a count (1 or 3),
  +0x34 the vertex record stride (14, 18 or 22).
- The input vertex stream (`r82` at 0x67E8): interleaved big-endian records of
  that stride, position as three int16 at offset 0. Decoded position =
  int16 x scale + offset per axis, in single precision: 15,752 of 15,752
  vertices in 24 jobs match Edge's decoded table.
