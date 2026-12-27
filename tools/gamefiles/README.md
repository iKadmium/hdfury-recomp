# Game file readers

Small readers for WipEout HD Fury's own files, written from what the game's
code does with them (docs/RENDERER.md, "The game's files"), for working out
what the shader catalogue needs (docs/PLAN.md). They read your installed
data root (data/extracted/disc/PS3_GAME/USRDIR); anything they extract is the
game's and stays on your machine.

| Script | Reads |
|---|---|
| `psarc.py` | the PSARC archives: list, extract |
| `rcsmaterial.py` | materials: techniques, effects, vertex and fragment programs |
| `rcsmodel.py` | models: material instances (render state, textures) |
| `gtf.py` | texture headers: format, dimension, cube |

`builtin_table.py` makes `game/shader_builtin.inc`, the draws of the
executable's own effects, from `HDFURY_LATE_LOG` logs (docs/RENDERER.md, "The
executable's effects").
