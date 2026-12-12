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
    void refresh_hints();   /* #glyph-confirm / #glyph-back show this controller's labels */
    void ProcessEvent(Rml::Event& ev) override;
};

}  // namespace hdfury::ui
