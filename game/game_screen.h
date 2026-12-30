// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * game_screen.h -- which of the game's screens is up (game_screen.cpp).
 * HDFURY_SCREENS=1 logs each change.
 */
#pragma once
#include <cstdint>
#include <string>

/* From the game's screen switch (boot_skip.cpp): the screen asked for. */
void hdfury_screen_switch(const char* to);
/* The screen now up ("Main Menu", "InGame", ...; "" before the first). */
std::string hdfury_screen();
/* A race is loading or running (its screens, pause and demos included): no
 * background work then. */
bool hdfury_racing();
/* One of the title's demos is loading or running and a button has been
 * pressed: it is on its way out, and nothing should keep it. */
bool hdfury_demo_leaving();
