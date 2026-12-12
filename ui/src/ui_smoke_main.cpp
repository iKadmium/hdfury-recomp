// SPDX-License-Identifier: GPL-3.0-or-later
/* hdfury-ui-smoke: the menus' libraries start (a link check).
 * --pads: also list the controllers SDL sees for 3 s, with every button press. */
#include <SDL3/SDL.h>

#include <cstdio>
#include <cstring>

#include "hdfury/ui/smoke.h"

int main(int argc, char** argv)
{
    std::printf("%s\n", hdfury::ui::smoke().c_str());
    if (argc < 2 || std::strcmp(argv[1], "--pads") != 0) return 0;
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        std::printf("SDL_Init(GAMEPAD): %s\n", SDL_GetError());
        return 1;
    }
    int n = 0;
    SDL_JoystickID* js = SDL_GetJoysticks(&n);
    std::printf("%d joystick(s)\n", n);
    for (int i = 0; i < n; i++)
        std::printf("  joystick %u: %s (gamepad: %s, type %d)\n", (unsigned)js[i], SDL_GetJoystickNameForID(js[i]),
                    SDL_IsGamepad(js[i]) ? "yes" : "no", (int)SDL_GetGamepadTypeForID(js[i]));
    for (int i = 0; i < n; i++)
        if (SDL_IsGamepad(js[i])) SDL_OpenGamepad(js[i]);
    SDL_free(js);
    const Uint64 end = SDL_GetTicks() + 3000;
    while (SDL_GetTicks() < end) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) std::printf("  button %d down (pad %u)\n", e.gbutton.button, (unsigned)e.gbutton.which);
            if (e.type == SDL_EVENT_GAMEPAD_ADDED) std::printf("  added %u\n", (unsigned)e.gdevice.which);
        }
        SDL_Delay(10);
    }
    return 0;
}
