// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * settings.h -- the player's settings (docs/MENUS.md, "Settings"), kept in
 * settings.ini in the per-user config directory: %APPDATA%\hdfury-recomp on
 * Windows, $XDG_CONFIG_HOME/hdfury-recomp (~/.config/hdfury-recomp)
 * elsewhere. Saved as they change; a file that cannot be read is set aside
 * (settings.ini.bad) and the defaults are used.
 *
 * Every setting here does something. Those read at start (resolution, aspect,
 * edge smoothing, skip intro, start in) reach the game through the environment
 * (apply_at_start); the rest take effect at once (the caller polls
 * generation()).
 */
#pragma once
#include <cstdint>
#include <string>

namespace hdfury::ui {

struct Settings {
    /* The lines the race is drawn at (next start): 0 1080, 1 720, 2 1440,
     * 3 2160, 4 the display's. Stored in that order (0 and 1 were the first
     * two choices); the menu shows them 720 first. */
    int resolution = 0;
    int aspect = 0;            /* 0 16:9, 1 16:10, 2 21:9, 3 the display's (next start) */
    /* Display mode (desktop). Android is always fullscreen: SDL hides the
     * status and navigation bars (immersive mode) only for a fullscreen
     * window, and the setting has no row there. */
#ifdef __ANDROID__
    bool fullscreen = true;
#else
    bool fullscreen = false;
#endif
    bool edge_smoothing = true;   /* next start */
    bool vibration = true;
    bool show_fps = false;     /* frame rate in a corner over the game */
    int frame_limit = 0;       /* 0: 60 fps, as on the PS3; 1: the display's refresh rate (next start) */
    int prompts = 0;           /* 0 automatic, 1 Xbox, 2 PlayStation, 3 Nintendo */
    bool swap_confirm = false; /* the menus: east confirms, south goes back */
    int volume = 100;          /* 0-100 */
    bool skip_intro = true;    /* next start */
    int start_in = 0;          /* 0 launcher, 1 game (next start) */
    /* Preparing shaders (game/shader_job.h): 0 as needed (what every race
     * uses, in the menus; a race's track and ships as it loads), 1
     * everything (then the rest too, in the menus). Never during a race. */
#ifdef __ANDROID__
    int shaders = 0;
#else
    int shaders = 1;
#endif
    /* The save folder chosen in Settings (empty: the default; next start).
     * On Android a content:// folder the saves are mirrored to. */
    std::string save_dir;
    /* The folder the saves were in last time: when it is not the one in use
     * at a start, its saves are copied across (game/data_paths.h). */
    std::string save_dir_used;
    /* Told when the player chooses a save folder (Settings, Saves), on the
     * menus' thread: the Android save mirror switches to it at once. */
    static inline void (*save_dir_chosen)(const std::string& dir) = nullptr;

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
