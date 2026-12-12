// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * data_paths.h -- where the game's files are.
 *
 * A data root holds what the user supplies, prepared (tools/prepare-game.sh,
 * later the setup tool):
 *   <root>/elf/EBOOT.elf           the decrypted 02.51 executable
 *   <root>/extracted/disc/         the disc's contents (PS3_GAME/...)
 *   <root>/hdd0/                   /dev_hdd0: the 02.51 patch (game/BCES00664), saves
 * The repository's data/ and the ARM64 devices' ~/hdfury/data are data roots.
 */
#pragma once
#include <string>
#include <vector>

struct GameData {
    std::string root, elf, disc, hdd0;
};

/* The data root to use when the command line names none, searched in order:
 *   $HDFURY_DATA;
 *   data/ next to the executable (a portable install), or next to the
 *   AppImage file when running from one ($APPIMAGE: the executable's own
 *   directory is a read-only mount);
 *   the platform's per-user data directory: %LOCALAPPDATA%\hdfury-recomp on
 *   Windows, $XDG_DATA_HOME/hdfury-recomp (~/.local/share/hdfury-recomp)
 *   elsewhere.
 * true and *out filled when one is complete; otherwise false, with a report
 * of every place looked at and what each lacked in *report. */
bool hdfury_find_game_data(GameData* out, std::string* report);

/* The same check for one directory the user named. */
bool hdfury_game_data_at(const std::string& root, GameData* out, std::string* missing);
