// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shader_prep.h -- preparing the shaders ahead of time (shader_prep.cpp):
 * the pipelines on the lists (the release's and the player's) built into the
 * pipeline cache, so a first use in the game does not stutter. Run after
 * first run and from the launcher (docs/MENUS.md); takes a while, on worker
 * threads of its own; can be stopped.
 */
#pragma once
#include <atomic>

struct ShaderPrepProgress {
    std::atomic<unsigned> done{0}, total{0};
    volatile int cancel = 0;   /* set to stop: what was built is kept */
};

/* How many pipelines the lists hold. */
unsigned hdfury_shader_prep_count();
/* Builds them (blocking; call it from a thread of its own). False when there
 * was no Vulkan device to build on. *built: how many were built. */
bool hdfury_shader_prep_run(ShaderPrepProgress* progress, unsigned* built);
