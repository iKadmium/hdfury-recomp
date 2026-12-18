// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shader_race.h -- a race's pipelines, built while it loads
 * (shader_race.cpp). HDFURY_RACE_SHADERS=0 turns it off.
 */
#pragma once
#include <string>

/* Once, before the game boots: from then on, the models the game loads have
 * their pipelines built on its device as they arrive. */
void hdfury_race_shaders_start(const std::string& usrdir);
/* The shared models' pipelines are built already (the player prepared
 * them): only tracks and ships are left to loading. */
void hdfury_race_shaders_shared_ready(bool ready);
/* Models loaded and waiting to be prepared (0: caught up). */
unsigned hdfury_race_shaders_pending();
