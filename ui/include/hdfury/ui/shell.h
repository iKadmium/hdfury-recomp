// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shell.h -- the game's window and the menus around the game (docs/MENUS.md).
 *
 * The main thread owns the window and its events (SDL needs that on
 * Windows). The launcher runs there before the game starts; when the player
 * picks Play, the menus let go of the GPU and the window is handed to the
 * runtime, and the main thread goes on pumping the window's events.
 */
#pragma once
#include <memory>
#include <string>

struct SDL_Window;

namespace hdfury::ui {

struct LauncherInfo {
    std::string game_line;   /* e.g. "Europe · 02.51" */
    std::string version;     /* e.g. "hdfury-recomp 0.1" */
    std::string save_dir;    /* shown in Settings, Saves */
};

enum class LauncherChoice { Play, Quit };

class Shell {
public:
    Shell();
    ~Shell();

    /* SDL (video, gamepads; audio off Windows) and the window. false with
     * *error when there is no display or no window. */
    bool open(const std::string& title, std::string* error);
    SDL_Window* window() const { return window_; }

    /* Shows the launcher until the player chooses. */
    LauncherChoice run_launcher(const LauncherInfo& info);

    /* The menus let go of the GPU, so the runtime can use the window. */
    void release_gpu();

private:
    struct Menus;
    SDL_Window* window_ = nullptr;
    std::unique_ptr<Menus> menus_;
};

}  // namespace hdfury::ui
