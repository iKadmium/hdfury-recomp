// SPDX-License-Identifier: GPL-3.0-or-later
#include "hdfury/ui/smoke.h"

#include <RmlUi/Core.h>
#include <SDL3/SDL.h>

namespace hdfury::ui {

namespace {
class NullSystem final : public Rml::SystemInterface {
public:
    double GetElapsedTime() override { return SDL_GetTicks() / 1000.0; }
};
}  // namespace

std::string smoke()
{
    const int v = SDL_GetVersion();
    std::string s = "SDL " + std::to_string(SDL_VERSIONNUM_MAJOR(v)) + "." + std::to_string(SDL_VERSIONNUM_MINOR(v)) + "." +
                    std::to_string(SDL_VERSIONNUM_MICRO(v));
    static NullSystem sys;
    Rml::SetSystemInterface(&sys);
    const bool ok = Rml::Initialise();
    s += ", RmlUi " + Rml::GetVersion() + (ok ? " (initialised)" : " (failed to initialise)");
    Rml::Shutdown();
    return s;
}

}  // namespace hdfury::ui
