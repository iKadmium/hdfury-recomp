// SPDX-License-Identifier: GPL-3.0-or-later
#include "rml_host.h"

#include <cstdio>
#include <cstring>

#include "assets.h"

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
    struct { const char* id; const char* key; const char* xbox; const char* ps; const char* nin; } glyphs[] = {
        {"glyph-confirm", "Enter", "A", "&#215;", "B"},   /* the bottom face button */
        {"glyph-back", "Esc", "B", "&#9675;", "A"},       /* the right face button */
    };
    for (const auto& g : glyphs) {
        Rml::Element* e = doc->GetElementById(g.id);
        if (!e) continue;
        e->SetInnerRML(keys ? g.key : pad == PadStyle::PlayStation ? g.ps : pad == PadStyle::Nintendo ? g.nin : g.xbox);
        e->SetClass("key", keys);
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
