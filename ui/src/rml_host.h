// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * rml_host.h -- what RmlUi needs from the host (time, logs, files from the
 * executable, fonts) and the focus model every screen shares: one focused
 * item at a time, moved by D-pad / stick / arrows, labels for the connected
 * controller (docs/MENUS.md).
 */
#pragma once
#include <RmlUi/Core.h>
#include <SDL3/SDL.h>

#include <string>
#include <vector>

#include "hdfury/ui/dev_script.h"

namespace hdfury::ui {

/* Sets RmlUi's system and file interfaces (render interface: the caller),
 * initialises it and loads the fonts. Once per Initialise/Shutdown. */
void rml_start(Rml::RenderInterface* renderer);
void rml_stop();

enum class Input { Pad, Keys, Touch };
enum class PadStyle { Xbox, PlayStation, Nintendo };
PadStyle pad_style_of(SDL_JoystickID id);

/* The focusable items of a document (class "f"), in order. Items react to
 * the mouse (hover focuses, click activates) through this listener. */
struct FocusList final : public Rml::EventListener {
    Rml::ElementDocument* doc = nullptr;
    std::vector<Rml::Element*> items;
    int focus = 0;
    Input input = Input::Pad;
    PadStyle pad = PadStyle::Xbox;
    std::string picked;   /* id of the activated item, until taken */

    void attach(Rml::ElementDocument* d);
    void detach();
    void set_focus(int i);
    void move(int d) { set_focus(focus + d); }
    void activate() { if (!items.empty()) picked = items[focus]->GetId(); }
    void set_input(Input in);
    void refresh_hints();   /* #glyph-confirm / -back / -lb / -rb show this controller's labels */
    void ProcessEvent(Rml::Event& ev) override;
};

/* What a window event means to a menu. */
enum class Action : int { None, Up, Down, Left, Right, Confirm, Back, TabPrev, TabNext, Pause };

/* Window events to menu actions, the same for every screen: D-pad, left
 * stick (with repeat), face buttons (confirm and back swapped when the
 * player asked), shoulders (tabs), Start/Select (Pause); arrows, Enter, Esc,
 * Q/E/Tab on a keyboard. Mouse events go to RmlUi (mouse_to). A key that
 * arrives with a pad press is Steam's desktop echo of it, and ignored. Keeps
 * the FocusList's input kind and controller labels current. */
struct InputMapper {
    Action map(const SDL_Event& e, FocusList& nav);
    Action repeat();   /* a held direction's next step, when due */
    /* Mouse and touch: into the context (positions scaled by density). */
    static void mouse_to(Rml::Context* ctx, const SDL_Event& e, float density, FocusList& nav);

private:
    Action held = Action::None;
    Uint64 repeat_at = 0;
    int stick_x = 0, stick_y = 0;
    Uint64 last_pad = 0;
};

}  // namespace hdfury::ui
