// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shader_job.h -- the game's shaders, built ahead of their first use and
 * never during a race (shader_job.cpp): a loading race's models first (the
 * loading screen waits for them), then, in the menus, what every race
 * shares and, with Settings' "Everything", the rest. HDFURY_SHADER_JOB=0
 * turns it off.
 */
#pragma once
#include <functional>
#include <string>

/* Once, before the game boots. progress(done, total, quiet), any thread:
 * quiet false, pipelines of a loading race's; quiet true, models of the
 * menus' plan; (0, 0) when there is nothing to show. */
void hdfury_shader_job_start(const std::string& usrdir, std::function<void(unsigned, unsigned, bool)> progress);
