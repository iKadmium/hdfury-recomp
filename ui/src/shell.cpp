// SPDX-License-Identifier: GPL-3.0-or-later
#include "hdfury/ui/shell.h"

#include <RmlUi/Core.h>
#include <SDL3/SDL.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "render_vk.h"
#include "rml_host.h"
#include "vk_host.h"

namespace hdfury::ui {

/* ---- the menus while they own the GPU (before the game starts) --------- */

struct Shell::Menus {
    VkHost host;
    VkRenderer renderer;
    Rml::Context* ctx = nullptr;
    FocusList nav;
    bool rml_up = false;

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

bool Shell::open(const std::string& title, std::string* error)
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
    SDL_WindowFlags wf = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    const char* fs = getenv("PS3RECOMP_FULLSCREEN");
    if (fs && *fs && *fs != '0') wf |= SDL_WINDOW_FULLSCREEN;
    window_ = SDL_CreateWindow(title.c_str(), 1280, 720, wf);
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
                                  : st == "pad-start" ? SDL_GAMEPAD_BUTTON_START : SDL_GAMEPAD_BUTTON_SOUTH;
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
    ev.key.key = st == "up" ? SDLK_UP : st == "down" ? SDLK_DOWN : st == "esc" ? SDLK_ESCAPE : SDLK_RETURN;
    SDL_PushEvent(&ev);
}

LauncherChoice Shell::run_launcher(const LauncherInfo& info)
{
    if (!menus_) {
        menus_ = std::make_unique<Menus>();
        Menus& m = *menus_;
        std::string err;
        if (!m.host.init(window_, &err)) {
            std::fprintf(stderr, "[menus] no GPU for the menus (%s): starting the game\n", err.c_str());
            menus_.reset();
            return LauncherChoice::Play;   /* the menus failing must not stop the game */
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
            std::fprintf(stderr, "[menus] the menu renderer failed to start: starting the game\n");
            release_gpu();
            return LauncherChoice::Play;
        }
        rml_start(&m.renderer);
        m.rml_up = true;
        int pw = 1280, ph = 720;
        SDL_GetWindowSizeInPixels(window_, &pw, &ph);
        m.ctx = Rml::CreateContext("menus", {pw, ph});
        m.resize(window_);
    }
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

    /* Every open gamepad reports events (and its kind, for the labels). */
    {
        int n = 0;
        if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
            for (int i = 0; i < n; i++) SDL_OpenGamepad(ids[i]);
            if (n > 0) m.nav.pad = pad_style_of(ids[0]);
            SDL_free(ids);
        }
        m.nav.refresh_hints();
    }

    /* HDFURY_MENUS_SCRIPT (developer aid, for tests with no one at the
     * screen): comma-separated steps, one every 30 frames, pushed as real
     * input events -- up, down, enter, esc (keys); pad-up, pad-down, pad-a,
     * pad-b (controller); shot=<file.ppm> (a capture of the frame). */
    const std::vector<std::string> script = menu_script_steps("HDFURY_MENUS_SCRIPT");
    size_t script_at = 0;

    const float density = SDL_GetWindowPixelDensity(window_);
    LauncherChoice choice = LauncherChoice::Quit;
    unsigned frames = 0;
    bool done = false;
    while (!done) {
        if (script_at < script.size() && frames >= 30 * (script_at + 1)) {
            const std::string& st = script[script_at++];
            std::fprintf(stderr, "[menus] script: %s\n", st.c_str());
            if (st.rfind("shot=", 0) == 0) m.host.save_next_frame(st.substr(5));
            else push_script_input(st);
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_EVENT_QUIT:
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED: m.nav.picked = "quit"; break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: m.resize(window_); break;
            case SDL_EVENT_GAMEPAD_ADDED:
                SDL_OpenGamepad(e.gdevice.which);
                m.nav.pad = pad_style_of(e.gdevice.which);
                m.nav.refresh_hints();
                break;
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
                m.nav.pad = pad_style_of(e.gbutton.which);
                m.nav.set_input(Input::Pad);
                m.nav.refresh_hints();
                if (e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP) { m.nav.move(-1); m.held = -1; m.repeat_at = SDL_GetTicks() + 380; }
                else if (e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_DOWN) { m.nav.move(1); m.held = 1; m.repeat_at = SDL_GetTicks() + 380; }
                else if (e.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH) m.nav.activate();
                break;
            case SDL_EVENT_GAMEPAD_BUTTON_UP:
                if (e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP || e.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_DOWN) m.held = 0;
                break;
            case SDL_EVENT_GAMEPAD_AXIS_MOTION:
                if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
                    const int d = e.gaxis.value < -20000 ? -1 : e.gaxis.value > 20000 ? 1 : 0;
                    if (d != m.stick) {
                        m.stick = d;
                        if (d) { m.nav.set_input(Input::Pad); m.nav.move(d); m.held = d; m.repeat_at = SDL_GetTicks() + 380; }
                        else m.held = 0;
                    }
                }
                break;
            case SDL_EVENT_KEY_DOWN:
                m.nav.set_input(Input::Keys);
                if (e.key.key == SDLK_UP) m.nav.move(-1);
                else if (e.key.key == SDLK_DOWN) m.nav.move(1);
                else if (!e.key.repeat && (e.key.key == SDLK_F11 || (e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT)))) {
                    const bool full = (SDL_GetWindowFlags(window_) & SDL_WINDOW_FULLSCREEN) != 0;
                    SDL_SetWindowFullscreen(window_, !full);
                } else if (!e.key.repeat && (e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER || e.key.key == SDLK_SPACE))
                    m.nav.activate();
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (e.motion.which != SDL_TOUCH_MOUSEID) m.nav.set_input(Input::Keys);
                m.ctx->ProcessMouseMove((int)std::lround(e.motion.x * density), (int)std::lround(e.motion.y * density), 0);
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                m.nav.set_input(e.button.which == SDL_TOUCH_MOUSEID ? Input::Touch : Input::Keys);
                m.ctx->ProcessMouseMove((int)std::lround(e.button.x * density), (int)std::lround(e.button.y * density), 0);
                if (e.button.button == SDL_BUTTON_LEFT) m.ctx->ProcessMouseButtonDown(0, 0);
                break;
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (e.button.button == SDL_BUTTON_LEFT) m.ctx->ProcessMouseButtonUp(0, 0);
                break;
            default: break;
            }
        }
        if (m.held && SDL_GetTicks() >= m.repeat_at) { m.nav.move(m.held); m.repeat_at = SDL_GetTicks() + 90; }

        if (!m.nav.picked.empty()) {
            choice = m.nav.picked == "play" ? LauncherChoice::Play : LauncherChoice::Quit;
            done = true;
        }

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
    m.nav.detach();
    doc->Close();
    return choice;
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
