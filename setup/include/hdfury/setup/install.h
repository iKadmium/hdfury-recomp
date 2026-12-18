// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The whole setup: the user's disc image and the game's updates to a data
 * root, the layout the game looks for (README, "Running"):
 *   <root>/extracted/disc/   PS3_DISC.SFB and PS3_GAME/ from the disc
 *   <root>/hdd0/game/BCES00664/   the updates, installed in order
 *   <root>/elf/EBOOT.elf     the decrypted 02.51 executable
 */
#pragma once
#include <filesystem>
#include <string>
#include <vector>

#include "hdfury/setup/source.h"

namespace hdfury::setup {

/* What this port is built for. */
inline constexpr const char* kTitleId = "BCES00664";            /* WipEout HD Fury, Europe */
inline constexpr const char* kUpdateChain[] = { "02.10", "02.30", "02.50", "02.51" };
/* SHA-256 of the 02.51 EBOOT decrypted (elf/EBOOT.elf): what the port was lifted from */
inline constexpr const char* kEbootSha256 = "f2de635a6654926cf782a688478114347628d2642165c4ea1f72fa2a125eabe2";

struct InstallOptions {
    std::filesystem::path iso;                   /* the decrypted disc image */
    std::vector<std::filesystem::path> updates;  /* the four update packages, any order */
    std::filesystem::path data_root;             /* where to put it all */
};

struct InstallReport {
    std::string disc_title, disc_version, installed_version;
    uint64_t disc_files = 0, disc_bytes = 0, update_files = 0;
    bool eboot_written = false;
};

/* Throws Error with a message meant for the user. The executable is written
 * last, and whole or not at all, so an install that stops early never
 * leaves a data root the game takes for complete. */
InstallReport install(const InstallOptions& opt, Progress& progress);

/* A quick look at a disc image before anything is copied (first run: the
 * image is checked as soon as it is chosen). Never throws. */
enum class DiscProblem { None, Unreadable, NotPs3Disc, WrongGame, Encrypted };
struct DiscCheck {
    DiscProblem problem = DiscProblem::Unreadable;
    std::string title_id, title, version;   /* what the disc says it is, when it says */
    uint64_t bytes = 0;                      /* what install() copies from it */
    std::string detail;                      /* the underlying error, for the log */
};
DiscCheck check_disc(const std::filesystem::path& iso);

/* This game's update packages in dir (other files and other games' packages
 * are left out), one per version, and the versions of the chain still
 * missing. Never throws: a folder that cannot be read has none. */
struct UpdateScan {
    std::vector<std::filesystem::path> packages;
    std::vector<std::string> missing;
};
UpdateScan scan_updates(const std::filesystem::path& dir);

/* Removes what install() writes under data_root (the disc copy, the
 * installed updates, the executable), so a stopped install leaves nothing
 * behind. Downloaded packages, saves and the game's own HDD install
 * (hdd0/game/BCES00664DATA) are kept. Never throws. */
void remove_install(const std::filesystem::path& data_root);

/* The game's executable alone, as the build needs it: USRDIR/EBOOT.BIN out
 * of the 02.51 update package, decrypted and checked against kEbootSha256,
 * written to out_elf. No disc needed (the build reads only the executable;
 * the package is the one Sony's update server gives anyone). Throws Error. */
void extract_eboot(const std::filesystem::path& pkg_0251, const std::filesystem::path& out_elf);

}  // namespace hdfury::setup
