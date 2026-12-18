// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shader_race.h -- a race's pipelines, built while it loads
 * (shader_race.cpp). HDFURY_RACE_SHADERS=0 turns it off.
 */
#pragma once
#include <functional>
#include <string>

/* Once, before the game boots: from then on, each model the game loads has
 * its pipelines built on the game's device before the read of it returns.
 * progress(done, total): pipelines built of this loading's, any thread;
 * (0, 0) when it is over. */
void hdfury_race_shaders_start(const std::string& usrdir, std::function<void(unsigned, unsigned)> progress);
/* The shared models' pipelines are built already (the player prepared
 * them): only tracks and ships are left to loading. */
void hdfury_race_shaders_shared_ready(bool ready);
