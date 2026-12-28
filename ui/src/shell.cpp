// SPDX-License-Identifier: GPL-3.0-or-later
#include "hdfury/ui/shell.h"

#include <RmlUi/Core.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>

#include "first_run.h"
#include "render_vk.h"
#include "hdfury/ui/settings.h"
#include "rml_host.h"
#include "settings_screen.h"
#include "vk_host.h"

namespace hdfury::ui {

/* ---- the menus while they own the GPU (before the game starts) --------- */

struct Shell::Menus {
    VkHost host;
    VkRenderer renderer;
    Rml::Context* ctx = nullptr;
    FocusList nav;
    bool rml_up = false;

    /* HDFURY_MENUS_SCRIPT (developer aid): one script across every screen
     * loop (first run, then the launcher). */
    std::vector<std::string> script;
    size_t script_at = 0;
    Uint64 script_next = 0;

    /* held direction (D-pad, stick) and its repeat */
    int held = 0;
    Uint64 repeat_at = 0;
    int stick = 0;

    void resize(SDL_Window* w)
    {
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(w, &pw, &ph);
        if (pw <= 0 || ph <= 0) return;
        ctx->SetDimensions({pw, ph});
        /* One "dp" is a 720th of the screen's height (docs/MENUS.md). */
        ctx->SetDensityIndependentPixelRatio((float)ph / 720.0f);
        host.window_changed();
    }
};

Shell::Shell() = default;

Shell::~Shell()
{
    release_gpu();
    if (window_) SDL_DestroyWindow(window_);
}

bool Shell::open(const std::string& title, std::string* error, int frame_w, int frame_h)
{
    SDL_InitFlags flags = SDL_INIT_VIDEO | SDL_INIT_GAMEPAD;
#ifndef _WIN32
    flags |= SDL_INIT_AUDIO;   /* the runtime's audio (SDL off Windows) starts on another thread */
#endif
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    /* Handhelds under InputPlumber (the Odin on Armada OS, SteamOS-likes)
     * hide the real controller and offer a virtual Xbox pad that SDL takes
     * for Steam's own and skips: without this there is no controller at all.
     * Steam sets the same for the games it starts. An explicit 0 wins. */
    if (!SDL_getenv("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD"))
        SDL_setenv_unsafe("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "1", 1);
    if (!SDL_Init(flags)) {
        if (error) *error = std::string("SDL_Init: ") + SDL_GetError();
        return false;
    }
    SDL_WindowFlags wf = SDL_WINDOW_VULKAN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
#ifdef __ANDROID__
    wf |= SDL_WINDOW_RESIZABLE;   /* the activity's surface, whatever it is */
#endif
    const char* fs = getenv("PS3RECOMP_FULLSCREEN");
    if (fs && *fs && *fs != '0') wf |= SDL_WINDOW_FULLSCREEN;
    /* The picture's shape, at most its size, within 85% of the screen's
     * usable area (no window is bigger than the frame it shows). */
    if (frame_w < 320 || frame_h < 180) { frame_w = 1280; frame_h = 720; }
    int ww = frame_w, wh = frame_h;
    SDL_Rect usable{};
    if (const SDL_DisplayID d = SDL_GetPrimaryDisplay(); d && SDL_GetDisplayUsableBounds(d, &usable) && usable.w > 0 && usable.h > 0) {
        const double k = std::min({1.0, 0.85 * usable.w / frame_w, 0.85 * usable.h / frame_h});
        ww = (int)(frame_w * k + 0.5);
        wh = (int)(frame_h * k + 0.5);
    }
    window_ = SDL_CreateWindow(title.c_str(), ww, wh, wf);
    if (!window_) {
        if (error) *error = std::string("SDL_CreateWindow: ") + SDL_GetError();
        return false;
    }
    SDL_SetWindowMinimumSize(window_, 320, 180);
    if (wf & SDL_WINDOW_FULLSCREEN) SDL_HideCursor();
    return true;
}

std::vector<std::string> menu_script_steps(const char* env)
{
    std::vector<std::string> out;
    const char* s = getenv(env);
    if (!s || !*s) return out;
    std::string all = s, step;
    for (size_t i = 0; i <= all.size(); i++) {
        if (i == all.size() || all[i] == ',') { if (!step.empty()) out.push_back(step); step.clear(); }
        else step += all[i];
    }
    return out;
}

void push_script_input(const std::string& st)
{
    SDL_Event ev{};
    if (st.rfind("pad-", 0) == 0) {
        const SDL_GamepadButton b = st == "pad-up" ? SDL_GAMEPAD_BUTTON_DPAD_UP : st == "pad-down" ? SDL_GAMEPAD_BUTTON_DPAD_DOWN
                                  : st == "pad-b" ? SDL_GAMEPAD_BUTTON_EAST : st == "pad-select" ? SDL_GAMEPAD_BUTTON_BACK
                                  : st == "pad-start" ? SDL_GAMEPAD_BUTTON_START : st == "pad-left" ? SDL_GAMEPAD_BUTTON_DPAD_LEFT
                                  : st == "pad-right" ? SDL_GAMEPAD_BUTTON_DPAD_RIGHT : st == "pad-lb" ? SDL_GAMEPAD_BUTTON_LEFT_SHOULDER
                                  : st == "pad-rb" ? SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER : SDL_GAMEPAD_BUTTON_SOUTH;
        ev.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        ev.gbutton.button = (Uint8)b;
        ev.gbutton.down = true;
        SDL_PushEvent(&ev);
        ev.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
        ev.gbutton.down = false;
        SDL_PushEvent(&ev);
        return;
    }
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.down = true;
    ev.key.key = st == "up" ? SDLK_UP : st == "down" ? SDLK_DOWN : st == "left" ? SDLK_LEFT : st == "right" ? SDLK_RIGHT
               : st == "esc" ? SDLK_ESCAPE : st == "f11" ? SDLK_F11 : SDLK_RETURN;
    SDL_PushEvent(&ev);
}

bool Shell::ensure_menus()
{
    if (menus_) return true;
    menus_ = std::make_unique<Menus>();
    Menus& m = *menus_;
    std::string err;
    if (!m.host.init(window_, &err)) {
        std::fprintf(stderr, "[menus] no GPU for the menus (%s)\n", err.c_str());
        menus_.reset();
        return false;
    }
    RenderTarget t;
    t.vk = &m.host.vk;
    t.mem_props = m.host.mem_props;
    t.device = m.host.device;
    t.queue = m.host.queue;
    t.queue_family = m.host.queue_family;
    t.render_pass = m.host.render_pass;
    t.frames_in_flight = VkHost::kFrames;
    if (!m.renderer.init(t)) {
        std::fprintf(stderr, "[menus] the menu renderer failed to start\n");
        release_gpu();
        return false;
    }
    rml_start(&m.renderer);
    m.rml_up = true;
    int pw = 1280, ph = 720;
    SDL_GetWindowSizeInPixels(window_, &pw, &ph);
    m.ctx = Rml::CreateContext("menus", {pw, ph});
    m.resize(window_);
    return true;
}

/* Every open gamepad reports events (and its kind, for the labels). */
static void open_gamepads(FocusList& nav)
{
    int n = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
        for (int i = 0; i < n; i++) SDL_OpenGamepad(ids[i]);
        if (n > 0) nav.pad = pad_style_of(ids[0]);
        SDL_free(ids);
    }
    nav.refresh_hints();
}

bool Shell::loop(const std::function<FocusList&()>& nav_of, const std::function<void(Action)>& apply, const std::function<bool()>& frame)
{
    Menus& m = *menus_;
    /* HDFURY_MENUS_SCRIPT (developer aid, for tests with no one at the
     * screen): comma-separated steps, one every half second, pushed as real
     * input events (dev_script.h); shot=<file.ppm> captures the frame,
     * wait=<s> waits. It carries on from one screen loop to the next. */
    if (m.script_next == 0) {
        m.script = menu_script_steps("HDFURY_MENUS_SCRIPT");
        m.script_next = SDL_GetTicks() + 500;
    }
    InputMapper input;
    uint64_t seen_generation = Settings::get().generation();
    const float density = SDL_GetWindowPixelDensity(window_);
    unsigned frames = 0;

    for (;;) {
        if (m.script_at < m.script.size() && SDL_GetTicks() >= m.script_next) {
            const std::string st = m.script[m.script_at++];
            std::fprintf(stderr, "[menus] script: %s\n", st.c_str());
            m.script_next = SDL_GetTicks() + 500;
            if (st.rfind("shot=", 0) == 0) m.host.save_next_frame(st.substr(5));
            else if (st.rfind("wait=", 0) == 0) m.script_next = SDL_GetTicks() + (Uint64)(atof(st.c_str() + 5) * 1000);
            else push_script_input(st);
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            FocusList& nav = nav_of();
            switch (e.type) {
            case SDL_EVENT_QUIT:
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED: return false;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: m.resize(window_); break;
            case SDL_EVENT_GAMEPAD_ADDED:
                SDL_OpenGamepad(e.gdevice.which);
                nav.pad = pad_style_of(e.gdevice.which);
                nav.refresh_hints();
                break;
            case SDL_EVENT_KEY_DOWN:
                if (!e.key.repeat && (e.key.key == SDLK_F11 || (e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT)))) {
                    Settings::get().fullscreen = !Settings::get().fullscreen;   /* the setting follows F11 */
                    Settings::get().changed();
                    break;
                }
                apply(input.map(e, nav));
                break;
            case SDL_EVENT_MOUSE_MOTION:
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP: InputMapper::mouse_to(m.ctx, e, density, nav); break;
            default: apply(input.map(e, nav)); break;
            }
        }
        apply(input.repeat());

        /* Live settings: the display mode follows the setting. */
        if (Settings::get().generation() != seen_generation) {
            seen_generation = Settings::get().generation();
            const bool full = (SDL_GetWindowFlags(window_) & SDL_WINDOW_FULLSCREEN) != 0;
            if (full != Settings::get().fullscreen) {
                SDL_SetWindowFullscreen(window_, Settings::get().fullscreen);
                if (Settings::get().fullscreen) SDL_HideCursor(); else SDL_ShowCursor();
            }
        }

        if (frame()) return true;

        m.ctx->Update();
        static const float ground[4] = {11 / 255.0f, 16 / 255.0f, 23 / 255.0f, 1.0f};
        VkExtent2D ext;
        uint32_t slot = 0;
        VkCommandBuffer cb = m.host.begin_frame(ground, &ext, &slot);
        if (!cb) { SDL_Delay(16); continue; }   /* minimized */
        m.renderer.begin_frame(cb, ext, slot);
        m.ctx->Render();
        m.renderer.end_frame();
        m.host.end_frame();
        /* HDFURY_MENUS_SHOT=<file.ppm>: a frame saved every 2 s (developer aid;
         * a desktop screen capture does not see a Vulkan window). */
        ++frames;
        if (const char* shot = getenv("HDFURY_MENUS_SHOT"); shot && *shot && frames % 120 == 60) m.host.save_next_frame(shot);
    }
}

LauncherChoice Shell::run_launcher(const LauncherInfo& info)
{
    if (!ensure_menus()) return LauncherChoice::Play;   /* the menus failing must not stop the game */
    Menus& m = *menus_;

    Rml::ElementDocument* doc = m.ctx->LoadDocument("screens/launcher.rml");
    if (!doc) {
        std::fprintf(stderr, "[menus] the launcher document did not load: starting the game\n");
        return LauncherChoice::Play;
    }
    if (Rml::Element* e = doc->GetElementById("game-line")) e->SetInnerRML(Rml::StringUtilities::EncodeRml(info.game_line));
    if (Rml::Element* e = doc->GetElementById("version")) e->SetInnerRML(Rml::StringUtilities::EncodeRml(info.version));
    doc->Show();
    m.nav.attach(doc);
    open_gamepads(m.nav);

    SettingsScreen settings;
    Rml::ElementDocument* credits = nullptr;   /* the credits page, while open */
    LauncherChoice choice = LauncherChoice::Quit;
    auto close_credits = [&] {
        m.nav.detach();
        credits->Close();
        credits = nullptr;
        doc->Show();
        m.nav.attach(doc);
        m.nav.set_focus(2);   /* back on Credits */
    };

    /* The screen on top gets the action: Settings or Credits when open, else
     * the launcher. */
    auto apply = [&](Action a) {
        if (a == Action::None) return;
        if (settings.is_open()) {
            if (settings.action(a)) {
                settings.close();
                doc->Show();
                m.nav.attach(doc);
                m.nav.set_focus(1);   /* back on Settings */
            }
            return;
        }
        if (credits) {   /* one page: any way of leaving it leaves it */
            if (a == Action::Back || a == Action::Confirm) close_credits();
            return;
        }
        switch (a) {
        case Action::Up: m.nav.move(-1); break;
        case Action::Down: m.nav.move(1); break;
        case Action::Confirm: m.nav.activate(); break;
        default: break;
        }
    };
    auto frame = [&]() -> bool {
        settings.tick();
        if (settings.is_open() || m.nav.picked.empty()) return false;
        const std::string picked = m.nav.picked;
        m.nav.picked.clear();
        if (credits) { close_credits(); return false; }   /* Back, clicked */
        if (picked == "credits") {
            if ((credits = m.ctx->LoadDocument("screens/credits.rml"))) {
                m.nav.detach();
                doc->Hide();
                credits->Show();
                m.nav.attach(credits);
            }
            return false;
        }
        if (picked != "settings") {
            choice = picked == "play" ? LauncherChoice::Play : LauncherChoice::Quit;
            return true;
        }
        m.nav.detach();
        doc->Hide();
        SettingsContext sc;
        sc.in_game = false;
#ifdef SDL_PLATFORM_ANDROID
        sc.desktop = false;
#endif
        sc.save_dir = info.save_dir;
        if (!settings.open(m.ctx, sc)) {
            std::fprintf(stderr, "[menus] the settings document did not load\n");
            doc->Show();
            m.nav.attach(doc);
        } else {
            settings.nav.input = m.nav.input;
            settings.nav.pad = m.nav.pad;
            settings.nav.refresh_hints();
        }
        return false;
    };
    if (!loop([&]() -> FocusList& { return settings.is_open() ? settings.nav : m.nav; }, apply, frame)) choice = LauncherChoice::Quit;
    settings.close();
    m.nav.detach();
    if (credits) credits->Close();
    doc->Close();
    return choice;
}

FirstRunChoice Shell::run_first_run(const FirstRunInfo& info, std::string* error)
{
    if (!ensure_menus()) {
        if (error) *error = "the menus could not start (no GPU for them)";
        return FirstRunChoice::Quit;
    }
    Menus& m = *menus_;
    FirstRunScreen fr;
    FirstRunContext fc;
    fc.data_root = info.data_root;
    fc.save_dir = info.save_dir;
#ifdef SDL_PLATFORM_ANDROID
    fc.desktop = false;
#endif
    if (!fr.open(m.ctx, window_, fc)) {
        if (error) *error = "the first-run document did not load";
        return FirstRunChoice::Quit;
    }
    open_gamepads(fr.nav);
    const bool shown = loop([&]() -> FocusList& { return fr.nav; }, [&](Action a) { fr.action(a); }, [&]() {
        fr.tick();
        return fr.result() != FirstRunResult::None;
    });
    const FirstRunResult r = shown ? fr.result() : FirstRunResult::Quit;
    fr.close();   /* stops anything still running */
    return r == FirstRunResult::Play ? FirstRunChoice::Play : r == FirstRunResult::Launcher ? FirstRunChoice::Launcher : FirstRunChoice::Quit;
}

void Shell::release_gpu()
{
    if (!menus_) return;
    Menus& m = *menus_;
    if (m.rml_up) {
        if (m.host.device) m.host.vk.vkDeviceWaitIdle(m.host.device);
        rml_stop();   /* releases its textures and geometry through the renderer */
        m.rml_up = false;
    }
    m.renderer.shutdown();
    m.host.shutdown();
    menus_.reset();
}

}  // namespace hdfury::ui
