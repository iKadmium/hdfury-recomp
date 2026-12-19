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
#include <functional>
#include <memory>
#include <string>

struct SDL_Window;

namespace hdfury::ui {

struct FocusList;      /* rml_host.h */
enum class Action;     /* rml_host.h */

struct LauncherInfo {
    std::string game_line;   /* e.g. "Europe · 02.51" */
    std::string version;     /* e.g. "hdfury-recomp 0.1" */
    std::string save_dir;    /* shown in Settings, Saves */
};

enum class LauncherChoice { Play, Quit };

struct FirstRunInfo {
    std::string data_root;   /* where to install the game data */
    std::string save_dir;    /* shown when it is done */
};

enum class FirstRunChoice { Play, Launcher, Quit };

class Shell {
public:
    Shell();
    ~Shell();

    /* SDL (video, gamepads; audio off Windows) and the window. false with
     * *error when there is no display or no window. The window has the
     * picture's shape (frame_w x frame_h, the render size): that size, made
     * smaller to fit the screen. On the desktop it is not resizable; the
     * Display mode setting (or F11) makes it fullscreen. */
    bool open(const std::string& title, std::string* error, int frame_w = 1280, int frame_h = 720);
    SDL_Window* window() const { return window_; }

    /* Shows the launcher until the player chooses. */
    LauncherChoice run_launcher(const LauncherInfo& info);

    /* First run (docs/MENUS.md): no game data yet. The player's disc image
     * and the game's updates are installed into info.data_root. Play or
     * Launcher once it is there; Quit if the player leaves first, or (with
     * *error) when the menus cannot start. */
    FirstRunChoice run_first_run(const FirstRunInfo& info, std::string* error);

    /* The menus let go of the GPU, so the runtime can use the window. */
    void release_gpu();

private:
    struct Menus;
    bool ensure_menus();   /* the menus' GPU, renderer and RmlUi; false if they cannot start */
    /* The menus' loop: window events to nav_of()'s list and apply(), then
     * frame() (true: done), then a frame drawn. false when the window closes. */
    bool loop(const std::function<FocusList&()>& nav_of, const std::function<void(Action)>& apply,
              const std::function<bool()>& frame);
    SDL_Window* window_ = nullptr;
    std::unique_ptr<Menus> menus_;
};

}  // namespace hdfury::ui
