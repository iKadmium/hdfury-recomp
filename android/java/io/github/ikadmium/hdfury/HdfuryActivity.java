// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.ikadmium.hdfury;

import org.libsdl.app.SDLActivity;

/**
 * The game's activity: SDL's own, with SDL linked into the game's library.
 * SDLActivity loads the libraries named here and calls SDL_main (the game's
 * main(), game/main.cpp) from the last one on a thread of its own.
 */
public class HdfuryActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        return new String[] { "main" };
    }
}
