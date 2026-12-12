// SPDX-License-Identifier: GPL-3.0-or-later
#include "rml_host.h"

#include <cstdio>
#include <cstring>

#include "assets.h"
#include "hdfury/ui/settings.h"

namespace hdfury::ui {

namespace {

class System final : public Rml::SystemInterface {
public:
    double GetElapsedTime() override { return (double)SDL_GetTicksNS() / 1e9; }
    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override
    {
        if (type <= Rml::Log::LT_WARNING) std::fprintf(stderr, "[menus] %s\n", message.c_str());
        return true;
    }
};

/* Files come from the executable (assets.h). */
class Files final : public Rml::FileInterface {
public:
    Rml::FileHandle Open(const Rml::String& path) override
    {
        std::string p = path;
        for (char& c : p) if (c == '\\') c = '/';
        while (p.rfind("./", 0) == 0) p.erase(0, 2);
        for (const EmbeddedAsset* a = kAssets; a->path; a++)
            if (p == a->path) return (Rml::FileHandle) new Open_{a, 0};
        return 0;
    }
    void Close(Rml::FileHandle f) override { delete (Open_*)f; }
    size_t Read(void* buffer, size_t size, Rml::FileHandle f) override
    {
        auto* o = (Open_*)f;
        const size_t n = std::min(size, o->a->size - o->pos);
        std::memcpy(buffer, o->a->data + o->pos, n);
        o->pos += n;
        return n;
    }
    bool Seek(Rml::FileHandle f, long offset, int origin) override
    {
        auto* o = (Open_*)f;
        const long base = origin == SEEK_SET ? 0 : origin == SEEK_CUR ? (long)o->pos : (long)o->a->size;
        const long to = base + offset;
        if (to < 0 || to > (long)o->a->size) return false;
        o->pos = (size_t)to;
        return true;
    }
    size_t Tell(Rml::FileHandle f) override { return ((Open_*)f)->pos; }

private:
    struct Open_ { const EmbeddedAsset* a; size_t pos; };
};

System g_system;
Files g_files;

const char* const kFonts[] = {
    "fonts/AtkinsonHyperlegibleNext-Regular.ttf",
    "fonts/AtkinsonHyperlegibleNext-SemiBold.ttf",
    "fonts/AtkinsonHyperlegibleNext-Bold.ttf",
    "fonts/ChakraPetch-Medium.ttf",
    "fonts/ChakraPetch-SemiBold.ttf",
};

}  // namespace

void rml_start(Rml::RenderInterface* renderer)
{
    Rml::SetSystemInterface(&g_system);
    Rml::SetFileInterface(&g_files);
    Rml::SetRenderInterface(renderer);
    Rml::Initialise();
    for (const char* f : kFonts) Rml::LoadFontFace(f);
}

void rml_stop() { Rml::Shutdown(); }

PadStyle pad_style_of(SDL_JoystickID id)
{
    switch (SDL_GetGamepadTypeForID(id)) {
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5: return PadStyle::PlayStation;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return PadStyle::Nintendo;
    default: return PadStyle::Xbox;
    }
}

void FocusList::attach(Rml::ElementDocument* d)
{
    doc = d;
    items.clear();
    picked.clear();
    Rml::ElementList found;
    doc->QuerySelectorAll(found, ".f");
    for (Rml::Element* e : found) items.push_back(e);
    doc->AddEventListener(Rml::EventId::Mouseover, this);
    doc->AddEventListener(Rml::EventId::Click, this);
    set_focus(0);
    refresh_hints();
}

void FocusList::detach()
{
    if (!doc) return;
    doc->RemoveEventListener(Rml::EventId::Mouseover, this);
    doc->RemoveEventListener(Rml::EventId::Click, this);
    doc = nullptr;
    items.clear();
}

void FocusList::set_focus(int i)
{
    if (items.empty()) return;
    focus = std::max(0, std::min((int)items.size() - 1, i));
    for (int k = 0; k < (int)items.size(); k++) items[k]->SetClass("on", k == focus);
}

void FocusList::set_input(Input in)
{
    if (in == input) return;
    input = in;
    refresh_hints();
}

void FocusList::refresh_hints()
{
    if (!doc) return;
    doc->SetClass("touch", input == Input::Touch);
    const bool keys = input == Input::Keys;
    /* Button prompts: the connected controller's, unless the player chose a style. */
    const Settings& s = Settings::get();
    const PadStyle style = s.prompts == 1 ? PadStyle::Xbox : s.prompts == 2 ? PadStyle::PlayStation
                         : s.prompts == 3 ? PadStyle::Nintendo : pad;
    /* Confirm is the bottom face button and back the right one, or swapped. */
    struct Labels { const char* key; const char* xbox; const char* ps; const char* nin; };
    const Labels south{"Enter", "A", "&#215;", "B"}, east{"Esc", "B", "O", "A"};
    struct { const char* id; Labels l; } glyphs[] = {
        {"glyph-confirm", s.swap_confirm ? east : south},
        {"glyph-back", s.swap_confirm ? south : east},
        {"glyph-confirm2", s.swap_confirm ? east : south},
        {"glyph-back2", s.swap_confirm ? south : east},
        {"glyph-lb", {"Q", "LB", "L1", "L"}},
        {"glyph-rb", {"E", "RB", "R1", "R"}},
    };

    for (const auto& g : glyphs) {
        Rml::Element* e = doc->GetElementById(g.id);
        if (!e) continue;
        e->SetInnerRML(keys ? g.l.key : style == PadStyle::PlayStation ? g.l.ps : style == PadStyle::Nintendo ? g.l.nin : g.l.xbox);
        e->SetClass("key", keys);
    }
}

/* ---- input ----------------------------------------------------------------- */

Action InputMapper::map(const SDL_Event& e, FocusList& nav)
{
    const bool swap = Settings::get().swap_confirm;
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {
        last_pad = SDL_GetTicks();
        nav.pad = pad_style_of(e.gbutton.which);
        nav.set_input(Input::Pad);
        nav.refresh_hints();
        Action a = Action::None;
        switch (e.gbutton.button) {
        case SDL_GAMEPAD_BUTTON_DPAD_UP: a = Action::Up; break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: a = Action::Down; break;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: a = Action::Left; break;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: a = Action::Right; break;
        case SDL_GAMEPAD_BUTTON_SOUTH: return swap ? Action::Back : Action::Confirm;
        case SDL_GAMEPAD_BUTTON_EAST: return swap ? Action::Confirm : Action::Back;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return Action::TabPrev;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return Action::TabNext;
        case SDL_GAMEPAD_BUTTON_START:
        case SDL_GAMEPAD_BUTTON_BACK: return Action::Pause;
        default: return Action::None;
        }
        held = a;
        repeat_at = SDL_GetTicks() + 380;
        return a;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        if (e.gbutton.button >= SDL_GAMEPAD_BUTTON_DPAD_UP && e.gbutton.button <= SDL_GAMEPAD_BUTTON_DPAD_RIGHT) held = Action::None;
        return Action::None;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        int* axis = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY ? &stick_y : e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX ? &stick_x : nullptr;
        if (!axis) return Action::None;
        const int d = e.gaxis.value < -20000 ? -1 : e.gaxis.value > 20000 ? 1 : 0;
        if (d == *axis) return Action::None;
        *axis = d;
        if (!d) { held = Action::None; return Action::None; }
        last_pad = SDL_GetTicks();
        nav.set_input(Input::Pad);
        const Action a = axis == &stick_y ? (d < 0 ? Action::Up : Action::Down) : (d < 0 ? Action::Left : Action::Right);
        held = a;
        repeat_at = SDL_GetTicks() + 380;
        return a;
    }
    case SDL_EVENT_KEY_DOWN: {
        if (last_pad && SDL_GetTicks() - last_pad < 150) return Action::None;   /* Steam's echo of a pad button */
        nav.set_input(Input::Keys);
        switch (e.key.key) {
        case SDLK_UP: return Action::Up;
        case SDLK_DOWN: return Action::Down;
        case SDLK_LEFT: return Action::Left;
        case SDLK_RIGHT: return Action::Right;
        case SDLK_Q: return e.key.repeat ? Action::None : Action::TabPrev;
        case SDLK_E: return e.key.repeat ? Action::None : Action::TabNext;
        case SDLK_TAB: return e.key.repeat ? Action::None : (e.key.mod & SDL_KMOD_SHIFT) ? Action::TabPrev : Action::TabNext;
        case SDLK_RETURN:
            if (e.key.mod & SDL_KMOD_ALT) return Action::None;   /* Alt+Enter: fullscreen, the owner's */
            [[fallthrough]];
        case SDLK_KP_ENTER:
        case SDLK_SPACE: return e.key.repeat ? Action::None : Action::Confirm;
        case SDLK_ESCAPE:
        case SDLK_BACKSPACE: return e.key.repeat ? Action::None : Action::Back;
        default: return Action::None;
        }
    }
    default: return Action::None;
    }
}

Action InputMapper::repeat()
{
    if (held == Action::None || SDL_GetTicks() < repeat_at) return Action::None;
    repeat_at = SDL_GetTicks() + 90;
    return held;
}

void InputMapper::mouse_to(Rml::Context* ctx, const SDL_Event& e, float density, FocusList& nav)
{
    switch (e.type) {
    case SDL_EVENT_MOUSE_MOTION:
        if (e.motion.which != SDL_TOUCH_MOUSEID) nav.set_input(Input::Keys);
        ctx->ProcessMouseMove((int)(e.motion.x * density), (int)(e.motion.y * density), 0);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        nav.set_input(e.button.which == SDL_TOUCH_MOUSEID ? Input::Touch : Input::Keys);
        ctx->ProcessMouseMove((int)(e.button.x * density), (int)(e.button.y * density), 0);
        if (e.button.button == SDL_BUTTON_LEFT) ctx->ProcessMouseButtonDown(0, 0);
        break;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (e.button.button == SDL_BUTTON_LEFT) ctx->ProcessMouseButtonUp(0, 0);
        break;
    default: break;
    }
}

void FocusList::ProcessEvent(Rml::Event& ev)
{
    Rml::Element* e = ev.GetTargetElement();
    while (e && !e->IsClassSet("f")) e = e->GetParentNode();
    if (!e) return;
    for (int i = 0; i < (int)items.size(); i++)
        if (items[i] == e) {
            set_focus(i);
            if (ev.GetId() == Rml::EventId::Click) activate();
        }
}

}  // namespace hdfury::ui
