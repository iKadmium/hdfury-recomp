// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * game_menu.h -- the menu over the running game (docs/MENUS.md, "Pause
 * overlay"). It draws inside the runtime's present (rsx_vk_overlay.h), on
 * top of the game's last frame. The main thread feeds it the window's input
 * events and reads back what the player chose; pausing the game itself is
 * the caller's (main.cpp).
 */
#pragma once
#include <string>

union SDL_Event;

namespace hdfury::ui {

class GameMenu {
public:
    static GameMenu& get();

    void install();         /* hooks the runtime's present; once */
    void open();
    void close();
    bool is_open() const;

    /* Main thread: an input event while the menu is open. */
    void input(const SDL_Event& e);

    /* Main thread: "resume", "quit" or "" (nothing chosen yet). */
    std::string take_choice();

    /* Shown on Settings, Saves. */
    void set_save_dir(const std::string& dir);

    /* Any thread: shaders being built, done of total, shown over the game
     * ("Building shaders", screens/shaders.rml); quiet: a smaller card, for
     * work the player is not waiting on; total 0 takes it away. */
    void set_progress(unsigned done, unsigned total, bool quiet = false);

    /* Developer aid: the next frame with the menu on it, saved as a PPM. */
    void save_next_frame(const std::string& path);
};

}  // namespace hdfury::ui
