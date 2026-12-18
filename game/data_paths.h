// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * data_paths.h -- where the game's files are.
 *
 * A data root holds what the user supplies, prepared by the setup tool
 * (hdfury-setup install):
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

/* Where first run installs the game data (hdfury-setup's default too):
 * $HDFURY_DATA when set, else the per-user data directory above. Empty if
 * neither can be found. */
std::string hdfury_install_data_root();

/* The same check for one directory the user named. */
bool hdfury_game_data_at(const std::string& root, GameData* out, std::string* missing);

/* The player's save folder, apart from the game data so it can be synced on
 * its own: $HDFURY_SAVES, else the platform's place -- Windows: the "Saved
 * Games" folder\hdfury-recomp; elsewhere $XDG_DATA_HOME/hdfury-recomp/saves
 * (~/.local/share/hdfury-recomp/saves). Each save is a directory straight in
 * it (BCES00664-AUTO-, ...), trophies in trophies/. Android will offer a
 * folder of the player's choosing (docs/PLAN.md). */
std::string hdfury_save_dir();

/* At boot, before anything touches saves: the runtime's saves
 * ($PS3_SAVEDATA_DIR) and trophies ($PS3_GAMEDATA_ROOT) pointed at the save
 * folder, unless the environment already sets them. If the folder has no
 * saves yet, the saves and trophies a build before this one wrote under
 * ./gamedata (the working directory) are copied in -- copied, not moved.
 * *note says what was done. */
void hdfury_use_save_dir(std::string* note);
