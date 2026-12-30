// SPDX-License-Identifier: GPL-3.0-or-later
#include "settings_screen.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstdlib>

#include "hdfury/ui/folder_pick.h"
#include "hdfury/ui/settings.h"

namespace hdfury::ui {

namespace {
std::string esc(const std::string& s) { return Rml::StringUtilities::EncodeRml(s); }
}  // namespace

void SettingsScreen::build()
{
    Settings& s = Settings::get();
    tabs_.clear();

    Tab display{"Display", {}};
    /* Shown 720 first; stored 1080, 720, 1440, 2160, display (settings.h).
     * The same swap of the first two both ways. */
    static const int res_order[] = {1, 0, 2, 3, 4};
    display.rows.push_back({"res", "Resolution",
                            "How many lines the race is drawn with; the width follows the aspect ratio. Higher is sharper and asks more "
                            "of the GPU. 720p suits a handheld, 1080p most screens. Display matches your screen.",
                            {"720p", "1080p", "1440p", "2160p", "Display"}, false, false, false, true,
                            [&s] { return res_order[s.resolution >= 0 && s.resolution <= 4 ? s.resolution : 0]; },
                            [&s](int v) { s.resolution = res_order[v]; }});
    display.rows.push_back({"aspect", "Aspect ratio",
                            "The shape of the picture. Wider shows more of the track at the sides; 16:10 a little less. The HUD keeps "
                            "its shape. Display matches your screen.",
                            {"16:9", "16:10", "21:9", "Display"}, false, false, false, true,
                            [&s] { return s.aspect; }, [&s](int v) { s.aspect = v; }});
    if (sc_.desktop)
        display.rows.push_back({"mode", "Display mode",
                                "Fullscreen or a window. If the new mode leaves the screen unusable, it switches back by itself after 10 seconds.",
                                {"Window", "Fullscreen"}, false, false, false, false,
                                [&s] { return s.fullscreen ? 1 : 0; }, [&s](int v) { s.fullscreen = v == 1; }});
    display.rows.push_back({"aa", "Edge smoothing", "Smooths jagged edges on the track and ships. Costs a little GPU time.",
                            {"Off", "On"}, false, false, false, true,
                            [&s] { return s.edge_smoothing ? 1 : 0; }, [&s](int v) { s.edge_smoothing = v == 1; }});
    display.rows.push_back({"limit", "Frame rate limit",
                            "60 is the game as it was made. Display runs it as fast as your screen refreshes (120 or 144 Hz, say), "
                            "with the race still in real time, if the device keeps up. The menus always run at 60.",
                            {"60", "Display"}, false, false, false, true,
                            [&s] { return s.frame_limit; }, [&s](int v) { s.frame_limit = v; }});
    display.rows.push_back({"fps", "Frame rate",
                            "Shows frames per second, and how long a frame takes on average, at the top of the screen over the game.",
                            {"Off", "On"}, false, false, false, false,
                            [&s] { return s.show_fps ? 1 : 0; }, [&s](int v) { s.show_fps = v == 1; }});
    display.rows.push_back({"shaders", "Prepare shaders",
                            "Shaders are built ahead of time so races don't stutter, never while you race. As needed: in the menus, what every "
                            "race uses; a race's track and ships while it loads. Everything: the rest too, a little at a time in the menus, so "
                            "every race after loads quickly. Takes more storage and, on a handheld, battery.",
                            {"As needed", "Everything"}, false, false, false, false,
                            [&s] { return s.shaders; }, [&s](int v) { s.shaders = v; }});
    tabs_.push_back(display);

    Tab controls{"Controls", {}};
    controls.rows.push_back({"vib", "Vibration", "Rumble on impacts and weapon hits, on controllers that have it.",
                             {"Off", "On"}, false, false, false, false,
                             [&s] { return s.vibration ? 1 : 0; }, [&s](int v) { s.vibration = v == 1; }});
    controls.rows.push_back({"prompts", "Button prompts",
                             "The button labels these menus show. Automatic follows the connected controller. The game's own screens always show PlayStation buttons.",
                             {"Automatic", "Xbox", "PlayStation", "Nintendo"}, false, false, false, false,
                             [&s] { return s.prompts; }, [&s](int v) { s.prompts = v; }});
    controls.rows.push_back({"swap", "Swap confirm and back",
                             "Off: the bottom face button confirms and the right one goes back, in these menus. On: the other way round. The game's own screens are not changed.",
                             {"Off", "On"}, false, false, false, false,
                             [&s] { return s.swap_confirm ? 1 : 0; }, [&s](int v) { s.swap_confirm = v == 1; }});
    tabs_.push_back(controls);

    Tab audio{"Audio", {}};
    audio.rows.push_back({"vol", "Volume", "Everything the game plays: music, engines, weapons, the announcer.",
                          {}, true, false, false, false,
                          [&s] { return s.volume; }, [&s](int v) { s.volume = v; }});
    tabs_.push_back(audio);

    Tab saves{"Saves", {}};
#ifdef __ANDROID__
    saves.rows.push_back({"savedir", "Save folder",
                          "A folder in your device's storage that your saves and trophies are copied to as they are made, and read back from when "
                          "a newer copy turns up there, so a sync tool such as Syncthing can keep them. The game keeps its own copies as well. "
                          "Nothing is ever deleted, here or there.",
                          {}, false, true, true, false, nullptr, nullptr});
#else
    saves.rows.push_back({"savedir", "Save folder",
                          "Your saves and trophies, apart from the game data, so a sync tool can be pointed at just this folder. Choose another "
                          "and the saves are copied there the next time the game starts: nothing is moved or deleted, and a save already in "
                          "the new folder is kept as it is. HDFURY_SAVES overrides the choice.",
                          {}, false, true, true, true, nullptr, nullptr});
#endif
    if (sc_.desktop)
        saves.rows.push_back({"opendir", "Open save folder", "Shows the save folder in your file manager.",
                              {}, false, true, false, false, nullptr, nullptr});
    tabs_.push_back(saves);

    Tab general{"General", {}};
    general.rows.push_back({"intro", "Skip intro", "Starts at the title screen, without the logos and the opening movie.",
                            {"Off", "On"}, false, false, false, true,
                            [&s] { return s.skip_intro ? 1 : 0; }, [&s](int v) { s.skip_intro = v == 1; }});
    general.rows.push_back({"start", "Start in",
                            "Game starts WipEout HD Fury straight away; Settings stay a Select press away, in the game.",
                            {"Launcher", "Game"}, false, false, false, true,
                            [&s] { return s.start_in; }, [&s](int v) { s.start_in = v; }});
    tabs_.push_back(general);
}

bool SettingsScreen::open(Rml::Context* ctx, const SettingsContext& sc)
{
    ctx_ = ctx;
    sc_ = sc;
    doc_ = ctx->LoadDocument("screens/settings.rml");
    if (!doc_) return false;
    build();
    std::string tabs;
    for (size_t i = 0; i < tabs_.size(); i++)
        tabs += "<span class=\"tab\" id=\"tab" + std::to_string(i) + "\">" + esc(tabs_[i].name) + "</span>";
    if (Rml::Element* t = doc_->GetElementById("tablist")) t->SetInnerRML(tabs);
    doc_->SetClass("in-game", sc.in_game);
    doc_->AddEventListener(Rml::EventId::Click, this);
    doc_->Show();
    show_tab(0);
    return true;
}

void SettingsScreen::close()
{
    if (!doc_) return;
    if (confirming_) confirm_mode(false);   /* backing out of a display change reverts it */
    nav.detach();
    doc_->RemoveEventListener(Rml::EventId::Click, this);
    doc_->Close();
    doc_ = nullptr;
}

void SettingsScreen::show_tab(int t)
{
    tab_ = (t + (int)tabs_.size()) % (int)tabs_.size();
    for (size_t i = 0; i < tabs_.size(); i++)
        if (Rml::Element* e = doc_->GetElementById("tab" + std::to_string(i))) e->SetClass("sel", (int)i == tab_);
    std::string rows;
    const Tab& tab = tabs_[tab_];
    for (size_t i = 0; i < tab.rows.size(); i++)
        rows += "<div class=\"row f\" id=\"row" + std::to_string(i) + "\"><span class=\"lab\">" + esc(tab.rows[i].label) +
                "</span><span class=\"val\" id=\"val" + std::to_string(i) + "\"></span></div>";
    if (Rml::Element* r = doc_->GetElementById("rows")) r->SetInnerRML(rows);
    const Input in = nav.input;
    const PadStyle pad = nav.pad;
    nav.detach();
    nav.input = in;
    nav.pad = pad;
    nav.attach(doc_);
    for (size_t i = 0; i < tab.rows.size(); i++) refresh_row((int)i);
    describe();
}

void SettingsScreen::refresh_row(int i)
{
    const Row& r = tabs_[tab_].rows[i];
    Rml::Element* v = doc_->GetElementById("val" + std::to_string(i));
    if (!v) return;
    std::string html;
    if (r.slider) {
        const int x = r.get();
        html = "<span class=\"arrow\">&#8249;</span><span class=\"bar\"><span class=\"fill\" style=\"width: " + std::to_string(x) +
               "%;\"></span></span><span class=\"num\">" + std::to_string(x) + "</span><span class=\"arrow\">&#8250;</span>";
    } else if (!r.values.empty()) {
        html = "<span class=\"arrow\">&#8249;</span><span class=\"vtext\">" + esc(r.values[r.get()]) +
               "</span><span class=\"arrow\">&#8250;</span>";
    } else if (r.info) {
        html = "<span class=\"info\">" + esc(save_dir_text()) + "</span>";
    } else {
        html = "<span class=\"go\">&#8250;</span>";
    }
    v->SetInnerRML(html);
}

void SettingsScreen::describe()
{
    const Tab& tab = tabs_[tab_];
    if (tab.rows.empty()) return;
    const Row& r = tab.rows[nav.focus];
    if (Rml::Element* e = doc_->GetElementById("desc-title")) e->SetInnerRML(esc(r.label));
    if (Rml::Element* e = doc_->GetElementById("desc-text")) e->SetInnerRML(esc(r.desc));
    std::string tag;
    if (r.restart) tag = sc_.in_game ? "Applies the next time the game starts." : "Applies when the game starts.";
    else if (!r.action && !r.info) tag = "Changes straight away.";
    if (Rml::Element* e = doc_->GetElementById("desc-tag")) e->SetInnerRML(esc(tag));
}

void SettingsScreen::change(int row, int dir, bool wrap)
{
    Row& r = tabs_[tab_].rows[row];
    if (r.slider) {
        const int v = std::max(0, std::min(100, r.get() + dir * 5));
        if (v == r.get()) return;
        r.set(v);
    } else if (!r.values.empty()) {
        const int n = (int)r.values.size();
        int v = r.get() + dir;
        v = wrap ? (v + n) % n : std::max(0, std::min(n - 1, v));
        if (v == r.get()) return;
        if (r.key == "mode") prev_fullscreen_ = Settings::get().fullscreen;
        r.set(v);
        if (r.key == "mode") {   /* the timed confirm (docs/MENUS.md, "Always works") */
            confirming_ = true;
            confirm_until_ = SDL_GetTicks() + 10000;
            confirm_left_ = -1;
            doc_->SetClass("confirming", true);
        }
    } else {
        return;
    }
    Settings::get().changed();
    refresh_row(row);
    if (r.key == "prompts" || r.key == "swap") nav.refresh_hints();
}

/* The save folder row's value: the folder in use, and what changes it. */
std::string SettingsScreen::save_dir_text() const
{
    const std::string& chosen = Settings::get().save_dir;
#ifdef __ANDROID__
    if (chosen.rfind("content://", 0) == 0)
        return android_tree::usable(chosen) ? android_tree::name(chosen) : "Not reachable: choose it again";
    return "Not chosen";
#else
    if (const char* e = std::getenv("HDFURY_SAVES"); e && *e) return sc_.save_dir + " (HDFURY_SAVES)";
    if (!chosen.empty() && chosen != sc_.save_dir) return chosen + " (from the next start)";
    return sc_.save_dir;
#endif
}

void SettingsScreen::act(int row)
{
    const Row& r = tabs_[tab_].rows[row];
    if (r.key == "savedir" && !picking_) {
        picking_ = true;
        pick_folder(nullptr);
        return;
    }
    if (r.key == "opendir" && !sc_.save_dir.empty()) {
        std::string url = "file:///" + sc_.save_dir;
        if (sc_.save_dir[0] == '/') url = "file://" + sc_.save_dir;
        SDL_OpenURL(url.c_str());
    }
}

void SettingsScreen::confirm_mode(bool keep)
{
    confirming_ = false;
    doc_->SetClass("confirming", false);
    if (!keep) {
        Settings::get().fullscreen = prev_fullscreen_;
        Settings::get().changed();
        for (size_t i = 0; i < tabs_[tab_].rows.size(); i++)
            if (tabs_[tab_].rows[i].key == "mode") refresh_row((int)i);
    }
}

bool SettingsScreen::action(Action a)
{
    if (!doc_) return true;
    if (confirming_) {
        if (a == Action::Confirm) confirm_mode(true);
        else if (a == Action::Back) confirm_mode(false);
        return false;
    }
    const int row = nav.focus;
    switch (a) {
    case Action::Up: nav.move(-1); describe(); break;
    case Action::Down: nav.move(1); describe(); break;
    case Action::Left: change(row, -1, false); break;
    case Action::Right: change(row, 1, false); break;
    case Action::Confirm:
        if (tabs_[tab_].rows[row].action) act(row);
        else if (tabs_[tab_].rows[row].slider) change(row, 1, false);
        else change(row, 1, true);
        break;
    case Action::TabPrev: show_tab(tab_ - 1); break;
    case Action::TabNext: show_tab(tab_ + 1); break;
    case Action::Back:
    case Action::Pause: return true;
    default: break;
    }
    return false;
}

void SettingsScreen::tick()
{
    if (!doc_) return;
    if (!nav.picked.empty()) {   /* a row clicked or tapped */
        nav.picked.clear();
        action(Action::Confirm);
    }

    if (nav.focus != last_focus_) { last_focus_ = nav.focus; describe(); }   /* hover moved it */
    if (picking_) {   /* the folder picker's answer (the save folder) */
        std::string path, err;
        if (take_picked_folder(&path, &err)) {
            picking_ = false;
            if (path.empty() && !err.empty()) std::fprintf(stderr, "[settings] folder picker: %s\n", err.c_str());
            if (!path.empty()) {
                Settings::get().save_dir = path;
                Settings::get().changed();
                if (Settings::save_dir_chosen) Settings::save_dir_chosen(path);
                std::fprintf(stderr, "[settings] save folder chosen: %s\n", path.c_str());
            }
            const std::vector<Row>& rows = tabs_[tab_].rows;
            for (size_t i = 0; i < rows.size(); i++)
                if (rows[i].key == "savedir") refresh_row((int)i);
        }
    }
    if (confirming_) {
        const Uint64 now = SDL_GetTicks();
        if (now >= confirm_until_) { confirm_mode(false); return; }
        const int left = (int)((confirm_until_ - now + 999) / 1000);
        if (left != confirm_left_) {
            confirm_left_ = left;
            if (Rml::Element* e = doc_->GetElementById("confirm-left")) e->SetInnerRML(std::to_string(left));
        }
    }
}

void SettingsScreen::ProcessEvent(Rml::Event& ev)
{
    for (Rml::Element* e = ev.GetTargetElement(); e; e = e->GetParentNode()) {
        const std::string id = e->GetId();
        if (id.rfind("tab", 0) == 0 && id.size() > 3 && id != "tablist") { show_tab(std::atoi(id.c_str() + 3)); return; }
        if (id == "confirm-keep") { confirm_mode(true); return; }
        if (id == "confirm-revert") { confirm_mode(false); return; }
    }
}

}  // namespace hdfury::ui
