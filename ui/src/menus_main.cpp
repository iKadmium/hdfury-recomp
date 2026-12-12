// SPDX-License-Identifier: GPL-3.0-or-later
/* hdfury-menus: the launcher without the game, for working on the menus. */
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>

#include <cstdio>

#include "hdfury/ui/settings.h"
#include "hdfury/ui/shell.h"

int main(int, char**)
{
    std::string note;
    hdfury::ui::Settings::get().load(&note);
    std::fprintf(stderr, "%s\n", note.c_str());
    hdfury::ui::Settings::get().apply_at_start();
    hdfury::ui::Shell shell;
    std::string err;
    if (!shell.open("WipEout HD Fury (recomp) - menus", &err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    const auto choice = shell.run_launcher({"Europe · 02.51", "hdfury-recomp 0.1 (menus only)", "(no game: no save folder)"});
    std::printf("choice: %s\n", choice == hdfury::ui::LauncherChoice::Play ? "play" : "quit");
    return 0;
}
