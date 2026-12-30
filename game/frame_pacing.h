// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * frame_pacing.h -- how often the game makes frames, against the display
 * (frame_pacing.cpp).
 */
#pragma once
struct SDL_Window;

/* From the main loop, every pass: works out the vblank clock from the
 * settings, the display and whether a race is on, and sets it on a change. */
void hdfury_pacing_tick(SDL_Window* w);
/* main.cpp: the vblank clock's rate, and the vblanks a frame shows for at the least. */
void hdfury_set_vblank(double hz, unsigned min_vblanks);
