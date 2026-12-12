// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * settings.h -- the player's settings (docs/MENUS.md, "Settings"), kept in
 * settings.ini in the per-user config directory: %APPDATA%\hdfury-recomp on
 * Windows, $XDG_CONFIG_HOME/hdfury-recomp (~/.config/hdfury-recomp)
 * elsewhere. Saved as they change; a file that cannot be read is set aside
 * (settings.ini.bad) and the defaults are used.
 *
 * Every setting here does something. Those read at start (resolution, edge
 * smoothing, skip intro, start in) reach the game through the environment
 * (apply_at_start); the rest take effect at once (the caller polls
 * generation()).
 */
#pragma once
#include <cstdint>
#include <string>

namespace hdfury::ui {

struct Settings {
    int resolution = 0;        /* 0: 1080p, 1: 720p (next start) */
    bool fullscreen = false;   /* display mode (desktop) */
    bool edge_smoothing = true;   /* next start */
    bool vibration = true;
    int prompts = 0;           /* 0 automatic, 1 Xbox, 2 PlayStation, 3 Nintendo */
    bool swap_confirm = false; /* the menus: east confirms, south goes back */
    int volume = 100;          /* 0-100 */
    bool skip_intro = true;    /* next start */
    int start_in = 0;          /* 0 launcher, 1 game (next start) */

    static Settings& get();
    static std::string path();
    void load(std::string* note);   /* *note: what happened, for the log */
    void save() const;
    void changed();                 /* save, and let the live ones take effect */
    uint64_t generation() const;

    /* Before the game boots: the start-time settings into the environment,
     * where it is not set already (the environment wins: developer runs). */
    void apply_at_start() const;
};

}  // namespace hdfury::ui
