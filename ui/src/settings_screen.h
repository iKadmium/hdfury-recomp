// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * settings_screen.h -- the Settings screen (docs/MENUS.md, "Settings"),
 * shown from the launcher and from the menu over the game. Tabs (shoulder
 * buttons), rows (up/down; left/right change; confirm cycles or acts), a
 * description of the focused row, and the timed "Keep this display mode?".
 * Changes are saved at once (Settings::changed); the owner applies the live
 * ones (it polls Settings::generation).
 */
#pragma once
#include <RmlUi/Core.h>

#include <functional>
#include <string>
#include <vector>

#include "rml_host.h"

namespace hdfury::ui {

struct SettingsContext {
    bool in_game = false;     /* "applies next start" settings say so */
    bool desktop = true;      /* display mode and the folder rows */
    std::string save_dir;     /* shown on the Saves tab */
};

class SettingsScreen final : public Rml::EventListener {
public:
    bool open(Rml::Context* ctx, const SettingsContext& sc);
    void close();
    bool is_open() const { return doc_ != nullptr; }

    /* One action; true when the player backed out (close() it). */
    bool action(Action a);
    void tick();   /* each frame: the confirm's countdown, a picked row */

    FocusList nav;
    void ProcessEvent(Rml::Event& ev) override;

private:
    struct Row {
        std::string key, label, desc;
        std::vector<std::string> values;   /* a choice; empty for a slider or an action */
        bool slider = false, action = false, info = false, restart = false;
        std::function<int()> get;
        std::function<void(int)> set;
    };
    struct Tab { std::string name; std::vector<Row> rows; };

    void build();
    void show_tab(int t);
    void refresh_row(int i);
    void describe();
    void change(int row, int dir, bool wrap);
    void act(int row);
    void confirm_mode(bool keep);
    std::string save_dir_text() const;

    Rml::Context* ctx_ = nullptr;
    Rml::ElementDocument* doc_ = nullptr;
    SettingsContext sc_;
    std::vector<Tab> tabs_;
    int tab_ = 0;
    bool confirming_ = false;   /* the "Keep this display mode?" modal */
    bool picking_ = false;      /* the folder picker is open (the save folder) */
    bool prev_fullscreen_ = false;
    uint64_t confirm_until_ = 0;
    int confirm_left_ = -1;
    int last_focus_ = -1;
};

}  // namespace hdfury::ui
