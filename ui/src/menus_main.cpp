// SPDX-License-Identifier: GPL-3.0-or-later
/* hdfury-menus: the menus without the game, for working on them.
 *   hdfury-menus                      the launcher (prints the choice)
 *   hdfury-menus --first-run <dir>    first run, installing into <dir>, then
 *                                     the launcher if the player asks for it */
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>

#include <cstdio>
#include <cstring>

#include "hdfury/ui/settings.h"
#include "hdfury/ui/shell.h"

int main(int argc, char** argv)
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
    if (argc == 3 && std::strcmp(argv[1], "--first-run") == 0) {
        const auto r = shell.run_first_run({argv[2], "(no game: no save folder)"}, &err);
        std::printf("first run: %s\n", r == hdfury::ui::FirstRunChoice::Play ? "play" : r == hdfury::ui::FirstRunChoice::Launcher ? "launcher" : "quit");
        if (r != hdfury::ui::FirstRunChoice::Launcher) return err.empty() ? 0 : 1;
    }
    const auto choice = shell.run_launcher({"Europe \xC2\xB7 02.51", "hdfury-recomp 0.1 (menus only)", "(no game: no save folder)"});
    std::printf("choice: %s\n", choice == hdfury::ui::LauncherChoice::Play ? "play" : "quit");
    return 0;
}
